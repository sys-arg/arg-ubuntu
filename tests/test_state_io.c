#define _GNU_SOURCE
#include "state_io.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static char fixture[] = "/tmp/arg-state-io-XXXXXX";
static char state[512];
static char data[512];
static char run_path[512];
static char users_path[512];
static char runtime_path[512];
static struct stat system_dirs[2];
static const struct stat *foreign_directory;
static const char *fail_strdup_path;

struct AppsParentSwap {
    struct stat original;
    const char *path;
    const char *moved;
    const char *replacement;
};

static const struct AppsParentSwap *pending_apps_swap;

int openat(int parent, const char *name, int flags, ...)
{
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    const struct AppsParentSwap *swap = pending_apps_swap;
    if (swap != NULL && strcmp(name, "arg") == 0) {
        struct stat info;
        if (fstatat(parent, "", &info, AT_EMPTY_PATH) == 0 &&
            info.st_dev == swap->original.st_dev &&
            info.st_ino == swap->original.st_ino) {
            /* The lookup holds the original XDG base FD at this point. */
            pending_apps_swap = NULL;
            assert(rename(swap->path, swap->moved) == 0);
            assert(rename(swap->replacement, swap->path) == 0);
        }
    }
    return (int)syscall(SYS_openat, parent, name, flags, mode);
}

/* The test executable redirects the fixed /run path and simulates ownership. */
int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    if (strcmp(path, "/run") == 0) {
        assert(run_path[0] != '\0');
        path = run_path;
    }
    return openat(AT_FDCWD, path, flags, mode);
}

int fstat(int fd, struct stat *info)
{
    int result = fstatat(fd, "", info, AT_EMPTY_PATH);
    if (result == 0) {
        for (size_t i = 0; i < sizeof(system_dirs) / sizeof(system_dirs[0]); ++i) {
            if (info->st_dev == system_dirs[i].st_dev &&
                info->st_ino == system_dirs[i].st_ino)
                info->st_uid = 0;
        }
        if (foreign_directory != NULL && info->st_dev == foreign_directory->st_dev &&
            info->st_ino == foreign_directory->st_ino)
            info->st_uid = geteuid() == 0 ? 1 : 0;
    }
    return result;
}

char *strdup(const char *value)
{
    if (fail_strdup_path != NULL && strcmp(value, fail_strdup_path) == 0) {
        errno = ENOMEM;
        return NULL;
    }
    size_t size = strlen(value) + 1;
    char *copy = malloc(size);
    return copy == NULL ? NULL : memcpy(copy, value, size);
}

static int remove_entry(const char *path, const struct stat *info, int type,
                        struct FTW *walk)
{
    (void)info;
    (void)type;
    (void)walk;
    return remove(path);
}

