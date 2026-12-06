#define _GNU_SOURCE
#include "state_manager.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct ArgStateProfile {
    int launch, directory;
    struct stat identity;
    char *path;
    char *runtime;
    char name[64];
    bool cleaned;
};

static bool sp_private(int fd)
{
    struct stat s;
    return fstat(fd, &s) == 0 && S_ISDIR(s.st_mode) &&
        s.st_uid == geteuid() && !(s.st_mode & 0077);
}

void arg_state_profile_release(ArgStateProfile *p)
{
    if (!p) return;
    if (p->directory >= 0) close(p->directory);
    if (p->launch >= 0) close(p->launch);
    free(p->runtime); free(p->path); free(p);
}

ArgResult arg_state_profile_pin(ArgInstanceId id, const char *path, ArgStateProfile **out)
{
    if (!out) return ARG_INVALID;
    *out = NULL;
    if (!path || !(id.words[0] || id.words[1])) return ARG_INVALID;
    if (!geteuid() || getuid() != geteuid()) return ARG_UNAVAILABLE;
    if (!*path) return ARG_OK;
    char suffix[96];
    snprintf(suffix, sizeof suffix, "/arg/launch-%016llx%016llx/profile",
        (unsigned long long)id.words[0], (unsigned long long)id.words[1]);
    size_t n = strlen(path), tail = strlen(suffix);
    if (*path != '/' || n <= tail || n >= 4096 || strcmp(path + n - tail, suffix))
        return ARG_INVALID;
    char runtime[4096];
    memcpy(runtime, path, n - tail); runtime[n - tail] = 0;
    int base = open(runtime, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (base < 0) return ARG_FAILED;
    if (!sp_private(base)) { close(base); errno = EPERM; return ARG_FAILED; }
    int arg = openat(base, "arg", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    close(base);
    if (arg < 0) return ARG_FAILED;
    if (!sp_private(arg)) { close(arg); errno = EPERM; return ARG_FAILED; }
    ArgStateProfile *p = calloc(1, sizeof *p);
    if (!p) { close(arg); return ARG_FAILED; }
    p->directory = p->launch = -1;
    char name[64];
    snprintf(name, sizeof name, "launch-%016llx%016llx",
        (unsigned long long)id.words[0], (unsigned long long)id.words[1]);
    strcpy(p->name, name); p->runtime = strdup(runtime);
    if (!p->runtime) { close(arg); arg_state_profile_release(p); return ARG_FAILED; }
    p->launch = openat(arg, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    close(arg);
    if (p->launch < 0 || !sp_private(p->launch)) goto failed;
    p->directory = openat(p->launch, "profile", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (p->directory < 0 || !sp_private(p->directory) ||
        fstat(p->directory, &p->identity) < 0 || !(p->path = strdup(path))) goto failed;
    *out = p;
    return ARG_OK;
failed:
    arg_state_profile_release(p);
    return ARG_FAILED;
}

/* Return OK only after every process with this effective UID was checked.
 * Disappearing processes are harmless; access failures are not exit proof. */
static ArgResult sp_unused(const char *profile)
{
    DIR *proc = opendir("/proc");
    if (!proc) return ARG_FAILED;
    ArgResult result = ARG_OK;
    errno = 0;
    struct dirent *entry;
    while ((entry = readdir(proc))) {
        if (!*entry->d_name || strspn(entry->d_name, "0123456789") != strlen(entry->d_name)) continue;
        char name[320], text[8192];
        snprintf(name, sizeof name, "/proc/%s/status", entry->d_name);
        FILE *status = fopen(name, "re");
        if (!status) {
            if (errno == ENOENT || errno == ESRCH) { errno = 0; continue; }
            result = ARG_FAILED; break;
        }
        bool found = false; unsigned long uid = 0;
        while (fgets(text, sizeof text, status)) {
            unsigned long real;
            if (sscanf(text, "Uid: %lu %lu", &real, &uid) == 2) { found = true; break; }
        }
        bool failed = ferror(status); fclose(status);
        if (failed || !found) { result = ARG_FAILED; break; }
        if (uid != geteuid()) { errno = 0; continue; }
        snprintf(name, sizeof name, "/proc/%s/cmdline", entry->d_name);
        int fd = open(name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == ENOENT || errno == ESRCH) { errno = 0; continue; }
            result = ARG_FAILED; break;
        }
        ssize_t n;
        do { n = read(fd, text, sizeof text); } while (n < 0 && errno == EINTR);
        close(fd);
        if (n < 0 || n == sizeof text) { result = ARG_FAILED; break; }
        if (n > 0 && memmem(text, (size_t)n, profile, strlen(profile))) {
            errno = EBUSY; result = ARG_BUSY; break;
        }
        errno = 0;
    }
    if (!entry && errno) result = ARG_FAILED;
    closedir(proc);
    return result;
}

static bool sp_same(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_uid == b->st_uid;
}

static bool sp_registered(const ArgStateProfile *p)
{
    int base = open(p->runtime, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (base < 0) return false;
    int arg = sp_private(base) ? openat(base, "arg", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW) : -1;
    close(base);
    if (arg < 0) return false;
    int launch = sp_private(arg) ? openat(arg, p->name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW) : -1;
    close(arg);
    if (launch < 0) return false;
    struct stat registered, pinned, profile;
    bool same = sp_private(launch) && fstat(launch, &registered) == 0 &&
        fstat(p->launch, &pinned) == 0 && sp_same(&registered, &pinned) &&
        fstatat(launch, "profile", &profile, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISDIR(profile.st_mode) && sp_same(&profile, &p->identity) && sp_private(p->directory);
    close(launch);
    return same;
}

ArgResult arg_state_profile_unused(ArgStateProfile *p)
{
    if (!p || p->cleaned) return ARG_OK;
    if (!sp_registered(p)) { errno = ESTALE; return ARG_FAILED; }
    return sp_unused(p->path);
}

static ArgResult sp_empty(int fd, dev_t device, unsigned depth)
{
    if (depth > 64) { errno = ELOOP; return ARG_FAILED; }
    int copy = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (copy < 0) return ARG_FAILED;
    DIR *dir = fdopendir(copy);
    if (!dir) { close(copy); return ARG_FAILED; }
    ArgResult result = ARG_OK;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(dir))) {
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        struct stat before, after;
        if (fstatat(fd, name, &before, AT_SYMLINK_NOFOLLOW) < 0 ||
            before.st_dev != device || before.st_uid != geteuid()) { result = ARG_FAILED; break; }
        int flags = 0;
        if (S_ISDIR(before.st_mode)) {
            int child = openat(fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (child < 0) { result = ARG_FAILED; break; }
            bool same = fstat(child, &after) == 0 && sp_same(&before, &after);
            result = same ? sp_empty(child, device, depth + 1) : ARG_FAILED;
            close(child);
            if (result != ARG_OK) break;
            flags = AT_REMOVEDIR;
        }
        if (fstatat(fd, name, &after, AT_SYMLINK_NOFOLLOW) < 0 || !sp_same(&before, &after) ||
            unlinkat(fd, name, flags) < 0) { result = ARG_FAILED; break; }
        errno = 0;
    }
    if (!entry && errno) result = ARG_FAILED;
    closedir(dir);
    return result;
}

ArgResult arg_state_profile_cleanup(ArgStateProfile *p)
{
    if (!p || p->cleaned) return ARG_OK;
    struct stat current;
    if (!sp_registered(p) || fstatat(p->launch, "profile", &current, AT_SYMLINK_NOFOLLOW) < 0 ||
        !S_ISDIR(current.st_mode) || !sp_same(&current, &p->identity) ||
        !sp_private(p->launch) || !sp_private(p->directory)) { errno = ESTALE; return ARG_FAILED; }
    ArgResult result = sp_unused(p->path);
    if (result != ARG_OK) return result;
    if (!sp_registered(p)) { errno = ESTALE; return ARG_FAILED; }
    result = sp_empty(p->directory, p->identity.st_dev, 0);
    if (result != ARG_OK) return result;
    if (!sp_registered(p)) { errno = ESTALE; return ARG_FAILED; }
    if (fstatat(p->launch, "profile", &current, AT_SYMLINK_NOFOLLOW) < 0 ||
        !sp_same(&current, &p->identity) || unlinkat(p->launch, "profile", AT_REMOVEDIR) < 0)
        return ARG_FAILED;
    p->cleaned = true;
    return ARG_OK;
}
