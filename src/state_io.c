#define _GNU_SOURCE
#include "state_io.h"
#include "state_io_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define LOCK_NAME "controller.lock"
#define APPS_SUFFIX "/arg/apps"
#define TEMP_PREFIX ".arg-tmp-"
#define TEMP_NAME_SIZE (sizeof(TEMP_PREFIX) + 16)

struct ArgStateIo {
    int roots[ARG_STATE_APPS + 1];
    char *apps_path;
};

#define DIRECTORY_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

static int temp_name(char name[TEMP_NAME_SIZE])
{
    uint64_t key;
    ssize_t count;
    do {
        count = getrandom(&key, sizeof(key), 0);
    } while (count < 0 && errno == EINTR);
    if (count != sizeof(key)) {
        if (count >= 0)
            errno = EIO;
        return -1;
    }
    snprintf(name, TEMP_NAME_SIZE, TEMP_PREFIX "%016" PRIx64, key);
    return 0;
}

/* An O_PATH descriptor pins an inode even when umask removed all access. */
static int chmod_path_fd(int fd, mode_t mode)
{
#ifdef SYS_fchmodat2
    return (int)syscall(SYS_fchmodat2, fd, "", mode, AT_EMPTY_PATH);
#else
    (void)fd;
    (void)mode;
    errno = ENOSYS;
    return -1;
#endif
}

static int create_directory(int parent, const char *name)
{
    char temp[TEMP_NAME_SIZE];
    bool created = false;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        if (temp_name(temp) < 0)
            return -1;
        if (mkdirat(parent, temp, 0700) == 0) {
            created = true;
            break;
        }
        if (errno != EEXIST)
            return -1;
    }
    if (!created) {
        errno = EAGAIN;
        return -1;
    }

    /* Publish only after the directory is usable by every contender. */
    int fd = openat(parent, temp, O_PATH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    int result = -1;
    if (fd >= 0) {
        struct stat info;
        if (fstat(fd, &info) == 0 && S_ISDIR(info.st_mode) &&
            info.st_uid == geteuid() && chmod_path_fd(fd, 0700) == 0 &&
            fstat(fd, &info) == 0 && (info.st_mode & 07777) == 0700) {
            result = renameat2(parent, temp, parent, name, RENAME_NOREPLACE);
        } else {
            errno = EPERM;
        }
    }
    int error = errno;
    if (fd >= 0)
        close(fd);
    if (result < 0) {
        unlinkat(parent, temp, AT_REMOVEDIR);
        /* A filesystem can reject RENAME_NOREPLACE with EINVAL. */
        errno = error == EINVAL ? ENOTSUP : error;
    }
    return result;
}