static void cleanup(void)
{
    assert(nftw(fixture, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
}

static void make_path(char *out, size_t size, const char *base, const char *name)
{
    int length = snprintf(out, size, "%s/%s", base, name);
    assert(length >= 0 && (size_t)length < size);
}

static void make_runtime_fixture(const char *base)
{
    make_path(run_path, sizeof(run_path), base, "run");
    make_path(users_path, sizeof(users_path), run_path, "user");
    char uid[32];
    snprintf(uid, sizeof(uid), "%ju", (uintmax_t)geteuid());
    make_path(runtime_path, sizeof(runtime_path), users_path, uid);
    assert(mkdir(run_path, 0755) == 0 && mkdir(users_path, 0755) == 0);
    assert(mkdir(runtime_path, 0700) == 0);
    assert(lstat(run_path, &system_dirs[0]) == 0);
    assert(lstat(users_path, &system_dirs[1]) == 0);
}

static void assert_private_dir(const char *base, const char *name)
{
    char path[1024];
    struct stat info;
    make_path(path, sizeof(path), base, name);
    assert(lstat(path, &info) == 0);
    assert(S_ISDIR(info.st_mode) && info.st_uid == geteuid());
    assert((info.st_mode & 0777) == 0700);
}

static void assert_bytes(int fd, const char *expected)
{
    char buffer[64];
    size_t length = strlen(expected);
    assert(length < sizeof(buffer));
    assert(read(fd, buffer, sizeof(buffer)) == (ssize_t)length);
    assert(memcmp(buffer, expected, length) == 0);
    assert(close(fd) == 0);
}

static void assert_state(const ArgStateIo *io, ArgStateDirectory directory,
                         const char *name, const char *expected)
{
    int fd;
    assert(arg_state_open_read(io, directory, name, &fd) == ARG_OK);
    assert((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    assert_bytes(fd, expected);
}

static void wait_success(pid_t pid)
{
    int status;
    assert(pid > 0 && waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static unsigned count_open_fds(void)
{
    DIR *dir = opendir("/proc/self/fd");
    assert(dir != NULL);
    unsigned count = 0;
    errno = 0;
    for (struct dirent *entry; (entry = readdir(dir)) != NULL; ) {
        if (entry->d_name[0] != '.')
            ++count;
    }
    assert(errno == 0 && closedir(dir) == 0);
    return count;
}

static void check_apps_root(const ArgStateIo *io, const char *expected,
                            char **path, int *fd)
{
    assert(arg_state_apps_root(io, path, fd) == ARG_OK);
    assert((*path)[0] == '/' && strcmp(*path, expected) == 0);
    struct stat named, opened;
    assert(lstat(*path, &named) == 0 && fstat(*fd, &opened) == 0);
    assert(S_ISDIR(named.st_mode) && S_ISDIR(opened.st_mode));
    assert(named.st_dev == opened.st_dev && named.st_ino == opened.st_ino);
    int flags = fcntl(*fd, F_GETFD);
    assert(flags >= 0 && (flags & FD_CLOEXEC) != 0);
}

static void assert_apps_root(const ArgStateIo *io, const char *base,
                             const char *name)
{
    char expected[1024], *path;
    int fd;
    make_path(expected, sizeof(expected), base, name);
    check_apps_root(io, expected, &path, &fd);
    free(path);
    assert(close(fd) == 0);
}

static void test_paths(void)
{
    ArgStateIo *io;
    unsigned baseline = count_open_fds();
    assert(unsetenv("XDG_STATE_HOME") == 0);
    assert(unsetenv("XDG_DATA_HOME") == 0);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_private_dir(fixture, ".local/state/arg/instances");
    assert_private_dir(fixture, ".local/share/arg/apps");
    assert_apps_root(io, fixture, ".local/share/arg/apps");
    char changed_home[1024];
    make_path(changed_home, sizeof(changed_home), fixture, "changed-home");
    assert(setenv("HOME", changed_home, 1) == 0);
    assert_apps_root(io, fixture, ".local/share/arg/apps");
    assert(setenv("HOME", fixture, 1) == 0);
    arg_state_io_close(io);

    assert(setenv("XDG_STATE_HOME", "relative", 1) == 0);
    assert(setenv("XDG_DATA_HOME", "", 1) == 0);
    assert(unsetenv("HOME") == 0);
    assert(arg_state_io_open(&io) == ARG_INVALID && io == NULL);
    assert(setenv("HOME", "relative-home", 1) == 0);
    assert(arg_state_io_open(&io) == ARG_INVALID && io == NULL);
    assert(setenv("HOME", fixture, 1) == 0);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_apps_root(io, fixture, ".local/share/arg/apps");
    assert(arg_state_write(io, ARG_STATE_ROOT, "fallback", "", 0) == ARG_OK);
    char path[1024];
    make_path(path, sizeof(path), fixture, ".local/state/arg/fallback");
    assert_bytes(open(path, O_RDONLY), "");
    arg_state_io_close(io);

    assert(setenv("XDG_DATA_HOME", "relative-data", 1) == 0);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_apps_root(io, fixture, ".local/share/arg/apps");
    arg_state_io_close(io);

    make_path(path, sizeof(path), fixture, "unused/../state");
    assert(setenv("XDG_STATE_HOME", path, 1) == 0);
    assert(arg_state_io_open(&io) == ARG_INVALID && io == NULL);
    make_path(path, sizeof(path), fixture, "unused");
    assert(access(path, F_OK) == -1 && errno == ENOENT);

    assert(setenv("XDG_STATE_HOME", state, 1) == 0);
    const char *dot_paths[] = {"unused//./data", "unused//../data"};
    for (size_t i = 0; i < sizeof(dot_paths) / sizeof(dot_paths[0]); ++i) {
        make_path(path, sizeof(path), fixture, dot_paths[i]);
        assert(setenv("XDG_DATA_HOME", path, 1) == 0);
        assert(arg_state_io_open(&io) == ARG_INVALID && io == NULL);
    }
    make_path(path, sizeof(path), fixture, "unused");
    assert(access(path, F_OK) == -1 && errno == ENOENT);
    assert(setenv("XDG_DATA_HOME", data, 1) == 0);
    assert(unsetenv("HOME") == 0);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_private_dir(state, "arg");
    assert_private_dir(state, "arg/instances");
    assert_private_dir(data, "arg/apps");
    assert_apps_root(io, data, "arg/apps");
    arg_state_io_close(io);

    make_path(path, sizeof(path), state, "arg");
    assert(chmod(path, 0777) == 0);
    assert(arg_state_io_open(&io) == ARG_FAILED && io == NULL);
    assert(chmod(path, 0700) == 0);

    make_path(path, sizeof(path), fixture, "redirect");
    assert(symlink(state, path) == 0);
    assert(setenv("XDG_STATE_HOME", path, 1) == 0);
    assert(arg_state_io_open(&io) == ARG_FAILED && io == NULL);
    assert(setenv("XDG_STATE_HOME", state, 1) == 0);

    make_path(path, sizeof(path), data, "arg/apps");
    assert(rmdir(path) == 0);
    assert(symlink(state, path) == 0);
    assert(arg_state_io_open(&io) == ARG_FAILED && io == NULL);
    assert(unlink(path) == 0);
    assert(count_open_fds() == baseline);
}

static void test_boundary(const ArgStateIo *io)
{
    char outside[1024], link[1024];
    make_path(outside, sizeof(outside), fixture, "outside");
    int fd = open(outside, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "outside", 7) == 7 && close(fd) == 0);

    make_path(link, sizeof(link), state, "arg/external");
    assert(symlink(outside, link) == 0);
    make_path(link, sizeof(link), state, "arg/hard");
    assert(linkat(AT_FDCWD, outside, AT_FDCWD, link, 0) == 0);
    make_path(link, sizeof(link), runtime_path, "arg/controller.lock");
    assert(symlink(outside, link) == 0);
    assert(arg_state_lock(io, &fd) == ARG_FAILED && fd == -1);
    assert(unlink(link) == 0);

    const char *invalid[] = {outside, "../outside", "sub/../../outside",
                             ".", "..", "", "controller.lock", ".arg-tmp-held"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(arg_state_open_read(io, ARG_STATE_ROOT, invalid[i], &fd)
               == ARG_INVALID && fd == -1);
        assert(arg_state_write(io, ARG_STATE_ROOT, invalid[i], "bad", 3)
               == ARG_INVALID);
    }
    const char *unsafe[] = {"external", "hard"};
    for (size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); ++i) {
        assert(arg_state_open_read(io, ARG_STATE_ROOT, unsafe[i], &fd)
               == ARG_FAILED && fd == -1);
        assert(arg_state_write(io, ARG_STATE_ROOT, unsafe[i], "bad", 3)
               == ARG_FAILED);
    }
    make_path(link, sizeof(link), state, "arg/external");
    struct stat info;
    assert(lstat(link, &info) == 0 && S_ISLNK(info.st_mode));
    assert_bytes(open(outside, O_RDONLY), "outside");
}

static void test_invalid_arguments(const ArgStateIo *io)
{
    assert(arg_state_io_open(NULL) == ARG_INVALID);
    arg_state_io_close(NULL);
    int fd = 42;
    assert(arg_state_lock(NULL, &fd) == ARG_INVALID && fd == -1);
    assert(arg_state_lock(io, NULL) == ARG_INVALID);
    assert(arg_state_open_read(NULL, ARG_STATE_ROOT, "file", &fd)
           == ARG_INVALID && fd == -1);
    assert(arg_state_open_read(io, ARG_STATE_ROOT, NULL, &fd)
           == ARG_INVALID && fd == -1);
    assert(arg_state_open_read(io, ARG_STATE_ROOT, "file", NULL) == ARG_INVALID);
    assert(arg_state_write(NULL, ARG_STATE_ROOT, "file", "", 0) == ARG_INVALID);
    assert(arg_state_write(io, ARG_STATE_ROOT, NULL, "", 0) == ARG_INVALID);
    assert(arg_state_write(io, ARG_STATE_ROOT, "file", NULL, 1) == ARG_INVALID);
    assert(arg_state_write(io, ARG_STATE_ROOT, "empty", NULL, 0) == ARG_OK);
    assert_state(io, ARG_STATE_ROOT, "empty", "");

    const ArgStateDirectory invalid[] = {(ArgStateDirectory)-1,
                                         (ArgStateDirectory)(ARG_STATE_APPS + 1)};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        fd = 42;
        assert(arg_state_open_read(io, invalid[i], "file", &fd)
               == ARG_INVALID && fd == -1);
        assert(arg_state_write(io, invalid[i], "file", "", 0) == ARG_INVALID);
    }
}

static void test_special_files(const ArgStateIo *io)
{
    char fifo[1024];
    make_path(fifo, sizeof(fifo), state, "arg/fifo");
    assert(mkfifo(fifo, 0600) == 0);
    int fd = 42;
    assert(arg_state_open_read(io, ARG_STATE_ROOT, "fifo", &fd)
           == ARG_FAILED && fd == -1);
    assert(arg_state_write(io, ARG_STATE_ROOT, "fifo", "bad", 3) == ARG_FAILED);
    assert(arg_state_open_read(io, ARG_STATE_ROOT, "instances", &fd)
           == ARG_FAILED && fd == -1);
    assert(arg_state_write(io, ARG_STATE_ROOT, "instances", "bad", 3)
           == ARG_FAILED);
    struct stat info;
    assert(lstat(fifo, &info) == 0 && S_ISFIFO(info.st_mode));
    assert_private_dir(state, "arg/instances");

    char lock[1024];
    make_path(lock, sizeof(lock), runtime_path, "arg/controller.lock");
    assert(mkfifo(lock, 0600) == 0);
    assert(arg_state_lock(io, &fd) == ARG_FAILED && fd == -1);
    assert(lstat(lock, &info) == 0 && S_ISFIFO(info.st_mode));
    assert(unlink(lock) == 0);
}

static void fail_syscall_with_errno(unsigned syscall_number, unsigned error)
{
    /* Inject the error only in the child running the failure test. */
    struct sock_filter instructions[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, syscall_number, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | error),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {
        .len = sizeof(instructions) / sizeof(instructions[0]),
        .filter = instructions,
    };
    assert(prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) == 0);
    assert(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0);
}

static void fail_syscall(unsigned syscall_number)
{
    fail_syscall_with_errno(syscall_number, EACCES);
}

static void assert_apps_root_error(const ArgStateIo *io, ArgResult expected)
{
    char sentinel;
    char *path = &sentinel;
    int fd = 42;
    assert(arg_state_apps_root(io, &path, &fd) == expected);
    assert(path == NULL && fd == -1);
}

static void test_apps_root_outputs(void)
{
    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_apps_root_error(NULL, ARG_INVALID);
    char sentinel;
    char *path = &sentinel;
    int fd = 42;
    assert(arg_state_apps_root(io, NULL, &fd) == ARG_INVALID && fd == -1);
    assert(arg_state_apps_root(io, &path, NULL) == ARG_INVALID && path == NULL);

    char expected[1024], *other_path;
    int other_fd;
    make_path(expected, sizeof(expected), data, "arg/apps");
    pid_t pid = fork();
    if (pid == 0) {
        char changed[1024];
        make_path(changed, sizeof(changed), fixture, "unrelated");
        assert(setenv("HOME", changed, 1) == 0);
        assert(setenv("XDG_DATA_HOME", changed, 1) == 0);
        unsigned baseline = count_open_fds();
        for (unsigned i = 0; i < 16; ++i) {
            check_apps_root(io, expected, &path, &fd);
            check_apps_root(io, expected, &other_path, &other_fd);
            assert(path != other_path && fd != other_fd);
            free(path);
            assert(close(fd) == 0);
            assert(strcmp(other_path, expected) == 0 && fcntl(other_fd, F_GETFD) >= 0);
            free(other_path);
            assert(close(other_fd) == 0);
            assert(count_open_fds() == baseline);
        }
        _exit(0);
    }
    wait_success(pid);

    check_apps_root(io, expected, &path, &fd);
    free(path);
    assert(close(fd) == 0);
    assert(arg_state_write(io, ARG_STATE_APPS, "apps-root-marker", "ok", 2)
           == ARG_OK);
    assert_state(io, ARG_STATE_APPS, "apps-root-marker", "ok");
    check_apps_root(io, expected, &path, &fd);
    arg_state_io_close(io);
    assert(strcmp(path, expected) == 0);
    assert_bytes(openat(fd, "apps-root-marker", O_RDONLY | O_NOFOLLOW), "ok");
    free(path);
    assert(close(fd) == 0);
}

static void test_apps_root_revalidation(void)
{
    char base[1024], parent[1024], path[1024], moved[1024], outside[1024];
    make_path(base, sizeof(base), fixture, "revalidate-data");
    make_path(parent, sizeof(parent), base, "arg");
    make_path(path, sizeof(path), parent, "apps");
    make_path(moved, sizeof(moved), base, "moved");
    make_path(outside, sizeof(outside), fixture, "external-apps");
    assert(mkdir(outside, 0700) == 0);

    pid_t pid = fork();
    if (pid == 0) {
        assert(setenv("XDG_DATA_HOME", base, 1) == 0);
        ArgStateIo *io;
        assert(arg_state_io_open(&io) == ARG_OK);
        unsigned baseline = count_open_fds();
        assert(rename(path, moved) == 0);
        assert_apps_root_error(io, ARG_FAILED);
        struct stat info;
        assert(lstat(path, &info) == -1 && errno == ENOENT);

        assert(mkdir(path, 0700) == 0);
        for (unsigned i = 0; i < 16; ++i)
            assert_apps_root_error(io, ARG_FAILED);
        assert(rmdir(path) == 0);
        assert(symlink(outside, path) == 0);
        assert_apps_root_error(io, ARG_FAILED);
        assert(unlink(path) == 0);
        assert(rename(moved, path) == 0);

        /* The same inode through a symlink must still fail path validation. */
        assert(rename(parent, moved) == 0);
        assert(symlink(moved, parent) == 0);
        assert_apps_root_error(io, ARG_FAILED);
        assert(unlink(parent) == 0 && rename(moved, parent) == 0);

        assert(chmod(path, 0755) == 0);
        assert_apps_root_error(io, ARG_FAILED);
        assert(chmod(path, 0700) == 0);
        assert(chmod(parent, 0755) == 0);
        assert_apps_root_error(io, ARG_FAILED);
        assert(chmod(parent, 0700) == 0);

        assert(lstat(path, &info) == 0);
        foreign_directory = &info;
        assert_apps_root_error(io, ARG_FAILED);
        foreign_directory = NULL;

        assert_apps_root(io, base, "arg/apps");
        assert(rmdir(path) == 0);
        assert_apps_root_error(io, ARG_FAILED);
        assert(lstat(path, &info) == -1 && errno == ENOENT);
        assert_private_dir(fixture, "external-apps");
        assert(count_open_fds() == baseline);
        arg_state_io_close(io);
        _exit(0);
    }
    wait_success(pid);
}

static void test_apps_root_padded_path(size_t length)
{
    static const char suffix[] = "/arg/apps";
    char padded[4201], expected[1024], base[1024];
    make_path(base, sizeof(base), fixture, "padded-data");
    make_path(expected, sizeof(expected), base, "arg/apps");
    size_t extra = length - strlen(expected);
    size_t prefix = strlen(fixture);
    memcpy(padded, base, prefix);
    memset(padded + prefix, '/', extra);
    strcpy(padded + prefix + extra, base + prefix);
    assert(strlen(padded) + sizeof(suffix) - 1 == length);
    assert(setenv("XDG_DATA_HOME", padded, 1) == 0);

    unsigned baseline = count_open_fds();
    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    char *path;
    int fd;
    assert(arg_state_apps_root(io, &path, &fd) == ARG_OK);
    struct stat named, opened;
    assert(stat(path, &named) == 0 && fstat(fd, &opened) == 0);
    assert(named.st_dev == opened.st_dev && named.st_ino == opened.st_ino);
    assert(strcmp(path, expected) == 0);
    free(path);
    assert(close(fd) == 0);
    arg_state_io_close(io);
    assert(count_open_fds() == baseline);
    assert(setenv("XDG_DATA_HOME", data, 1) == 0);
}

static void test_apps_root_long_path(size_t length)
{
    static const char suffix[] = "/arg/apps";
    char base[4201], full[4201];
    make_path(base, sizeof(base), fixture, "long-data");
    assert(mkdir(base, 0700) == 0);
    int dirs[24];
    char components[23][241];
    dirs[0] = open(base, O_DIRECTORY | O_RDONLY);
    assert(dirs[0] >= 0);
    size_t depth = 0;
    size_t used = strlen(base);
    size_t target = length - (sizeof(suffix) - 1);
    while (used < target) {
        assert(depth < sizeof(components) / sizeof(components[0]));
        size_t remaining = target - used;
        size_t bytes = remaining > 241 ? 240 : remaining - 1;
        if (remaining == bytes + 2)
            --bytes;
        assert(bytes > 0);
        char *component = components[depth];
        memset(component, 'a', bytes);
        component[bytes] = '\0';
        assert(mkdirat(dirs[depth], component, 0700) == 0);
        dirs[depth + 1] = openat(dirs[depth], component, O_DIRECTORY | O_RDONLY);
        assert(dirs[depth + 1] >= 0);
        ++depth;
        base[used++] = '/';
        memcpy(base + used, component, bytes + 1);
        used += bytes;
    }
    assert(used == target);
    memcpy(full, base, used);
    memcpy(full + used, suffix, sizeof(suffix));
    assert(strlen(full) == length);
    assert(setenv("XDG_DATA_HOME", base, 1) == 0);
    unsigned baseline = count_open_fds();
    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    struct stat named;
    if (length == 4095) {
        char *path;
        int fd;
        check_apps_root(io, full, &path, &fd);
        struct stat opened;
        assert(stat(path, &named) == 0 && fstat(fd, &opened) == 0);
        assert(named.st_dev == opened.st_dev && named.st_ino == opened.st_ino);
        free(path);
        assert(close(fd) == 0);
    } else {
        assert(stat(full, &named) == -1 && errno == ENAMETOOLONG);
        assert_apps_root_error(io, ARG_FAILED);
    }
    arg_state_io_close(io);
    assert(count_open_fds() == baseline);
    assert(setenv("XDG_DATA_HOME", data, 1) == 0);

    /* Tear down using short relative names even beyond the pathname limit. */
    int arg = openat(dirs[depth], "arg", O_RDONLY | O_DIRECTORY);
    assert(arg >= 0 && unlinkat(arg, "apps", AT_REMOVEDIR) == 0);
    assert(close(arg) == 0 && unlinkat(dirs[depth], "arg", AT_REMOVEDIR) == 0);
    while (depth > 0) {
        assert(close(dirs[depth]) == 0);
        --depth;
        assert(unlinkat(dirs[depth], components[depth], AT_REMOVEDIR) == 0);
    }
    assert(close(dirs[0]) == 0);
    make_path(base, sizeof(base), fixture, "long-data");
    assert(rmdir(base) == 0);
}

static void test_apps_root_parent_swap(void)
{
    char base[1024], moved[1024], replacement[1024], root[1024], path[1024];
    make_path(base, sizeof(base), fixture, "swap-data");
    make_path(moved, sizeof(moved), fixture, "swap-moved");
    make_path(replacement, sizeof(replacement), fixture, "swap-replacement");
    make_path(root, sizeof(root), base, "arg/apps");
    assert(mkdir(replacement, 0700) == 0);
    make_path(path, sizeof(path), replacement, "arg");
    assert(mkdir(path, 0700) == 0);
    make_path(path, sizeof(path), replacement, "arg/apps");
    assert(mkdir(path, 0700) == 0);
    assert(setenv("XDG_DATA_HOME", base, 1) == 0);

    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    char *original_path;
    int original_fd;
    check_apps_root(io, root, &original_path, &original_fd);
    unsigned baseline = count_open_fds();
    struct AppsParentSwap swap = {.path = base, .moved = moved,
                                 .replacement = replacement};
    assert(stat(base, &swap.original) == 0);
    pending_apps_swap = &swap;
    char sentinel;
    char *returned = &sentinel;
    int fd = 42;
    ArgResult result = arg_state_apps_root(io, &returned, &fd);
    assert(pending_apps_swap == NULL);
    struct stat pinned, named;
    assert(fstat(original_fd, &pinned) == 0 && stat(root, &named) == 0);
    assert(pinned.st_dev != named.st_dev || pinned.st_ino != named.st_ino);
    assert(result == ARG_FAILED && returned == NULL && fd == -1);
    assert(count_open_fds() == baseline);
    free(original_path);
    assert(close(original_fd) == 0);
    arg_state_io_close(io);
    assert(setenv("XDG_DATA_HOME", data, 1) == 0);
}

static void test_apps_root_resource_failures(void)
{
    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    char path[1024];
    make_path(path, sizeof(path), data, "arg/apps");
    unsigned baseline = count_open_fds();
    fail_strdup_path = path;
    assert_apps_root_error(io, ARG_FAILED);
    fail_strdup_path = NULL;
    assert(count_open_fds() == baseline);

    pid_t pid = fork();
    if (pid == 0) {
        fail_syscall_with_errno(SYS_fcntl, EMFILE);
        for (unsigned i = 0; i < 16; ++i)
            assert_apps_root_error(io, ARG_FAILED);
        assert(count_open_fds() == baseline);
        _exit(0);
    }
    wait_success(pid);
    assert_apps_root(io, data, "arg/apps");
    arg_state_io_close(io);
}

static void assert_only_fixture_temp(void)
{
    char path[1024];
    make_path(path, sizeof(path), state, "arg");
    DIR *dir = opendir(path);
    assert(dir != NULL);
    unsigned temporaries = 0;
    errno = 0;
    for (struct dirent *entry; (entry = readdir(dir)) != NULL;) {
        if (strncmp(entry->d_name, ".arg-tmp-", 9) == 0) {
            assert(strcmp(entry->d_name, ".arg-tmp-held") == 0);
            ++temporaries;
        }
    }
    assert(errno == 0 && closedir(dir) == 0 && temporaries == 1);
    make_path(path, sizeof(path), state, "arg/.arg-tmp-held");
    assert_bytes(open(path, O_RDONLY), "held");
}

static void test_write(const ArgStateIo *io)
{
    int old_fd;
    assert(arg_state_open_read(io, ARG_STATE_ROOT, "settings", &old_fd)
           == ARG_UNAVAILABLE && old_fd == -1);
    assert(arg_state_write(io, ARG_STATE_ROOT, "settings", "old", 3) == ARG_OK);
    assert(arg_state_open_read(io, ARG_STATE_ROOT, "settings", &old_fd) == ARG_OK);
    assert(arg_state_write(io, ARG_STATE_ROOT, "settings", "original", 8) == ARG_OK);
    assert_bytes(old_fd, "old");
    assert_state(io, ARG_STATE_ROOT, "settings", "original");

    assert(arg_state_write(io, ARG_STATE_INSTANCES, "settings", "instance", 8)
           == ARG_OK);
    assert(arg_state_write(io, ARG_STATE_APPS, "settings", "install", 7) == ARG_OK);
    assert_state(io, ARG_STATE_INSTANCES, "settings", "instance");
    assert_state(io, ARG_STATE_APPS, "settings", "install");

    char path[1024];
    make_path(path, sizeof(path), state, "arg/.arg-tmp-held");
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "held", 4) == 4 && close(fd) == 0);

    pid_t pid = fork();
    if (pid == 0) {
        struct rlimit limit = {2, 2};
        assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
        assert(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
        assert(arg_state_write(io, ARG_STATE_ROOT, "settings", "partial", 7)
               == ARG_FAILED);
        _exit(0);
    }
    wait_success(pid);
    assert_state(io, ARG_STATE_ROOT, "settings", "original");
    assert_only_fixture_temp();

    make_path(path, sizeof(path), state, "arg/settings");
    struct stat before;
    assert(lstat(path, &before) == 0);
    const unsigned failures[] = {SYS_fchmod, SYS_fsync, SYS_renameat};
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        pid = fork();
        if (pid == 0) {
            umask(0400);
            fail_syscall(failures[i]);
            unsigned baseline = count_open_fds();
            for (unsigned attempt = 0; attempt < 16; ++attempt) {
                assert(arg_state_write(io, ARG_STATE_ROOT, "settings",
                                       "replacement", 11) == ARG_FAILED);
                assert(count_open_fds() == baseline);
            }
            _exit(0);
        }
        wait_success(pid);
        struct stat after;
        assert(lstat(path, &after) == 0);
        assert(before.st_dev == after.st_dev && before.st_ino == after.st_ino);
        assert_state(io, ARG_STATE_ROOT, "settings", "original");
        assert_only_fixture_temp();
    }
}

