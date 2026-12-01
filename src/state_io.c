#define _GNU_SOURCE
#include "state_io.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOCK_NAME "controller.lock"
#define TEMP_PREFIX ".arg-tmp-"
#define TEMP_NAME_SIZE (sizeof(TEMP_PREFIX) + 16)

struct ArgStateIo {
    int roots[ARG_STATE_APPS + 1];
};

#define DIRECTORY_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

static int open_directory(int parent, const char *name, bool private)
{
    int fd = openat(parent, name, DIRECTORY_FLAGS);
    if (fd < 0 && errno == ENOENT) {
        if (mkdirat(parent, name, 0700) < 0 && errno != EEXIST)
            return -1;
        fd = openat(parent, name, DIRECTORY_FLAGS);
    }
    if (fd < 0)
        return -1;

    struct stat info;
    uid_t user = geteuid();
    if (fstat(fd, &info) == 0) {
        bool writable = (info.st_mode & 0022) != 0;
        if (private) {
            if (info.st_uid == user && (info.st_mode & 0077) == 0)
                return fd;
        } else if (info.st_uid == user || info.st_uid == 0) {
            /* Sticky directories such as /tmp protect owned children. */
            if (!writable || (info.st_mode & S_ISVTX) != 0)
                return fd;
        }
        errno = EPERM;
    }
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static int open_base(const char *path)
{
    char *copy = strdup(path);
    if (copy == NULL)
        return -1;

    /* Validate the complete path before creating any components. */
    char *cursor = copy;
    for (char *part; (part = strsep(&cursor, "/")) != NULL;) {
        if (strcmp(part, ".") == 0 || strcmp(part, "..") == 0) {
            free(copy);
            errno = EINVAL;
            return -1;
        }
    }
    memcpy(copy, path, strlen(path) + 1);

    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    cursor = copy;
    for (char *part; fd >= 0 && (part = strsep(&cursor, "/")) != NULL;) {
        if (*part == '\0')
            continue;
        int next = open_directory(fd, part, false);
        close(fd);
        fd = next;
    }
    free(copy);
    return fd;
}

static int open_xdg_arg(const char *variable, const char *fallback)
{
    const char *base = getenv(variable);
    char *path = NULL;
    if (base == NULL || base[0] != '/') {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] != '/') {
            errno = EINVAL;
            return -1;
        }
        if (asprintf(&path, "%s/%s", home, fallback) < 0)
            return -1;
        base = path;
    }
    int parent = open_base(base);
    free(path);
    if (parent < 0)
        return -1;

    int fd = open_directory(parent, "arg", true);
    close(parent);
    return fd;
}

ArgResult arg_state_io_open(ArgStateIo **out)
{
    if (out == NULL)
        return ARG_INVALID;
    *out = NULL;

    ArgStateIo *io = malloc(sizeof(*io));
    if (io == NULL)
        return ARG_FAILED;
    for (size_t i = 0; i < sizeof(io->roots) / sizeof(io->roots[0]); ++i)
        io->roots[i] = -1;

    io->roots[ARG_STATE_ROOT] = open_xdg_arg("XDG_STATE_HOME", ".local/state");
    if (io->roots[ARG_STATE_ROOT] < 0)
        goto fail;

    io->roots[ARG_STATE_INSTANCES] = open_directory(io->roots[ARG_STATE_ROOT],
                                                    "instances", true);
    if (io->roots[ARG_STATE_INSTANCES] < 0)
        goto fail;

    int data = open_xdg_arg("XDG_DATA_HOME", ".local/share");
    if (data < 0)
        goto fail;
    io->roots[ARG_STATE_APPS] = open_directory(data, "apps", true);
    close(data);
    if (io->roots[ARG_STATE_APPS] < 0)
        goto fail;

    *out = io;
    return ARG_OK;

fail:
    {
        ArgResult result = errno == EINVAL ? ARG_INVALID : ARG_FAILED;
        arg_state_io_close(io);
        return result;
    }
}

void arg_state_io_close(ArgStateIo *io)
{
    if (io == NULL)
        return;
    for (size_t i = 0; i < sizeof(io->roots) / sizeof(io->roots[0]); ++i) {
        if (io->roots[i] >= 0)
            close(io->roots[i]);
    }
    free(io);
}

static bool valid_name(const char *name)
{
    return name != NULL && *name != '\0' && strchr(name, '/') == NULL &&
           strcmp(name, ".") != 0 && strcmp(name, "..") != 0 &&
           strcmp(name, LOCK_NAME) != 0 &&
           strncmp(name, TEMP_PREFIX, sizeof(TEMP_PREFIX) - 1) != 0;
}

static bool safe_file(const struct stat *info, bool allow_unlinked,
                      mode_t forbidden_permissions)
{
    return S_ISREG(info->st_mode) && info->st_uid == geteuid() &&
           (info->st_nlink == 1 || (allow_unlinked && info->st_nlink == 0)) &&
           (info->st_mode & forbidden_permissions) == 0;
}