static int open_directory(int parent, const char *name, bool private, bool create)
{
    int fd = openat(parent, name, DIRECTORY_FLAGS);
    if (fd < 0 && errno == ENOENT && create) {
        if (create_directory(parent, name) < 0 && errno != EEXIST)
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

static int open_base(const char *path, size_t length, bool create)
{
    char *copy = strndup(path, length);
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
    memcpy(copy, path, length);
    copy[length] = '\0';

    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    cursor = copy;
    for (char *part; fd >= 0 && (part = strsep(&cursor, "/")) != NULL;) {
        if (*part == '\0')
            continue;
        int next = open_directory(fd, part, false, create);
        close(fd);
        fd = next;
    }
    free(copy);
    return fd;
}

static char *xdg_base(const char *variable, const char *fallback)
{
    const char *base = getenv(variable);
    if (base != NULL && base[0] == '/')
        return strdup(base);

    const char *home = getenv("HOME");
    if (home == NULL || home[0] != '/') {
        errno = EINVAL;
        return NULL;
    }

    char *path;
    if (asprintf(&path, "%s/%s", home, fallback) < 0)
        return NULL;
    return path;
}

static int open_arg_directory(const char *base, size_t length, bool create)
{
    int parent = open_base(base, length, create);
    if (parent < 0)
        return -1;

    int fd = open_directory(parent, "arg", true, create);
    close(parent);
    return fd;
}

static char *resolve_apps_path(void)
{
    char *base = xdg_base("XDG_DATA_HOME", ".local/share");
    if (base == NULL)
        return NULL;

    char *end = base;
    for (const char *part = base; *part != '\0'; ++part) {
        if (*part != '/' || end == base || end[-1] != '/')
            *end++ = *part;
    }
    if (end != base && end[-1] == '/')
        --end;
    *end = '\0';

    char *path;
    int result = asprintf(&path, "%s" APPS_SUFFIX, base);
    free(base);
    return result < 0 ? NULL : path;
}

static int open_apps_directory(const char *path, bool create)
{
    /* Walk the XDG base and check both managed components as private. */
    size_t base_length = strlen(path) - (sizeof(APPS_SUFFIX) - 1);
    int parent = open_arg_directory(path, base_length, create);
    if (parent < 0)
        return -1;

    int fd = open_directory(parent, "apps", true, create);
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
    io->apps_path = NULL;
    for (size_t i = 0; i < sizeof(io->roots) / sizeof(io->roots[0]); ++i)
        io->roots[i] = -1;

    char *state = xdg_base("XDG_STATE_HOME", ".local/state");
    if (state == NULL)
        goto fail;
    io->roots[ARG_STATE_ROOT] = open_arg_directory(state, strlen(state), true);
    free(state);
    if (io->roots[ARG_STATE_ROOT] < 0)
        goto fail;

    io->roots[ARG_STATE_INSTANCES] = open_directory(io->roots[ARG_STATE_ROOT],
                                                    "instances", true, true);
    if (io->roots[ARG_STATE_INSTANCES] < 0)
        goto fail;

    io->apps_path = resolve_apps_path();
    if (io->apps_path == NULL)
        goto fail;
    io->roots[ARG_STATE_APPS] = open_apps_directory(io->apps_path, true);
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
    free(io->apps_path);
    free(io);
}

static bool whole_path_matches(const char *path, const struct stat *pinned)
{
    /* Resolve the complete exported name as well as walking its components. */
    const struct open_how how = {
        .flags = O_PATH | O_DIRECTORY | O_CLOEXEC,
        .resolve = RESOLVE_NO_SYMLINKS,
    };
    int fd = (int)syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how));
    if (fd < 0)
        return false;

    struct stat named;
    bool matches = fstat(fd, &named) == 0 && named.st_dev == pinned->st_dev &&
                   named.st_ino == pinned->st_ino;
    close(fd);
    return matches;
}

ArgResult arg_state_apps_root(const ArgStateIo *io, char **out_path,
                              int *out_dir_fd)
{
    if (out_path != NULL)
        *out_path = NULL;
    if (out_dir_fd != NULL)
        *out_dir_fd = -1;
    if (io == NULL || out_path == NULL || out_dir_fd == NULL)
        return ARG_INVALID;

    int original = io->roots[ARG_STATE_APPS];
    int reopened = open_apps_directory(io->apps_path, false);
    if (reopened < 0)
        return ARG_FAILED;

    struct stat pinned, current;
    bool matches = fstat(original, &pinned) == 0 &&
                   fstat(reopened, &current) == 0 &&
                   pinned.st_dev == current.st_dev &&
                   pinned.st_ino == current.st_ino;
    close(reopened);
    if (!matches || !whole_path_matches(io->apps_path, &pinned))
        return ARG_FAILED;

    int fd = fcntl(original, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return ARG_FAILED;
    char *path = strdup(io->apps_path);
    if (path == NULL) {
        close(fd);
        return ARG_FAILED;
    }

    *out_path = path;
    *out_dir_fd = fd;
    return ARG_OK;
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

static int open_state_file(int parent, const char *name)
{
    struct stat info;
    /* Reject known special files before open can invoke their handlers. */
    if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) < 0)
        return -1;
    if (!safe_file(&info, false, 0022)) {
        errno = EPERM;
        return -1;
    }

    int fd = openat(parent, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC |
                                  O_NONBLOCK | O_NOCTTY);
    if (fd < 0)
        return -1;
    /* A concurrent atomic replacement can unlink the reader's old inode. */
    if (fstat(fd, &info) == 0 && safe_file(&info, true, 0022))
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

    return arg_state_read_at(io->roots[directory], name, out_fd);
}