static struct stat assert_private_file(const char *path)
{
    struct stat info;
    assert(lstat(path, &info) == 0);
    assert(S_ISREG(info.st_mode) && info.st_uid == geteuid());
    assert(info.st_nlink == 1 && (info.st_mode & 07777) == 0600);
    return info;
}

static void test_restricted_state(const ArgStateIo *io, mode_t mask)
{
    umask(mask);
    const char *name = "restricted-state";
    char path[1024];
    make_path(path, sizeof(path), state, "arg/restricted-state");
    assert(arg_state_write(io, ARG_STATE_ROOT, name, "first", 5) == ARG_OK);
    assert_state(io, ARG_STATE_ROOT, name, "first");
    struct stat before = assert_private_file(path);
    assert(arg_state_write(io, ARG_STATE_ROOT, name, "second", 6) == ARG_OK);
    assert_state(io, ARG_STATE_ROOT, name, "second");
    struct stat after = assert_private_file(path);
    assert(before.st_ino != after.st_ino);
    assert(unlink(path) == 0);
}

static void make_umask_fixture(char *base, size_t size, const char *kind,
                               mode_t mask)
{
    char name[64];
    int length = snprintf(name, sizeof(name), "%s-%04o", kind, (unsigned)mask);
    assert(length > 0 && (size_t)length < sizeof(name));
    make_path(base, size, fixture, name);
    assert(mkdir(base, 0700) == 0);
    make_runtime_fixture(base);
}