static int open_file(int parent, const char *name, int flags)
{
    struct stat info;
    bool may_create = (flags & O_CREAT) != 0;
    mode_t forbidden_permissions = may_create ? 0077 : 0022;
    /* Reject known special files before open can invoke their handlers. */
    if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!safe_file(&info, false, forbidden_permissions)) {
            errno = EPERM;
            return -1;
        }
    } else if (!may_create || errno != ENOENT) {
        return -1;
    }

    int fd = openat(parent, name, flags | O_NOFOLLOW | O_CLOEXEC |
                                  O_NONBLOCK | O_NOCTTY, 0600);
    if (fd < 0)
        return -1;
    /* A concurrent atomic replacement can unlink the reader's old inode. */
    if (fstat(fd, &info) == 0 && safe_file(&info, !may_create,
                                          forbidden_permissions))
        return fd;
    close(fd);
    errno = EPERM;
    return -1;
}

ArgResult arg_state_open_read(const ArgStateIo *io, ArgStateDirectory directory,
                              const char *name, int *out_fd)
{
    if (out_fd == NULL)
        return ARG_INVALID;
    *out_fd = -1;
    if (io == NULL || directory < ARG_STATE_ROOT || directory > ARG_STATE_APPS ||
        !valid_name(name))
        return ARG_INVALID;

    int fd = open_file(io->roots[directory], name, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? ARG_UNAVAILABLE : ARG_FAILED;
    *out_fd = fd;
    return ARG_OK;
}

static int create_temp(int parent, char name[TEMP_NAME_SIZE])
{
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        uint64_t key;
        ssize_t count;
        do {
            count = getrandom(&key, sizeof(key), 0);
        } while (count < 0 && errno == EINTR);
        if (count != sizeof(key))
            return -1;
        snprintf(name, TEMP_NAME_SIZE, TEMP_PREFIX "%016" PRIx64, key);
        int fd = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
                                    O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST)
            return fd;
    }
    return -1;
}

static bool write_all(int fd, const unsigned char *data, size_t size)
{
    while (size > 0) {
        size_t chunk = size > SSIZE_MAX ? SSIZE_MAX : size;
        ssize_t count = write(fd, data, chunk);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        data += count;
        size -= (size_t)count;
    }
    return fsync(fd) == 0;
}

ArgResult arg_state_write(const ArgStateIo *io, ArgStateDirectory directory,
                          const char *name, const void *data, size_t size)
{
    if (io == NULL || directory < ARG_STATE_ROOT || directory > ARG_STATE_APPS ||
        !valid_name(name) || (data == NULL && size != 0))
        return ARG_INVALID;

    int parent = io->roots[directory];
    struct stat info;
    if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!safe_file(&info, false, 0022))
            return ARG_FAILED;
    } else if (errno != ENOENT) {
        return ARG_FAILED;
    }

    char temp[TEMP_NAME_SIZE];
    int fd = create_temp(parent, temp);
    if (fd < 0)
        return ARG_FAILED;

    bool written = write_all(fd, data, size);
    int closed = close(fd);
    if (written && closed == 0 && renameat(parent, temp, parent, name) == 0)
        return ARG_OK;

    unlinkat(parent, temp, 0);
    return ARG_FAILED;
}

/* Only logind (or the system administrator) provisions /run/user/<uid>. */
static int checked_runtime_directory(int fd, uid_t owner, mode_t mask,
                                     mode_t permissions)
{
    if (fd < 0)
        return -1;
    struct stat info;
    if (fstat(fd, &info) == 0 && S_ISDIR(info.st_mode) &&
        info.st_uid == owner && (info.st_mode & mask) == permissions)
        return fd;
    close(fd);
    return -1;
}

static int open_lock_directory(void)
{
    int run = checked_runtime_directory(open("/run", DIRECTORY_FLAGS),
                                        0, 0022, 0);
    if (run < 0)
        return -1;
    int users = checked_runtime_directory(openat(run, "user", DIRECTORY_FLAGS),
                                          0, 0022, 0);
    close(run);
    if (users < 0)
        return -1;

    uid_t uid = geteuid();
    char name[sizeof(uintmax_t) * CHAR_BIT + 1];
    snprintf(name, sizeof(name), "%ju", (uintmax_t)uid);
    int runtime = checked_runtime_directory(openat(users, name, DIRECTORY_FLAGS),
                                            uid, 0777, 0700);
    close(users);
    if (runtime < 0)
        return -1;

    int directory = open_directory(runtime, "arg", true);
    close(runtime);
    return directory;
}

ArgResult arg_state_lock(const ArgStateIo *io, int *out_fd)
{
    if (out_fd == NULL)
        return ARG_INVALID;
    *out_fd = -1;
    if (io == NULL)
        return ARG_INVALID;

    int directory = open_lock_directory();
    if (directory < 0)
        return ARG_FAILED;
    int fd = open_file(directory, LOCK_NAME, O_RDWR | O_CREAT);
    close(directory);
    if (fd < 0)
        return ARG_FAILED;
    int result;
    do {
        result = flock(fd, LOCK_EX | LOCK_NB);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        int error = errno;
        close(fd);
        return error == EWOULDBLOCK ? ARG_BUSY : ARG_FAILED;
    }
    *out_fd = fd;
    return ARG_OK;
}