ArgResult arg_state_read_at(int directory, const char *name, int *out_fd)
{
    if (!out_fd)
        return ARG_INVALID;
    *out_fd = -1;
    if (directory < 0 || !valid_name(name))
        return ARG_INVALID;
    int fd = open_state_file(directory, name);
    if (fd < 0)
        return errno == ENOENT ? ARG_UNAVAILABLE : ARG_FAILED;
    *out_fd = fd;
    return ARG_OK;
}

static int create_temp(int parent, char name[TEMP_NAME_SIZE], int access_mode)
{
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        if (temp_name(name) < 0)
            return -1;
        int fd = openat(parent, name, access_mode | O_CREAT | O_EXCL |
                                    O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST)
                continue;
            return -1;
        }

        struct stat info;
        if (fchmod(fd, 0600) == 0 && fstat(fd, &info) == 0 &&
            safe_file(&info, false, 0077) && (info.st_mode & 07777) == 0600)
            return fd;
        close(fd);
        unlinkat(parent, name, 0);
        /* Only a failed exclusive create can signal a name collision. */
        errno = EPERM;
        return -1;
    }
    errno = EAGAIN;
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

    return arg_state_write_at(io->roots[directory], name, data, size);
}

ArgResult arg_state_write_at(int parent, const char *name, const void *data, size_t size)
{
    if (parent < 0 || !valid_name(name) || (!data && size))
        return ARG_INVALID;
    struct stat info;
    if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!safe_file(&info, false, 0022))
            return ARG_FAILED;
    } else if (errno != ENOENT) {
        return ARG_FAILED;
    }

    char temp[TEMP_NAME_SIZE];
    int fd = create_temp(parent, temp, O_WRONLY);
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

int arg_state_runtime_open(void)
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

    int directory = open_directory(runtime, "arg", true, true);
    close(runtime);
    return directory;
}

static int open_existing_lock(int directory)
{
    int path = openat(directory, LOCK_NAME, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (path < 0)
        return -1;

    struct stat pinned;
    int fd = -1;
    if (fstat(path, &pinned) == 0 && safe_file(&pinned, false, 0077)) {
        /* A previous version could leave the owner without read/write access. */
        if ((pinned.st_mode & 0600) == 0600 || chmod_path_fd(path, 0600) == 0) {
            fd = openat(directory, LOCK_NAME, O_RDWR | O_NOFOLLOW | O_CLOEXEC |
                                             O_NONBLOCK | O_NOCTTY);
            if (fd >= 0) {
                struct stat opened;
                if (fstat(fd, &opened) == 0 && safe_file(&opened, false, 0077) &&
                    (opened.st_mode & 0600) == 0600 &&
                    opened.st_dev == pinned.st_dev && opened.st_ino == pinned.st_ino) {
                    close(path);
                    return fd;
                }
                close(fd);
            }
        }
    }
    close(path);
    errno = EPERM;
    return -1;
}

static int open_controller_lock(int directory)
{
    int fd = open_existing_lock(directory);
    if (fd >= 0 || errno != ENOENT)
        return fd;

    char temp[TEMP_NAME_SIZE];
    fd = create_temp(directory, temp, O_RDWR);
    if (fd < 0)
        return -1;
    /* One initialized inode wins publication. All other callers open it. */
    if (renameat2(directory, temp, directory, LOCK_NAME, RENAME_NOREPLACE) == 0)
        return fd;

    int error = errno;
    close(fd);
    unlinkat(directory, temp, 0);
    return error == EEXIST ? open_existing_lock(directory) : -1;
}

ArgResult arg_state_lock(const ArgStateIo *io, int *out_fd)
{
    if (out_fd == NULL)
        return ARG_INVALID;
    *out_fd = -1;
    if (io == NULL)
        return ARG_INVALID;

    int directory = arg_state_runtime_open();
    if (directory < 0)
        return ARG_FAILED;
    int fd = open_controller_lock(directory);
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