static void test_restricted_directories(mode_t mask)
{
    char base[512];
    make_umask_fixture(base, sizeof(base), "directories", mask);
    assert(setenv("HOME", base, 1) == 0);
    assert(unsetenv("XDG_STATE_HOME") == 0 && unsetenv("XDG_DATA_HOME") == 0);
    umask(mask);
    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_private_dir(base, ".local/state/arg");
    assert_private_dir(base, ".local/state/arg/instances");
    assert_private_dir(base, ".local/share/arg");
    assert_private_dir(base, ".local/share/arg/apps");
    assert(arg_state_write(io, ARG_STATE_INSTANCES, "file", "instance", 8)
           == ARG_OK);
    assert_state(io, ARG_STATE_INSTANCES, "file", "instance");
    assert(arg_state_write(io, ARG_STATE_APPS, "file", "app", 3) == ARG_OK);
    assert_state(io, ARG_STATE_APPS, "file", "app");
    int fd;
    assert(arg_state_lock(io, &fd) == ARG_OK);
    assert_private_dir(runtime_path, "arg");
    assert(close(fd) == 0);
    arg_state_io_close(io);
}

static void test_restricted_lock(const ArgStateIo *io, mode_t mask)
{
    char base[512], path[1024];
    make_umask_fixture(base, sizeof(base), "lock", mask);
    make_path(path, sizeof(path), runtime_path, "arg");
    assert(mkdir(path, 0700) == 0);
    make_path(path, sizeof(path), runtime_path, "arg/controller.lock");
    umask(mask);
    int fd;
    assert(arg_state_lock(io, &fd) == ARG_OK);
    pid_t pid = fork();
    if (pid == 0) {
        int contender;
        assert(close(fd) == 0);
        assert(arg_state_lock(io, &contender) == ARG_BUSY && contender == -1);
        _exit(0);
    }
    wait_success(pid);
    struct stat initial = assert_private_file(path);
    assert(close(fd) == 0);
    assert(arg_state_lock(io, &fd) == ARG_OK && close(fd) == 0);
    umask(022);
    assert(arg_state_lock(io, &fd) == ARG_OK && close(fd) == 0);
    struct stat final = assert_private_file(path);
    assert(initial.st_dev == final.st_dev && initial.st_ino == final.st_ino);
}

