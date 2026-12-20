#define _GNU_SOURCE
#include "session_manager.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct ArgSession {
    int directory;
    int parent;
    char name[64];
    char profile[ARG_SESSION_PATH_MAX];
};

static int sm_private(int fd)
{
    struct stat st;
    return fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == geteuid() && !(st.st_mode & 0077);
}

ArgResult arg_session_create(ArgInstanceId id, ArgSession **out)
{
    if (!out) return ARG_INVALID;
    *out = NULL;
    if (!(id.words[0] | id.words[1])) return ARG_INVALID;
    ArgSession *session = calloc(1, sizeof *session);
    if (!session) return ARG_FAILED;
    session->parent = session->directory = -1;
    char fallback[64];
    snprintf(fallback, sizeof fallback, "/run/user/%lu", (unsigned long)geteuid());
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || !*runtime) runtime = fallback;
    if (*runtime != '/') { errno = EINVAL; goto failed; }
    int base = open(runtime, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (base < 0) goto failed;
    if (!sm_private(base)) { close(base); errno = EPERM; goto failed; }
    if (mkdirat(base, "arg", 0700) < 0 && errno != EEXIST) {
        close(base); goto failed;
    }
    session->parent = openat(base, "arg", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(base);
    if (session->parent < 0) goto failed;
    if (!sm_private(session->parent)) { errno = EPERM; goto failed; }
    snprintf(session->name, sizeof session->name, "launch-%016llx%016llx",
             (unsigned long long)id.words[0], (unsigned long long)id.words[1]);
    int length = snprintf(session->profile, sizeof session->profile, "%s/arg/%s/profile",
                          runtime, session->name);
    if (length < 0 || (size_t)length >= sizeof session->profile) {
        errno = ENAMETOOLONG; goto failed;
    }
    if (mkdirat(session->parent, session->name, 0700) < 0) goto failed;
    session->directory = openat(session->parent, session->name,
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (session->directory < 0 || !sm_private(session->directory)) goto failed_created;
    if (mkdirat(session->directory, "profile", 0700) < 0) goto failed_created;
    *out = session;
    return ARG_OK;
failed_created:
    {
        int error = errno;
        if (session->directory >= 0) close(session->directory);
        session->directory = -1;
        (void)unlinkat(session->parent, session->name, AT_REMOVEDIR);
        errno = error;
    }
failed:
    {
        int error = errno;
        if (session->parent >= 0) close(session->parent);
        free(session);
        errno = error;
        return ARG_FAILED;
    }
}

const char *arg_session_profile(const ArgSession *session)
{
    return session ? session->profile : NULL;
}

void arg_session_release(ArgSession *session)
{
    if (!session) return;
    (void)unlinkat(session->directory, "profile", AT_REMOVEDIR);
    close(session->directory);
    (void)unlinkat(session->parent, session->name, AT_REMOVEDIR);
    close(session->parent);
    free(session);
}

static int sm_text(const char *name, char *buffer, size_t capacity)
{
    int fd = open(name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t count = 0;
    int error = 0;
    while (count < capacity - 1) {
        ssize_t n = read(fd, buffer + count, capacity - 1 - count);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { error = errno; break; }
        if (!n) break;
        count += (size_t)n;
    }
    if (!error && count == capacity - 1) error = EOVERFLOW;
    close(fd);
    if (error) { errno = error; return -1; }
    buffer[count] = '\0';
    return 0;
}

static int sm_stat(pid_t pid, pid_t *parent, uint64_t *start)
{
    char name[64], text[4096];
    snprintf(name, sizeof name, "/proc/%ld/stat", (long)pid);
    if (sm_text(name, text, sizeof text) < 0) return -1;
    char *end = strrchr(text, ')');
    if (!end || end[1] != ' ') { errno = EINVAL; return -1; }
    char state;
    long ppid;
    if (sscanf(end + 2, "%c %ld", &state, &ppid) != 2 || ppid < 0) {
        errno = EINVAL; return -1;
    }
    if (state == 'Z' || state == 'X' || state == 'x') { errno = ESRCH; return -1; }
    char *cursor = end + 2, *value = NULL;
    for (unsigned field = 3; field <= 22; ++field) {
        value = strsep(&cursor, " ");
        if (!value || !*value) { errno = EINVAL; return -1; }
    }
    char *tail;
    errno = 0;
    unsigned long long ticks = strtoull(value, &tail, 10);
    if (errno || *tail || !ticks) { errno = EINVAL; return -1; }
    *parent = (pid_t)ppid;
    *start = ticks;
    return 0;
}

ArgResult arg_session_inspect(pid_t pid, ArgSessionPid *out)
{
    if (pid <= 0 || !out) return ARG_INVALID;
    ArgSessionPid value = {.pid = pid};
    struct stat executable;
    char name[64], text[8192];
    if (sm_stat(pid, &value.parent, &value.start_time) < 0) goto failed;
    snprintf(name, sizeof name, "/proc/%ld/status", (long)pid);
    if (sm_text(name, text, sizeof text) < 0) goto failed;
    bool have_uid = false;
    for (char *cursor = text, *line; (line = strsep(&cursor, "\n"));) {
        if (strncmp(line, "Uid:", 4)) continue;
        unsigned long real, effective, saved, filesystem;
        if (sscanf(line + 4, "%lu %lu %lu %lu", &real, &effective, &saved, &filesystem) != 4 ||
            effective != (uid_t)effective) { errno = EINVAL; goto failed; }
        value.uid = (uid_t)effective;
        have_uid = true;
    }
    /* proc directory ownership can become root for a non-dumpable process;
     * credentials, not procfs directory metadata, establish the effective UID. */
    if (!have_uid) { errno = EINVAL; goto failed; }
    snprintf(name, sizeof name, "/proc/%ld/exe", (long)pid);
    if (stat(name, &executable) < 0) goto failed;
    value.executable_device = executable.st_dev;
    value.executable_inode = executable.st_ino;
    snprintf(name, sizeof name, "/proc/%ld/cgroup", (long)pid);
    if (sm_text(name, text, sizeof text) < 0) goto failed;
    bool found = false;
    for (char *cursor = text, *line; (line = strsep(&cursor, "\n"));) {
        if (strncmp(line, "0::/", 4)) continue;
        if (found || strlen(line + 3) >= sizeof value.cgroup) {
            errno = EINVAL; goto failed;
        }
        strcpy(value.cgroup, line + 3);
        found = true;
    }
    if (!found) { errno = ENOTSUP; goto failed; }
    pid_t parent;
    uint64_t start;
    if (sm_stat(pid, &parent, &start) < 0) goto failed;
    if (start != value.start_time || parent != value.parent) { errno = EAGAIN; goto failed; }
    *out = value;
    return ARG_OK;
failed:
    return errno == ENOENT || errno == ESRCH ? ARG_UNAVAILABLE : ARG_FAILED;
}
