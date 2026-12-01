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

/* Test executable interposition. The product object still uses the fixed
 * /run path. Only that open and the two fixture system owners are simulated.
 */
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
    }
    return result;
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

static void make_runtime_fixture(void)
{
    make_path(run_path, sizeof(run_path), fixture, "run");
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

static void test_paths(void)
{
    ArgStateIo *io;
    unsigned baseline = count_open_fds();
    assert(unsetenv("XDG_STATE_HOME") == 0);
    assert(unsetenv("XDG_DATA_HOME") == 0);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_private_dir(fixture, ".local/state/arg/instances");
    assert_private_dir(fixture, ".local/share/arg/apps");
    arg_state_io_close(io);

    assert(setenv("XDG_STATE_HOME", "relative", 1) == 0);
    assert(setenv("XDG_DATA_HOME", "", 1) == 0);
    assert(unsetenv("HOME") == 0);
    assert(arg_state_io_open(&io) == ARG_INVALID && io == NULL);
    assert(setenv("HOME", "relative-home", 1) == 0);
    assert(arg_state_io_open(&io) == ARG_INVALID && io == NULL);
    assert(setenv("HOME", fixture, 1) == 0);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert(arg_state_write(io, ARG_STATE_ROOT, "fallback", "", 0) == ARG_OK);
    char path[1024];
    make_path(path, sizeof(path), fixture, ".local/state/arg/fallback");
    assert_bytes(open(path, O_RDONLY), "");
    arg_state_io_close(io);

    make_path(path, sizeof(path), fixture, "unused/../state");
    assert(setenv("XDG_STATE_HOME", path, 1) == 0);
    assert(arg_state_io_open(&io) == ARG_INVALID && io == NULL);
    make_path(path, sizeof(path), fixture, "unused");
    assert(access(path, F_OK) == -1 && errno == ENOENT);

    assert(setenv("XDG_STATE_HOME", state, 1) == 0);
    assert(setenv("XDG_DATA_HOME", data, 1) == 0);
    assert(unsetenv("HOME") == 0);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert_private_dir(state, "arg");
    assert_private_dir(state, "arg/instances");
    assert_private_dir(data, "arg/apps");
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

static void fail_syscall(unsigned syscall_number)
{
    /* Inject the error only in the child running the failure test. */
    struct sock_filter instructions[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, syscall_number, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {
        .len = sizeof(instructions) / sizeof(instructions[0]),
        .filter = instructions,
    };
    assert(prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) == 0);
    assert(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0);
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

    const unsigned failures[] = {SYS_fsync, SYS_renameat};
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        pid = fork();
        if (pid == 0) {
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
        assert_state(io, ARG_STATE_ROOT, "settings", "original");
        assert_only_fixture_temp();
    }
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
    make_runtime_fixture();
    test_paths();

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
    arg_state_io_close(io);
    test_repeated_operations();
    puts("test_state_io: PASS");
    return 0;
}