static void test_concurrent_first_lock(const ArgStateIo *io)
{
    char base[512];
    make_umask_fixture(base, sizeof(base), "concurrent", 0777);
    umask(0777);
    enum { CONTENDERS = 8 };
    int start[2], results[2], release[2];
    assert(pipe(start) == 0 && pipe(results) == 0 && pipe(release) == 0);
    pid_t children[CONTENDERS];
    for (size_t i = 0; i < CONTENDERS; ++i) {
        children[i] = fork();
        assert(children[i] >= 0);
        if (children[i] == 0) {
            assert(close(start[1]) == 0 && close(results[0]) == 0);
            assert(close(release[1]) == 0);
            char byte;
            assert(read(start[0], &byte, 1) == 0);
            int fd;
            ArgResult result = arg_state_lock(io, &fd);
            byte = result == ARG_OK ? 'L' : result == ARG_BUSY ? 'B' : 'E';
            assert(write(results[1], &byte, 1) == 1);
            if (result == ARG_OK)
                assert(read(release[0], &byte, 1) == 0 && close(fd) == 0);
            _exit(0);
        }
    }
    assert(close(results[1]) == 0 && close(start[0]) == 0 && close(release[0]) == 0);
    assert(close(start[1]) == 0);
    unsigned locked = 0, busy = 0;
    for (size_t i = 0; i < CONTENDERS; ++i) {
        char result;
        assert(read(results[0], &result, 1) == 1);
        locked += result == 'L';
        busy += result == 'B';
    }
    assert(close(release[1]) == 0 && close(results[0]) == 0);
    for (size_t i = 0; i < CONTENDERS; ++i)
        wait_success(children[i]);
    assert(locked == 1 && busy == CONTENDERS - 1);
    int fd;
    assert(arg_state_lock(io, &fd) == ARG_OK && close(fd) == 0);

    char arg[1024];
    make_path(arg, sizeof(arg), runtime_path, "arg");
    const char *directories[] = {runtime_path, arg};
    const char *expected[] = {"arg", "controller.lock"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i) {
        DIR *dir = opendir(directories[i]);
        assert(dir != NULL);
        unsigned entries = 0;
        errno = 0;
        for (struct dirent *entry; (entry = readdir(dir)) != NULL;) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                continue;
            assert(strcmp(entry->d_name, expected[i]) == 0);
            ++entries;
        }
        assert(errno == 0 && closedir(dir) == 0 && entries == 1);
    }
}

static void test_legacy_lock(const ArgStateIo *io)
{
    char base[512], arg[1024], path[1024];
    make_umask_fixture(base, sizeof(base), "legacy", 0400);
    make_path(arg, sizeof(arg), runtime_path, "arg");
    assert(mkdir(arg, 0700) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        umask(0400);
        fail_syscall(SYS_fchmod);
        int fd;
        unsigned baseline = count_open_fds();
        assert(arg_state_lock(io, &fd) == ARG_FAILED && fd == -1);
        assert(count_open_fds() == baseline);
        _exit(0);
    }
    wait_success(pid);
    /* No lock or unpublished temporary file should have been left behind. */
    assert(rmdir(arg) == 0 && mkdir(arg, 0700) == 0);
    const unsigned publication_errors[] = {ENOSYS, EINVAL};
    for (size_t i = 0; i < sizeof(publication_errors) / sizeof(publication_errors[0]); ++i) {
        pid = fork();
        if (pid == 0) {
            fail_syscall_with_errno(SYS_renameat2, publication_errors[i]);
            int fd;
            unsigned baseline = count_open_fds();
            assert(arg_state_lock(io, &fd) == ARG_FAILED && fd == -1);
            assert(count_open_fds() == baseline);
            _exit(0);
        }
        wait_success(pid);
        assert(rmdir(arg) == 0 && mkdir(arg, 0700) == 0);
    }
    make_path(path, sizeof(path), arg, "controller.lock");
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0200);
    assert(fd >= 0 && close(fd) == 0);
    struct stat original, failed;
    assert(lstat(path, &original) == 0);
    pid = fork();
    if (pid == 0) {
#ifdef SYS_fchmodat2
        fail_syscall_with_errno(SYS_fchmodat2, ENOSYS);
#endif
        unsigned baseline = count_open_fds();
        assert(arg_state_lock(io, &fd) == ARG_FAILED && fd == -1);
        assert(count_open_fds() == baseline);
        _exit(0);
    }
    wait_success(pid);
    assert(lstat(path, &failed) == 0);
    assert(original.st_ino == failed.st_ino && original.st_mode == failed.st_mode);
    assert(arg_state_lock(io, &fd) == ARG_OK && close(fd) == 0);
    struct stat repaired = assert_private_file(path);
    assert(original.st_dev == repaired.st_dev && original.st_ino == repaired.st_ino);
}

static void test_directory_initialization_failure(void)
{
    char parent[512], new_state[1024];
    make_path(parent, sizeof(parent), fixture, "directory-init-failure");
    assert(mkdir(parent, 0700) == 0);
    make_path(new_state, sizeof(new_state), parent, "state");
    const unsigned calls[] = {
        SYS_renameat2,
#ifdef SYS_fchmodat2
        SYS_fchmodat2,
#endif
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i) {
        pid_t pid = fork();
        if (pid == 0) {
            assert(setenv("XDG_STATE_HOME", new_state, 1) == 0);
            umask(0777);
            fail_syscall_with_errno(calls[i], calls[i] == SYS_renameat2 ? EINVAL : ENOSYS);
            ArgStateIo *io;
            unsigned baseline = count_open_fds();
            assert(arg_state_io_open(&io) == ARG_FAILED && io == NULL);
            assert(count_open_fds() == baseline);
            _exit(0);
        }
        wait_success(pid);
        assert(rmdir(parent) == 0);
        if (i + 1 < sizeof(calls) / sizeof(calls[0]))
            assert(mkdir(parent, 0700) == 0);
    }
}

static void test_restrictive_umask(const ArgStateIo *io)
{
    const mode_t masks[] = {0400, 0077, 0777};
    for (size_t i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i) {
        pid_t pid = fork();
        if (pid == 0) {
            test_restricted_state(io, masks[i]);
            umask(022);
            test_restricted_lock(io, masks[i]);
            umask(022);
            test_restricted_directories(masks[i]);
            _exit(0);
        }
        wait_success(pid);
    }
    pid_t pid = fork();
    if (pid == 0) {
        test_concurrent_first_lock(io);
        umask(022);
        test_legacy_lock(io);
        _exit(0);
    }
    wait_success(pid);
    test_directory_initialization_failure();
}

static void test_lock(const ArgStateIo *io)
{
    int lock, other;
    unsigned baseline = count_open_fds();
    assert(arg_state_lock(io, &lock) == ARG_OK);
    assert((fcntl(lock, F_GETFD) & FD_CLOEXEC) != 0);
    assert(arg_state_lock(io, &other) == ARG_BUSY && other == -1);
    assert(count_open_fds() == baseline + 1);

    pid_t pid = fork();
    if (pid == 0) {
        assert(close(lock) == 0);
        assert(arg_state_lock(io, &other) == ARG_BUSY && other == -1);
        _exit(0);
    }
    wait_success(pid);

    pid = fork();
    if (pid == 0) {
        char fd_number[32];
        snprintf(fd_number, sizeof(fd_number), "%d", lock);
        execl("/proc/self/exe", "test_state_io", fd_number, (char *)NULL);
        _exit(1);
    }
    wait_success(pid);
    assert(close(lock) == 0);
    assert(arg_state_lock(io, &other) == ARG_OK && close(other) == 0);
    assert(count_open_fds() == baseline);
}

static void test_lock_after_kill(const ArgStateIo *io)
{
    int ready[2];
    assert(pipe(ready) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        int lock;
        assert(close(ready[0]) == 0);
        assert(arg_state_lock(io, &lock) == ARG_OK);
        assert(write(ready[1], "r", 1) == 1);
        for (;;)
            pause();
    }
    assert(pid > 0 && close(ready[1]) == 0);
    char signal_byte;
    assert(read(ready[0], &signal_byte, 1) == 1 && signal_byte == 'r');
    assert(close(ready[0]) == 0);
    int lock;
    ArgResult competing = arg_state_lock(io, &lock);
    assert(kill(pid, SIGKILL) == 0);
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(competing == ARG_BUSY && lock == -1);
    assert(arg_state_lock(io, &lock) == ARG_OK && close(lock) == 0);
}

static void test_lock_distinct_roots(const ArgStateIo *io)
{
    int first, second;
    assert(arg_state_lock(io, &first) == ARG_OK);
    char alternate[1024], alternate_data[1024], alternate_home[1024];
    make_path(alternate, sizeof(alternate), fixture, "alternate-state");
    make_path(alternate_data, sizeof(alternate_data), fixture, "alternate-data");
    make_path(alternate_home, sizeof(alternate_home), fixture, "alternate-home");
    assert(setenv("XDG_STATE_HOME", alternate, 1) == 0);
    assert(setenv("XDG_DATA_HOME", alternate_data, 1) == 0);
    assert(setenv("HOME", alternate_home, 1) == 0);
    assert(setenv("XDG_RUNTIME_DIR", alternate, 1) == 0);
    ArgStateIo *other;
    assert(arg_state_io_open(&other) == ARG_OK);
    assert(arg_state_lock(other, &second) == ARG_BUSY && second == -1);
    pid_t pid = fork();
    if (pid == 0) {
        assert(close(first) == 0);
        assert(arg_state_lock(other, &second) == ARG_BUSY && second == -1);
        _exit(0);
    }
    wait_success(pid);
    struct stat first_file, second_file;
    assert(fstat(first, &first_file) == 0);
    assert(close(first) == 0);
    assert(arg_state_lock(other, &second) == ARG_OK);
    assert(fstat(second, &second_file) == 0);
    assert(first_file.st_dev == second_file.st_dev &&
           first_file.st_ino == second_file.st_ino);
    assert(close(second) == 0);
    arg_state_io_close(other);
    assert(setenv("XDG_STATE_HOME", state, 1) == 0);
    assert(setenv("XDG_DATA_HOME", data, 1) == 0);
    assert(setenv("HOME", fixture, 1) == 0);
    assert(unsetenv("XDG_RUNTIME_DIR") == 0);
}

static void assert_lock_failed(const ArgStateIo *io)
{
    unsigned baseline = count_open_fds();
    int fd = 42;
    assert(arg_state_lock(io, &fd) == ARG_FAILED && fd == -1);
    assert(count_open_fds() == baseline);
}

static void test_unsafe_runtime(const ArgStateIo *io)
{
    assert(chmod(users_path, 0775) == 0);
    assert_lock_failed(io);
    assert(chmod(users_path, 0755) == 0);
    assert(chmod(runtime_path, 0755) == 0);
    assert_lock_failed(io);
    assert(chmod(runtime_path, 0700) == 0);

    char saved[1024];
    make_path(saved, sizeof(saved), fixture, "saved-runtime");
    assert(rename(runtime_path, saved) == 0);
    assert(setenv("XDG_RUNTIME_DIR", saved, 1) == 0);
    assert_lock_failed(io);
    ArgStateIo *storage;
    assert(arg_state_io_open(&storage) == ARG_OK);
    assert(arg_state_write(storage, ARG_STATE_ROOT, "without-runtime", "ok", 2)
           == ARG_OK);
    assert_state(storage, ARG_STATE_ROOT, "without-runtime", "ok");
    arg_state_io_close(storage);
    assert(symlink(saved, runtime_path) == 0);
    assert_lock_failed(io);
    assert(unlink(runtime_path) == 0 && rename(saved, runtime_path) == 0);
    assert(unsetenv("XDG_RUNTIME_DIR") == 0);

    char arg[1024];
    make_path(arg, sizeof(arg), runtime_path, "arg");
    assert(chmod(arg, 0755) == 0);
    assert_lock_failed(io);
    assert(chmod(arg, 0700) == 0);
    assert(rename(arg, saved) == 0 && symlink(saved, arg) == 0);
    assert_lock_failed(io);
    assert(unlink(arg) == 0 && rename(saved, arg) == 0);

    char lock[1024], alias[1024];
    make_path(lock, sizeof(lock), arg, "controller.lock");
    assert(chmod(lock, 0644) == 0);
    assert_lock_failed(io);
    assert(chmod(lock, 0600) == 0);
    make_path(alias, sizeof(alias), fixture, "lock-hard-link");
    assert(link(lock, alias) == 0);
    assert_lock_failed(io);
    struct stat info;
    assert(lstat(alias, &info) == 0 && info.st_nlink == 2);
    assert(unlink(alias) == 0);
}

static void test_repeated_operations(void)
{
    unsigned baseline = count_open_fds();
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        ArgStateIo *io;
        assert(arg_state_io_open(&io) == ARG_OK);
        assert(arg_state_write(io, ARG_STATE_ROOT, "repeated", "ok", 2) == ARG_OK);
        assert_state(io, ARG_STATE_ROOT, "repeated", "ok");
        int fd, other;
        assert(arg_state_open_read(io, ARG_STATE_ROOT, "external", &fd)
               == ARG_FAILED && fd == -1);
        assert(arg_state_lock(io, &fd) == ARG_OK);
        assert(arg_state_lock(io, &other) == ARG_BUSY && other == -1);
        assert(close(fd) == 0);
        arg_state_io_close(io);
        assert(count_open_fds() == baseline);
    }
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        int fd = atoi(argv[1]);
        return fcntl(fd, F_GETFD) == -1 && errno == EBADF ? 0 : 1;
    }

    assert(mkdtemp(fixture) != NULL);
    assert(atexit(cleanup) == 0);
    umask(022);
    assert(setenv("HOME", fixture, 1) == 0);
    make_path(state, sizeof(state), fixture, "state");
    make_path(data, sizeof(data), fixture, "data");
    make_runtime_fixture(fixture);
    test_paths();
    test_apps_root_outputs();
    test_apps_root_revalidation();
    const size_t path_lengths[] = {4095, 4096, 4200};
    for (size_t i = 0; i < sizeof(path_lengths) / sizeof(path_lengths[0]); ++i) {
        test_apps_root_padded_path(path_lengths[i]);
        test_apps_root_long_path(path_lengths[i]);
    }
    test_apps_root_parent_swap();
    test_apps_root_resource_failures();

    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    test_invalid_arguments(io);
    /* Provision an empty ARG directory for unsafe fixture entries. */
    char arg[1024];
    make_path(arg, sizeof(arg), runtime_path, "arg");
    assert(mkdir(arg, 0700) == 0);
    test_special_files(io);
    test_write(io);
    test_boundary(io);
    assert(rmdir(arg) == 0);
    test_lock(io);
    assert_private_dir(runtime_path, "arg");
    test_lock_after_kill(io);
    test_lock_distinct_roots(io);
    test_unsafe_runtime(io);
    test_restrictive_umask(io);
    arg_state_io_close(io);
    test_repeated_operations();
    puts("test_state_io: PASS");
    return 0;
}
