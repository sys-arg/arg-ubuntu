#define _GNU_SOURCE
#include "application_registry.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <limits.h>
#include <linux/close_range.h>
#include <linux/openat2.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__)
#define HOST_MACHINE EM_X86_64
#define NPM_ARCH "x64"
#define CODEX_TRIPLE "x86_64-unknown-linux-musl"
#elif defined(__aarch64__)
#define HOST_MACHINE EM_AARCH64
#define NPM_ARCH "arm64"
#define CODEX_TRIPLE "aarch64-unknown-linux-musl"
#else
#define HOST_MACHINE EM_NONE
#define NPM_ARCH "unsupported"
#define CODEX_TRIPLE "unsupported"
#endif

enum { CODEX, CLAUDE, CHROME, VSCODE, PROGRAM_COUNT };
enum { MAX_DEPS = 7, TEXT_LIMIT = 256 * 1024, PROBE_OUTPUT = 128 * 1024,
       PROBE_MS = 1000 };

typedef struct {
    const char *id;
    ArgGroupId group;
    const char *label;
    const char *names[9];
    const char *official[7]; /* Relative entries are under the captured HOME. */
} ProgramSpec;

static const ProgramSpec catalog[] = {
    [CODEX] = {"codex", ARG_GROUP_AGENT, "Codex CLI",
               {"codex", "codex.exe", "codex.cmd", "codex.ps1"},
               {".local/bin/codex", ".codex/packages/standalone/current/bin/codex",
                ".codex/packages/standalone/current/codex",
                "/usr/local/bin/codex", "/usr/bin/codex"}},
    [CLAUDE] = {"claude", ARG_GROUP_AGENT, "Claude Code",
                {"claude", "claude.exe", "claude.cmd", "claude.ps1"},
                {".local/bin/claude", "/usr/local/bin/claude", "/usr/bin/claude"}},
    [CHROME] = {"chrome", ARG_GROUP_APP, "Google Chrome",
                {"google-chrome-stable", "google-chrome", "chrome.exe"},
                {"/usr/bin/google-chrome-stable", "/usr/bin/google-chrome",
                 "/opt/google/chrome/google-chrome", "/opt/google/chrome/chrome"}},
    [VSCODE] = {"vscode", ARG_GROUP_APP, "VS Code",
                {"code", "Code.exe", "code.exe", "code.cmd"},
                {"/usr/bin/code", "/usr/share/code/bin/code", "/usr/share/code/code"}},
};

static const char managed_entry[] = "vscode/current/code";
static const char *const chrome_tools[] = {"readlink", "dirname", "cat"};

enum { ENV_PATH, ENV_HOME, ENV_DISPLAY, ENV_XAUTHORITY, ENV_WAYLAND, ENV_RUNTIME,
       ENV_COUNT };
static const char *const environment_names[] = {
    "PATH", "HOME", "DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR"
};

typedef struct {
    ArgRegistryProgram programs[PROGRAM_COUNT];
    ArgRegistryDependency dependencies[PROGRAM_COUNT][MAX_DEPS];
    char details[PROGRAM_COUNT][PATH_MAX + 1024];
} RegistryData;

struct ArgRegistry {
    RegistryData initial;
    RegistryData *data;
    ArgRegistryStatus status;
};

struct ArgRegistryScan {
    const ArgRegistry *owner;
    uint64_t attempt;
    char *environment[ENV_COUNT];
    int cwd_fd;
    bool chrome_shell_override;
    RegistryData *data;
    ArgRegistryReason failure;
    bool collected;
};

typedef struct {
    ArgRegistryScan *scan;
    int root_fd;
    char *root_path;
    struct stat root_stat;
    bool external_desktop;
} Discovery;

typedef struct {
    int fd;
    char *path;
    char *name;
    struct stat stat;
} File;

typedef struct {
    char interpreter[PATH_MAX];
} ElfInfo;

typedef struct {
    char *name;
    struct stat stat;
} FileStamp;

typedef struct {
    char *path;
    char *target;
    char *version;
    char *payload_name;
    char *relative_name;
    struct stat entry_stat;
    struct stat target_stat;
    FileStamp vscode_product;
    FileStamp vscode_cli;
    bool chrome_wrapper;
    bool node;
    ArgCheckState interpreter;
} Selection;

const char *arg_registry_reason_text(ArgRegistryReason reason)
{
    static const char *const text[] = {
        [ARG_REGISTRY_REASON_NONE] = "",
        [ARG_REGISTRY_NOT_FOUND] = "No Linux installation found",
        [ARG_REGISTRY_PERMISSION] = "Candidate cannot be executed or accessed",
        [ARG_REGISTRY_FILE_TYPE] = "Candidate is not a regular file or expected directory",
        [ARG_REGISTRY_FORMAT] = "Invalid Linux executable format",
        [ARG_REGISTRY_ARCHITECTURE] = "Unsupported Linux executable architecture",
        [ARG_REGISTRY_WINDOWS_EXE] = "Windows executable",
        [ARG_REGISTRY_WINDOWS_NPM] = "Windows npm launcher",
        [ARG_REGISTRY_VSCODE_WSL] = "VS Code launcher delegates to Windows/WSL",
        [ARG_REGISTRY_VSCODE_REMOTE] = "VS Code Server Remote CLI",
        [ARG_REGISTRY_OUTSIDE_ROOT] = "Managed path leaves the installation root",
        [ARG_REGISTRY_LINK_LOOP] = "Symbolic link loop",
        [ARG_REGISTRY_BROKEN_LINK] = "Broken symbolic link",
        [ARG_REGISTRY_REPLACED] = "Candidate changed during verification",
        [ARG_REGISTRY_UNVERIFIED_PRODUCT] = "Product identity could not be verified",
        [ARG_REGISTRY_INSPECTION_FAILED] = "Candidate could not be fully inspected",
        [ARG_REGISTRY_DEPENDENCY_MISSING] = "Required runtime dependency unavailable",
        [ARG_REGISTRY_GUI_UNAVAILABLE] = "No usable GUI backend for this program",
        [ARG_REGISTRY_UNCONFIRMED] = "Runtime or discovery could not be confirmed",
        [ARG_REGISTRY_ROOT_FAILED] = "Managed installation root could not be verified",
        [ARG_REGISTRY_RESOURCES] = "Registry could not acquire required resources",
        [ARG_REGISTRY_CANCELLED] = "Registry scan was cancelled or not dispatched",
        [ARG_REGISTRY_MANAGED_ALIAS] = "External candidate reaches the managed installation tree",
    };
    return (unsigned)reason < sizeof(text) / sizeof(*text) ? text[reason] : "";
}

static bool resource_error(int error)
{
    return error == ENOMEM || error == EMFILE || error == ENFILE ||
           error == ENOBUFS;
}

static void note_resource(Discovery *discovery, int error)
{
    if (resource_error(error))
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
}

static ArgRegistryReason inspection_error(Discovery *discovery, int error)
{
    note_resource(discovery, error);
    return ARG_REGISTRY_INSPECTION_FAILED;
}

static bool inspection_incomplete(ArgRegistryReason reason)
{
    return reason == ARG_REGISTRY_INSPECTION_FAILED || reason == ARG_REGISTRY_REPLACED;
}

static char *copy_string(Discovery *discovery, const char *value)
{
    char *copy = strdup(value);
    if (!copy)
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
    return copy;
}

static char *join_path(Discovery *discovery, const char *directory, const char *name)
{
    char *path = NULL;
    const char *separator = directory[0] && directory[strlen(directory) - 1] == '/' ?
                            "" : "/";
    if (asprintf(&path, "%s%s%s", directory, separator, name) < 0) {
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        return NULL;
    }
    return path;
}

static char *parent_path(Discovery *discovery, const char *path)
{
    char *parent = copy_string(discovery, path);
    if (parent) {
        char *slash = strrchr(parent, '/');
        slash[slash == parent ? 1 : 0] = '\0';
    }
    return parent;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool ends_with(const char *str, const char *suffix)
{
    size_t length = strlen(str), suffix_length = strlen(suffix);
    return length >= suffix_length &&
           strcmp(str + length - suffix_length, suffix) == 0;
}

static bool same_file(const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino &&
           first->st_mode == second->st_mode && first->st_size == second->st_size &&
           first->st_ctim.tv_sec == second->st_ctim.tv_sec &&
           first->st_ctim.tv_nsec == second->st_ctim.tv_nsec;
}

static bool same_directory(const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino;
}

static ArgRegistryReason path_error(Discovery *discovery, int error)
{
    note_resource(discovery, error);
    switch (error) {
    case ENOENT: return ARG_REGISTRY_NOT_FOUND;
    case EACCES:
    case EPERM: return ARG_REGISTRY_PERMISSION;
    case EXDEV: return ARG_REGISTRY_OUTSIDE_ROOT;
    case ELOOP: return ARG_REGISTRY_LINK_LOOP;
    case ENOTDIR: return ARG_REGISTRY_FILE_TYPE;
    default: return ARG_REGISTRY_INSPECTION_FAILED;
    }
}

static int open_retry(const char *name, int flags)
{
    int fd;
    do {
        fd = open(name, flags);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static int openat_retry(int directory, const char *name, int flags)
{
    int fd;
    do {
        fd = openat(directory, name, flags);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static int fstat_retry(int fd, struct stat *info)
{
    int result;
    do {
        result = fstat(fd, info);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int fstatat_retry(int directory, const char *name, struct stat *info, int flags)
{
    int result;
    do {
        result = fstatat(directory, name, info, flags);
    } while (result < 0 && errno == EINTR);
    return result;
}

static ssize_t readlinkat_retry(int directory, const char *name, char *buf, size_t size)
{
    ssize_t length;
    do {
        length = readlinkat(directory, name, buf, size);
    } while (length < 0 && errno == EINTR);
    return length;
}

static int access_at(int directory, const char *name)
{
    int result;
    do {
        result = faccessat(directory, name, X_OK, AT_EACCESS);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int access_fd(int fd)
{
    int result;
    do {
        result = (int)syscall(SYS_faccessat2, fd, "", X_OK, AT_EACCESS | AT_EMPTY_PATH);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int open_beneath(int directory, const char *path, unsigned flags)
{
    const struct open_how how = {
        .flags = flags | O_CLOEXEC,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS
    };
    int fd;
    do {
        fd = (int)syscall(SYS_openat2, directory, path, &how, sizeof(how));
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static void close_file(File *file)
{
    if (file->fd >= 0)
        close(file->fd);
    free(file->path);
    free(file->name);
    *file = (File){.fd = -1};
}

static void fd_path(int fd, char name[32])
{
    snprintf(name, 32, "/proc/self/fd/%d", fd);
}

static ArgRegistryReason fd_compare(Discovery *discovery, int fd, const struct stat *expected)
{
    struct stat current;
    if (fstat_retry(fd, &current) < 0)
        return inspection_error(discovery, errno);
    return same_file(expected, &current) ? ARG_REGISTRY_REASON_NONE : ARG_REGISTRY_REPLACED;
}

/* Pin each component, including each symlink before reading it. A PATH alias
 * must not enter the managed tree and then follow an invalid link out of it.
 */
static int open_external_desktop(Discovery *discovery, const char *name, ArgRegistryReason *out)
{
    char pending[PATH_MAX];
    if (strlen(name) >= sizeof(pending)) {
        *out = ARG_REGISTRY_INSPECTION_FAILED;
        return -1;
    }
    strcpy(pending, name);
    int directory = open_retry("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        *out = inspection_error(discovery, errno);
        return -1;
    }

    unsigned links = 0;
    ArgRegistryReason failure = ARG_REGISTRY_NOT_FOUND;
    char *tail = pending;
    for (char *part; (part = strsep(&tail, "/")) != NULL;) {
        if (!*part)
            continue;
        int fd = openat_retry(directory, part, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            failure = path_error(discovery, errno);
            break;
        }
        struct stat info;
        ArgRegistryReason reason = ARG_REGISTRY_REASON_NONE;
        if (fstat_retry(fd, &info) < 0) {
            reason = inspection_error(discovery, errno);
        } else if (same_directory(&info, &discovery->root_stat)) {
            reason = ARG_REGISTRY_MANAGED_ALIAS;
        } else if (S_ISLNK(info.st_mode)) {
            char link[PATH_MAX];
            ssize_t length = ++links <= 40 ? readlinkat_retry(fd, "", link, sizeof(link)) : -1;
            if (links > 40) {
                reason = ARG_REGISTRY_LINK_LOOP;
            } else if (length < 0) {
                reason = inspection_error(discovery, errno);
            } else if (length == 0 || length == (ssize_t)sizeof(link) ||
                       (tail && (size_t)length + 1 + strlen(tail) >= sizeof(pending))) {
                reason = ARG_REGISTRY_INSPECTION_FAILED;
            } else {
                if (tail)
                    memmove(pending + length + 1, tail, strlen(tail) + 1);
                memcpy(pending, link, (size_t)length);
                pending[length] = tail ? '/' : '\0';
                tail = pending;
                if (*pending == '/') {
                    int top = open_retry("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
                    if (top < 0) {
                        reason = inspection_error(discovery, errno);
                    } else {
                        close(directory);
                        directory = top;
                    }
                }
            }
        } else if (!tail) {
            close(directory);
            *out = ARG_REGISTRY_REASON_NONE;
            return fd;
        } else if (!S_ISDIR(info.st_mode)) {
            reason = ARG_REGISTRY_FILE_TYPE;
        } else {
            close(directory);
            directory = fd;
            continue;
        }
        close(fd);
        if (reason) {
            failure = reason;
            break;
        }
    }
    close(directory);
    *out = failure;
    return -1;
}

static int open_location(Discovery *discovery, const char *name, bool managed,
                          ArgRegistryReason *reason)
{
    int fd;
    if (!managed) {
        if (discovery->external_desktop)
            return open_external_desktop(discovery, name, reason);
        fd = open_retry(name, O_PATH | O_CLOEXEC);
    } else {
        size_t length = strlen(discovery->root_path);
        if (strncmp(name, discovery->root_path, length) || name[length] != '/') {
            *reason = ARG_REGISTRY_OUTSIDE_ROOT;
            return -1;
        }
        fd = open_beneath(discovery->root_fd, name + length + 1, O_PATH);
    }

    *reason = fd < 0 ? path_error(discovery, errno) : ARG_REGISTRY_REASON_NONE;
    return fd;
}

static ArgRegistryReason recheck_failure(ArgRegistryReason reason)
{
    switch (reason) {
    case ARG_REGISTRY_REASON_NONE:
    case ARG_REGISTRY_INSPECTION_FAILED:
        return reason;
    case ARG_REGISTRY_NOT_FOUND:
    case ARG_REGISTRY_FILE_TYPE:
    case ARG_REGISTRY_OUTSIDE_ROOT:
    case ARG_REGISTRY_LINK_LOOP:
    case ARG_REGISTRY_BROKEN_LINK:
    case ARG_REGISTRY_MANAGED_ALIAS:
        /* The old path is observed missing, invalid, or outside its boundary. */
        return ARG_REGISTRY_REPLACED;
    default:
        return ARG_REGISTRY_INSPECTION_FAILED;
    }
}

static ArgRegistryReason path_compare(Discovery *discovery, const char *name, bool managed,
                                       const struct stat *expected)
{
    ArgRegistryReason reason;
    int fd = open_location(discovery, name, managed, &reason);
    if (fd < 0)
        return recheck_failure(reason);
    reason = fd_compare(discovery, fd, expected);
    close(fd);
    return reason;
}

static ArgRegistryReason name_compare(Discovery *discovery, int directory, const char *name,
                                       int flags, const struct stat *expected)
{
    struct stat current;
    if (fstatat_retry(directory, name, &current, flags) < 0)
        return recheck_failure(path_error(discovery, errno));
    return same_file(expected, &current) ? ARG_REGISTRY_REASON_NONE : ARG_REGISTRY_REPLACED;
}

/* Resolve with O_PATH first so a special file cannot block or run a driver open
 * handler. Reopen the identified inode for reading rather than reopening its name.
 */
static ArgRegistryReason open_file(Discovery *discovery, const char *name,
                                   bool managed, File *out)
{
    ArgRegistryReason reason;
    int fd = open_location(discovery, name, managed, &reason);
    if (fd < 0) {
        if (reason != ARG_REGISTRY_NOT_FOUND || managed)
            return reason;
        int link_fd = open_retry(name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (link_fd < 0) {
            int error = errno;
            return error == ENOENT ? ARG_REGISTRY_NOT_FOUND : inspection_error(discovery, error);
        }
        struct stat link;
        if (fstat_retry(link_fd, &link) < 0)
            reason = inspection_error(discovery, errno);
        else
            reason = S_ISLNK(link.st_mode) ? ARG_REGISTRY_BROKEN_LINK : ARG_REGISTRY_REPLACED;
        close(link_fd);
        return reason;
    }

    struct stat info;
    char pinned[32], resolved[PATH_MAX];
    fd_path(fd, pinned);
    if (fstat_retry(fd, &info) < 0) {
        reason = inspection_error(discovery, errno);
        goto done;
    }
    if (!S_ISREG(info.st_mode)) {
        reason = ARG_REGISTRY_FILE_TYPE;
        goto done;
    }

    ssize_t length = readlinkat_retry(AT_FDCWD, pinned, resolved, sizeof(resolved) - 1);
    if (length < 0) {
        reason = inspection_error(discovery, errno);
        goto done;
    }
    if (length == 0 || length >= (ssize_t)sizeof(resolved) - 1 || resolved[0] != '/') {
        reason = ARG_REGISTRY_INSPECTION_FAILED;
        goto done;
    }
    resolved[length] = '\0';
    reason = path_compare(discovery, name, managed, &info);
    if (!reason)
        reason = path_compare(discovery, resolved, managed, &info);
    if (reason)
        goto done;

    int read_fd = open_retry(pinned, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (read_fd < 0) {
        int error = errno;
        reason = inspection_error(discovery, error);
        if ((error == EACCES || error == EPERM) && access_fd(fd) < 0) {
            int access_error = errno;
            if (access_error == EACCES || access_error == EPERM)
                reason = ARG_REGISTRY_PERMISSION;
            else
                note_resource(discovery, access_error);
        }
        goto done;
    }

    reason = fd_compare(discovery, read_fd, &info);
    if (!reason) {
        char *path = copy_string(discovery, resolved);
        char *entry = path ? copy_string(discovery, name) : NULL;
        if (entry) {
            *out = (File){.fd = read_fd, .path = path, .name = entry, .stat = info};
        } else {
            free(path);
            reason = ARG_REGISTRY_INSPECTION_FAILED;
        }
    }
    if (reason)
        close(read_fd);
done:
    close(fd);
    return reason;
}

static ArgRegistryReason file_unchanged(Discovery *discovery, const File *file)
{
    ArgRegistryReason reason = fd_compare(discovery, file->fd, &file->stat);
    /* We still hold the same inode, but its contents may have changed while
     * reading. Path replacement elsewhere keeps its existing fallback. */
    return reason == ARG_REGISTRY_REPLACED ? ARG_REGISTRY_INSPECTION_FAILED : reason;
}

/* Read the recorded extent. A field outside a stable file is truncated.
 * EOF inside that extent is inconclusive even when stat still agrees. */
static ArgRegistryReason file_read(Discovery *discovery, const File *file, void *buffer,
                                    size_t length, uint64_t offset)
{
    unsigned char *bytes = buffer;
    uint64_t size = file->stat.st_size;
    if (offset > size || length > size - offset) {
        ArgRegistryReason reason = file_unchanged(discovery, file);
        return reason ? reason : ARG_REGISTRY_FORMAT;
    }
    for (size_t done = 0; done < length;) {
        ssize_t n = pread(file->fd, bytes + done, length - done, (off_t)(offset + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return inspection_error(discovery, errno);
        if (n == 0) {
            ArgRegistryReason reason = file_unchanged(discovery, file);
            return reason ? reason : ARG_REGISTRY_INSPECTION_FAILED;
        }
        done += (size_t)n;
    }
    return ARG_REGISTRY_REASON_NONE;
}

static ArgRegistryReason file_class(Discovery *discovery, const File *file,
                                    unsigned char ident[EI_NIDENT])
{
    size_t n = file->stat.st_size < EI_NIDENT ? (size_t)file->stat.st_size : EI_NIDENT;
    ArgRegistryReason reason = file_read(discovery, file, ident, n, 0);
    if (reason)
        return reason;
    if (n >= 2 && ident[0] == 'M' && ident[1] == 'Z') {
        unsigned char offset[4], signature[4];
        reason = file_read(discovery, file, offset, sizeof(offset), 0x3c);
        if (reason)
            return reason;
        uint32_t pe = (uint32_t)offset[0] | ((uint32_t)offset[1] << 8) |
                      ((uint32_t)offset[2] << 16) | ((uint32_t)offset[3] << 24);
        if (pe < 64)
            return ARG_REGISTRY_FORMAT;
        reason = file_read(discovery, file, signature, sizeof(signature), pe);
        if (reason)
            return reason;
        return !memcmp(signature, "PE\0\0", 4) ? ARG_REGISTRY_WINDOWS_EXE : ARG_REGISTRY_FORMAT;
    }
    if (n >= SELFMAG && memcmp(ident, ELFMAG, SELFMAG) == 0)
        return ARG_REGISTRY_REASON_NONE;
    return ARG_REGISTRY_FORMAT;
}

static ArgRegistryReason read_elf(Discovery *discovery, const File *file, ElfInfo *elf)
{
    unsigned char ident[EI_NIDENT] = {0};
    ArgRegistryReason reason = file_class(discovery, file, ident);
    if (reason != ARG_REGISTRY_REASON_NONE)
        return reason;
    if (ident[EI_CLASS] == ELFCLASS32)
        return ARG_REGISTRY_ARCHITECTURE;
    if (ident[EI_CLASS] != ELFCLASS64 || ident[EI_DATA] != ELFDATA2LSB ||
        ident[EI_VERSION] != EV_CURRENT ||
        (ident[EI_OSABI] != ELFOSABI_SYSV && ident[EI_OSABI] != ELFOSABI_LINUX))
        return ARG_REGISTRY_FORMAT;

    Elf64_Ehdr header;
    reason = file_read(discovery, file, &header, sizeof(header), 0);
    if (reason)
        return reason;
    if (header.e_ehsize != sizeof(header) || header.e_version != EV_CURRENT)
        return ARG_REGISTRY_FORMAT;
    if (HOST_MACHINE == EM_NONE || header.e_machine != HOST_MACHINE)
        return ARG_REGISTRY_ARCHITECTURE;
    uint64_t size = file->stat.st_size;
    if ((header.e_type != ET_EXEC && header.e_type != ET_DYN) ||
        header.e_entry == 0 || header.e_phentsize != sizeof(Elf64_Phdr) ||
        header.e_phnum == 0 || header.e_phnum > 128 ||
        header.e_phoff < sizeof(header) || header.e_phoff > size ||
        (uint64_t)header.e_phnum * sizeof(Elf64_Phdr) > size - header.e_phoff)
        return ARG_REGISTRY_FORMAT;

    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr segment;
        uint64_t offset = header.e_phoff + i * sizeof(segment);
        reason = file_read(discovery, file, &segment, sizeof(segment), offset);
        if (reason)
            return reason;
        if (segment.p_type != PT_INTERP)
            continue;
        /* Read only the loader name needed for the runtime check. */
        if (segment.p_filesz < 2 || segment.p_filesz > sizeof(elf->interpreter))
            return ARG_REGISTRY_FORMAT;
        reason = file_read(discovery, file, elf->interpreter, segment.p_filesz,
                           segment.p_offset);
        if (reason)
            return reason;
        return elf->interpreter[0] == '/' &&
               memchr(elf->interpreter, '\0', segment.p_filesz) ==
                   elf->interpreter + segment.p_filesz - 1 ?
               ARG_REGISTRY_REASON_NONE : ARG_REGISTRY_FORMAT;
    }
    return ARG_REGISTRY_REASON_NONE;
}

static ArgRegistryReason inspect_elf(Discovery *discovery, const File *file, ElfInfo *elf)
{
    ArgRegistryReason reason = read_elf(discovery, file, elf);
    if (reason == ARG_REGISTRY_INSPECTION_FAILED)
        return reason;
    ArgRegistryReason current = file_unchanged(discovery, file);
    return current ? current : reason;
}

static ArgRegistryReason executable_access(Discovery *discovery, const File *file)
{
    if (access_fd(file->fd) < 0) {
        int error = errno;
        return error == EACCES || error == EPERM ? ARG_REGISTRY_PERMISSION :
                                                  inspection_error(discovery, error);
    }
    return ARG_REGISTRY_REASON_NONE;
}

static char *read_bounded(Discovery *discovery, const File *file, off_t limit,
                           ArgRegistryReason *result)
{
    ArgRegistryReason reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
    char *text = NULL;
    if (file->stat.st_size < 0 || file->stat.st_size > limit)
        goto done;
    size_t size = (size_t)file->stat.st_size;
    text = malloc(size + 1);
    if (!text) {
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        reason = ARG_REGISTRY_INSPECTION_FAILED;
        goto done;
    }
    reason = file_read(discovery, file, text, size, 0);
    if (!reason)
        reason = file_unchanged(discovery, file);
    if (!reason && memchr(text, '\0', size))
        reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
    text[size] = '\0';
done:
    if (result)
        *result = reason;
    if (reason) {
        free(text);
        return NULL;
    }
    return text;
}

static char *read_text(Discovery *discovery, const File *file, ArgRegistryReason *result)
{
    return read_bounded(discovery, file, TEXT_LIMIT, result);
}

static struct json_object *read_json_file(Discovery *discovery, const File *file,
                                          ArgRegistryReason *result)
{
    ArgRegistryReason reason;
    char *text = read_text(discovery, file, &reason);
    struct json_object *object = NULL;
    if (text) {
        struct json_tokener *tokener = json_tokener_new();
        if (!tokener) {
            discovery->scan->failure = ARG_REGISTRY_RESOURCES;
            reason = ARG_REGISTRY_INSPECTION_FAILED;
        } else {
            json_tokener_set_flags(tokener, JSON_TOKENER_STRICT);
            object = json_tokener_parse_ex(tokener, text, strlen(text) + 1);
            if (json_tokener_get_error(tokener) != json_tokener_success) {
                json_object_put(object);
                object = NULL;
            }
            if (!object)
                reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
            json_tokener_free(tokener);
        }
    }
    free(text);
    if (result)
        *result = reason;
    return object;
}

static struct json_object *read_json(Discovery *discovery, const char *directory,
                                    const char *name, bool managed, ArgRegistryReason *result)
{
    char *path = join_path(discovery, directory, name);
    File file = {.fd = -1};
    ArgRegistryReason reason = path ? open_file(discovery, path, managed, &file) :
                                     ARG_REGISTRY_INSPECTION_FAILED;
    struct json_object *object = !reason ? read_json_file(discovery, &file, &reason) : NULL;
    close_file(&file);
    free(path);
    if (result)
        *result = reason;
    return object;
}

static const char *json_string(const struct json_object *object, const char *key)
{
    struct json_object *value;
    if (object && json_object_object_get_ex(object, key, &value) &&
        json_object_is_type(value, json_type_string) &&
        (size_t)json_object_get_string_len(value) == strlen(json_object_get_string(value)))
        return json_object_get_string(value);
    return NULL;
}

static bool json_equals(const struct json_object *object, const char *key,
                        const char *expected)
{
    const char *value = json_string(object, key);
    return value && strcmp(value, expected) == 0;
}

static char *version_prefix(Discovery *discovery, const char *version, char terminator)
{
    if (!version || *version < '0' || *version > '9')
        return NULL;
    size_t length = strspn(version, "0123456789abcdefghijklmnopqrstuvwxyz"
                                    "ABCDEFGHIJKLMNOPQRSTUVWXYZ.+-");
    if (terminator != '\0') {
        const char *end = strchr(version, terminator);
        if (end && (size_t)(end - version) < length)
            length = (size_t)(end - version);
    }
    if (length < 3 || length > 80 || !memchr(version, '.', length) ||
        (version[length] && version[length] != terminator))
        return NULL;
    char *copy = strndup(version, length);
    if (!copy)
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
    return copy;
}

static ArgRegistryReason evidence_failure(ArgRegistryReason reason)
{
    if (reason == ARG_REGISTRY_PERMISSION || reason == ARG_REGISTRY_INSPECTION_FAILED)
        return ARG_REGISTRY_INSPECTION_FAILED;
    return reason == ARG_REGISTRY_REPLACED ? reason : ARG_REGISTRY_UNVERIFIED_PRODUCT;
}

static ArgRegistryReason require_file(Discovery *discovery, const char *directory,
                                       const char *name)
{
    char *path = join_path(discovery, directory, name);
    File file = {.fd = -1};
    ArgRegistryReason reason = path ? open_file(discovery, path, false, &file) :
                                     ARG_REGISTRY_INSPECTION_FAILED;
    if (reason || file.stat.st_size <= 0)
        reason = evidence_failure(reason);
    close_file(&file);
    free(path);
    return reason;
}

static ArgCheckState interpreter_state(Discovery *discovery, const ElfInfo *elf)
{
    if (!elf->interpreter[0])
        return ARG_CHECK_PASSED;
    File loader = {.fd = -1};
    ArgRegistryReason reason = open_file(discovery, elf->interpreter, false, &loader);
    if (!reason) {
        ElfInfo loader_info = {0};
        reason = inspect_elf(discovery, &loader, &loader_info);
        if (!reason)
            reason = executable_access(discovery, &loader);
    }
    close_file(&loader);
    return inspection_incomplete(reason) ? ARG_CHECK_UNKNOWN :
           reason ? ARG_CHECK_FAILED : ARG_CHECK_PASSED;
}

static ArgCheckState fixed_shell(Discovery *discovery, const char *path)
{
    ElfInfo elf = {0};
    File shell = {.fd = -1};
    ArgRegistryReason reason = open_file(discovery, path, false, &shell);
    if (!reason)
        reason = inspect_elf(discovery, &shell, &elf);
    if (!reason)
        reason = executable_access(discovery, &shell);
    ArgCheckState state = !reason ? interpreter_state(discovery, &elf) :
                          inspection_incomplete(reason) ? ARG_CHECK_UNKNOWN :
                                                           ARG_CHECK_FAILED;
    close_file(&shell);
    return state;
}

static ArgCheckState require_both(ArgCheckState first, ArgCheckState second)
{
    if (first == ARG_CHECK_FAILED || second == ARG_CHECK_FAILED)
        return ARG_CHECK_FAILED;
    return first == ARG_CHECK_PASSED && second == ARG_CHECK_PASSED ?
           ARG_CHECK_PASSED : ARG_CHECK_UNKNOWN;
}

static bool text_contains(const char *text, const char *first, const char *second)
{
    return text && strstr(text, first) && strstr(text, second);
}

static bool node_shebang(const char *text)
{
    static const char shebang[] = "#!/usr/bin/env node\n";
    return text && strncmp(text, shebang, sizeof(shebang) - 1) == 0;
}

static char *chrome_version(Discovery *discovery, const char *target)
{
    File file = {.fd = -1};
    if (open_file(discovery, "/var/lib/dpkg/info/google-chrome-stable.list", false, &file))
        return NULL;
    char *entries = read_text(discovery, &file, NULL);
    close_file(&file);
    bool listed = false;
    if (entries) {
        for (char *cursor = entries, *line; (line = strsep(&cursor, "\n")) != NULL;) {
            if (!strcmp(line, target)) {
                listed = true;
                break;
            }
        }
    }
    free(entries);
    if (!listed || open_file(discovery, "/var/lib/dpkg/status", false, &file))
        return NULL;
    char *status = read_bounded(discovery, &file, 16 * 1024 * 1024, NULL);
    close_file(&file);
    char *version = NULL;
    for (char *cursor = status, *line; (line = strsep(&cursor, "\n")) != NULL;) {
        if (strcmp(line, "Package: google-chrome-stable") != 0)
            continue;
        bool installed = false;
        const char *value = NULL;
        while ((line = strsep(&cursor, "\n")) != NULL && *line) {
            if (!strcmp(line, "Status: install ok installed"))
                installed = true;
            if (strncmp(line, "Version: ", sizeof("Version: ") - 1) == 0)
                value = line + sizeof("Version: ") - 1;
        }
        if (installed)
            version = version_prefix(discovery, value, '\0');
        break;
    }
    free(status);
    return version;
}

static ArgRegistryReason native_agent(Discovery *discovery, int index, const File *file,
                                      char **version)
{
    const char *home = discovery->scan->environment[ENV_HOME];
    if (index == CLAUDE && home && *home == '/') {
        char *versions = join_path(discovery, home, ".local/share/claude/versions/");
        if (!versions)
            return ARG_REGISTRY_INSPECTION_FAILED;
        bool in_versions = strstr(file->path, versions) == file->path &&
                           !strchr(file->path + strlen(versions), '/');
        free(versions);
        if (in_versions && (*version = version_prefix(discovery, base_name(file->path), '\0')))
            return ARG_REGISTRY_REASON_NONE;
    }
    if (strcmp(base_name(file->path), catalog[index].id))
        return ARG_REGISTRY_UNVERIFIED_PRODUCT;

    char *directory = parent_path(discovery, file->path);
    if (!directory)
        return ARG_REGISTRY_INSPECTION_FAILED;
    bool in_bin = !strcmp(base_name(directory), "bin");
    char *package = in_bin ? parent_path(discovery, directory) : directory;
    ArgRegistryReason reason = ARG_REGISTRY_INSPECTION_FAILED;
    struct json_object *metadata = package ?
        read_json(discovery, package, index == CODEX ? "codex-package.json" : "package.json",
                  false, &reason) : NULL;
    bool identified = false;
    if (index == CODEX) {
        identified = json_equals(metadata, "target", CODEX_TRIPLE) &&
                     json_equals(metadata, "entrypoint", in_bin ? "bin/codex" : "codex");
    } else {
        struct json_object *bin = NULL;
        bool npm_layout = package && in_bin &&
                          ends_with(package, "/node_modules/@anthropic-ai/claude-code");
        bool native_package = package && in_bin &&
            ends_with(package, "/node_modules/@anthropic-ai/claude-code-linux-" NPM_ARCH) &&
            json_equals(metadata, "name", "@anthropic-ai/claude-code-linux-" NPM_ARCH);
        identified = native_package ||
            (json_equals(metadata, "name", "@anthropic-ai/claude-code") &&
             (npm_layout || (json_object_object_get_ex(metadata, "bin", &bin) &&
              json_equals(bin, "claude", in_bin ? "bin/claude" : "claude"))));
    }
    if (identified)
        *version = version_prefix(discovery, json_string(metadata, "version"), '\0');
    json_object_put(metadata);
    if (package != directory)
        free(package);
    free(directory);
    return identified ? ARG_REGISTRY_REASON_NONE : evidence_failure(reason);
}

static ArgRegistryReason open_relative(Discovery *discovery, const char *dir,
                                       const char *name, bool managed, File *file)
{
    char *path = join_path(discovery, dir, name);
    if (!path)
        return ARG_REGISTRY_INSPECTION_FAILED;
    ArgRegistryReason reason = open_file(discovery, path, managed, file);
    free(path);
    return reason;
}

static ArgRegistryReason open_codex_payload(Discovery *discovery, const char *package,
                                           File *payload)
{
    ArgRegistryReason reason = open_relative(discovery, package,
                                            "vendor/" CODEX_TRIPLE "/bin/codex", false, payload);
    if (reason == ARG_REGISTRY_NOT_FOUND)
        reason = open_relative(discovery, package,
                               "vendor/" CODEX_TRIPLE "/codex/codex", false, payload);
    return reason;
}

static ArgRegistryReason npm_codex_target(Discovery *discovery, const char *package,
                                           File *payload)
{
    static const char platform_package[] = "@openai/codex-linux-" NPM_ARCH;
    char *directory = copy_string(discovery, package);
    ArgRegistryReason reason = ARG_REGISTRY_NOT_FOUND;
    bool platform_found = false;
    while (directory && strcmp(directory, "/") != 0) {
        if (strcmp(base_name(directory), "node_modules") != 0) {
            char *platform = join_path(discovery, directory,
                "node_modules/@openai/codex-linux-" NPM_ARCH);
            if (!platform)
                break;
            ArgRegistryReason metadata_reason;
            struct json_object *metadata =
                read_json(discovery, platform, "package.json", false, &metadata_reason);
            ArgRegistryReason evidence = evidence_failure(metadata_reason);
            platform_found = metadata != NULL;
            if (platform_found) {
                if (!json_equals(metadata, "name", platform_package) &&
                    !json_equals(metadata, "name", "@openai/codex")) {
                    reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
                } else {
                    reason = open_codex_payload(discovery, platform, payload);
                }
            }
            json_object_put(metadata);
            free(platform);
            if (platform_found)
                break;
            if (evidence != ARG_REGISTRY_UNVERIFIED_PRODUCT) {
                reason = evidence;
                break;
            }
        }
        char *slash = strrchr(directory, '/');
        slash[slash == directory ? 1 : 0] = '\0';
    }
    free(directory);
    if (!platform_found && reason == ARG_REGISTRY_NOT_FOUND && !discovery->scan->failure) {
        reason = open_codex_payload(discovery, package, payload);
    }
    return reason == ARG_REGISTRY_NOT_FOUND ? ARG_REGISTRY_UNVERIFIED_PRODUCT : reason;
}

static bool windows_payload(Discovery *discovery, const char *directory,
                             const char *relative)
{
    File payload = {.fd = -1};
    unsigned char ident[EI_NIDENT] = {0};
    bool verified = !open_relative(discovery, directory, relative, false, &payload) &&
                    file_class(discovery, &payload, ident) == ARG_REGISTRY_WINDOWS_EXE;
    close_file(&payload);
    return verified;
}

static bool npm_windows_platform(Discovery *discovery, const char *package)
{
    char *directory = copy_string(discovery, package);
    bool found = directory &&
        (windows_payload(discovery, directory,
                         "vendor/x86_64-pc-windows-msvc/bin/codex.exe") ||
         windows_payload(discovery, directory,
                         "vendor/x86_64-pc-windows-msvc/codex/codex.exe"));
    while (!found && directory && strcmp(directory, "/") != 0 && !discovery->scan->failure) {
        if (strcmp(base_name(directory), "node_modules") != 0) {
            found = windows_payload(discovery, directory,
                "node_modules/@openai/codex-win32-x64/vendor/x86_64-pc-windows-msvc/bin/codex.exe") ||
                    windows_payload(discovery, directory,
                "node_modules/@openai/codex-win32-arm64/vendor/aarch64-pc-windows-msvc/bin/codex.exe");
        }
        char *slash = strrchr(directory, '/');
        slash[slash == directory ? 1 : 0] = '\0';
    }
    free(directory);
    return found;
}

static ArgRegistryReason npm_codex(Discovery *discovery, const File *entry,
                                    const char *script, File *payload,
                                    Selection *selection, bool *identified)
{
    if (!ends_with(entry->path, "/@openai/codex/bin/codex.js") ||
        !node_shebang(script))
        return ARG_REGISTRY_UNVERIFIED_PRODUCT;

    char *bin = parent_path(discovery, entry->path);
    char *package = bin ? parent_path(discovery, bin) : NULL;
    ArgRegistryReason metadata_reason = ARG_REGISTRY_INSPECTION_FAILED;
    struct json_object *metadata = package ?
        read_json(discovery, package, "package.json", false, &metadata_reason) : NULL;
    struct json_object *bin_map = NULL;
    bool has_bin = metadata && json_object_object_get_ex(metadata, "bin", &bin_map) &&
                   (json_equals(bin_map, "codex", "bin/codex.js") ||
                    json_equals(bin_map, "codex", "./bin/codex.js"));
    ArgRegistryReason reason = evidence_failure(metadata_reason);
    if (has_bin && json_equals(metadata, "name", "@openai/codex")) {
        *identified = true;
        reason = npm_codex_target(discovery, package, payload);
        if (reason == ARG_REGISTRY_UNVERIFIED_PRODUCT && npm_windows_platform(discovery, package))
            reason = ARG_REGISTRY_WINDOWS_NPM;
        if (!reason) {
            selection->node = true;
            selection->version = version_prefix(discovery,
                                 json_string(metadata, "version"), '\0');
        }
    }
    json_object_put(metadata);
    free(package);
    free(bin);
    return reason;
}

static ArgRegistryReason inspect_vscode(Discovery *discovery, const File *entry,
                                        const char *script, bool managed,
                                        File *payload, Selection *selection,
                                        bool *identified)
{
    if (strstr(entry->path, "/remote-cli/") ||
        ends_with(entry->path, "/remote-cli") ||
        (script && text_contains(script, "VSCODE_IPC_HOOK_CLI", "out/server-cli.js")))
        return ARG_REGISTRY_VSCODE_REMOTE;
    if (script && (strstr(script, "wslCode.sh") ||
                   (strstr(script, ".exe") &&
                    (strstr(script, "VSCODE_PATH") || strstr(script, "wslpath")))))
        return ARG_REGISTRY_VSCODE_WSL;

    char *directory = parent_path(discovery, entry->path);
    if (directory && script) {
        if (managed || !ends_with(entry->path, "/bin/code")) {
            free(directory);
            return ARG_REGISTRY_UNVERIFIED_PRODUCT;
        }
        char *root = parent_path(discovery, directory);
        free(directory);
        directory = root;
    }
    File product_file = {.fd = -1}, cli_file = {.fd = -1};
    ArgRegistryReason product_reason = directory ?
        open_relative(discovery, directory, "resources/app/product.json", managed, &product_file) :
        ARG_REGISTRY_INSPECTION_FAILED;
    struct json_object *product = !product_reason ?
        read_json_file(discovery, &product_file, &product_reason) : NULL;
    static const char desktop_name[] = "Visual Studio Code";
    struct json_object *long_name;
    /* Legacy metadata used the full name in nameShort and omitted nameLong. */
    bool official = !strcmp(base_name(entry->path), "code") &&
                    json_equals(product, "applicationName", "code") &&
                    (json_equals(product, "nameLong", desktop_name) ||
                     (!json_object_object_get_ex(product, "nameLong", &long_name) &&
                      json_equals(product, "nameShort", desktop_name)));
    ArgRegistryReason reason = evidence_failure(product_reason);
    if (official) {
        *identified = true;
        ArgRegistryReason cli_reason =
            open_relative(discovery, directory, "resources/app/out/cli.js", managed, &cli_file);
        reason = evidence_failure(cli_reason);
        if (!cli_reason && cli_file.stat.st_size > 0) {
            reason = script ? open_relative(discovery, directory, "code", managed, payload) :
                              ARG_REGISTRY_REASON_NONE;
            struct json_object *package = read_json(discovery, directory,
                                                    "resources/app/package.json", managed, NULL);
            if (!reason) {
                selection->version = version_prefix(discovery,
                                      json_string(package, "version"), '\0');
                selection->vscode_product = (FileStamp){product_file.name, product_file.stat};
                selection->vscode_cli = (FileStamp){cli_file.name, cli_file.stat};
                product_file.name = NULL;
                cli_file.name = NULL;
            }
            json_object_put(package);
        }
    }
    json_object_put(product);
    close_file(&cli_file);
    close_file(&product_file);
    free(directory);
    return reason;
}

/* Compare the observed file with the Ubuntu installation entry. A PATH
 * symlink is accepted when it resolves to the same file. */
static ArgRegistryReason installed_file(Discovery *discovery, const char *name,
                                        const File *observed)
{
    if (!strcmp(name, observed->path))
        return ARG_REGISTRY_REASON_NONE;
    ArgRegistryReason reason = path_compare(discovery, name, false, &observed->stat);
    return reason == ARG_REGISTRY_REPLACED ? ARG_REGISTRY_UNVERIFIED_PRODUCT : reason;
}

static ArgRegistryReason inspect_chrome(Discovery *discovery, const File *entry,
                                        const char *script, File *payload, bool *identified)
{
    if (script && strncmp(script, "#!/bin/bash\n", sizeof("#!/bin/bash\n") - 1) &&
        strncmp(script, "#!/usr/bin/bash\n", sizeof("#!/usr/bin/bash\n") - 1))
        return ARG_REGISTRY_UNVERIFIED_PRODUCT;
    ArgRegistryReason reason = installed_file(discovery, script ? "/opt/google/chrome/google-chrome" :
                                                               "/opt/google/chrome/chrome", entry);
    if (reason)
        return reason;
    *identified = true;
    char *directory = parent_path(discovery, entry->path);
    if (!directory)
        return ARG_REGISTRY_INSPECTION_FAILED;
    reason = require_file(discovery, directory, "icudtl.dat");
    if (!reason)
        reason = require_file(discovery, directory, "resources.pak");
    if (!reason && script)
        reason = open_relative(discovery, directory, "chrome", false, payload);
    free(directory);
    return reason;
}

static ArgRegistryReason classify_script(int index, const char *name,
                                         const char *resolved, const char *text)
{
    if (index == VSCODE) {
        if (text && (strstr(text, "wslCode.sh") ||
                     (strcasestr(text, "code.exe") &&
                      (strstr(text, "VSCODE_PATH") || strstr(text, "wslpath") ||
                       ends_with(name, ".cmd")))))
            return ARG_REGISTRY_VSCODE_WSL;
        if (text_contains(text, "VSCODE_IPC_HOOK_CLI", "out/server-cli.js"))
            return ARG_REGISTRY_VSCODE_REMOTE;
    }
    bool codex_npm_js = index == CODEX && node_shebang(text) &&
                        ends_with(resolved, "/@openai/codex/bin/codex.js");
    if ((index == CODEX || index == CLAUDE) &&
        (ends_with(name, ".cmd") || ends_with(name, ".ps1") ||
         (text && (strstr(text, "node.exe") ||
                    (!codex_npm_js && strstr(text, "codex.exe")) ||
                    strstr(text, "claude.exe")))))
        return ARG_REGISTRY_WINDOWS_NPM;
    return ARG_REGISTRY_REASON_NONE;
}

static void free_selection(Selection *selection)
{
    free(selection->path);
    free(selection->target);
    free(selection->version);
    free(selection->payload_name);
    free(selection->relative_name);
    free(selection->vscode_product.name);
    free(selection->vscode_cli.name);
    *selection = (Selection){0};
}

static ArgRegistryReason launcher_prefix(Discovery *discovery, const File *file,
                                         char prefix[4097])
{
    size_t size = file->stat.st_size < 4096 ? (size_t)file->stat.st_size : 4096;
    ArgRegistryReason reason = file_read(discovery, file, prefix, size, 0);
    if (!reason)
        reason = file_unchanged(discovery, file);
    prefix[size] = '\0';
    return reason;
}

static ArgRegistryReason inspect_candidate(Discovery *discovery, int index,
                                            const char *name, bool managed,
                                            Selection *selection, bool *identified)
{
    File entry = {.fd = -1}, payload = {.fd = -1};
    char prefix[4097];
    const char *script = NULL;
    ArgRegistryReason reason = open_file(discovery, name, managed, &entry);
    if (reason)
        return reason;

    unsigned char ident[EI_NIDENT] = {0};
    reason = file_class(discovery, &entry, ident);
    bool native = reason == ARG_REGISTRY_REASON_NONE;
    if (index == VSCODE && strstr(entry.path, "/remote-cli/")) {
        reason = ARG_REGISTRY_VSCODE_REMOTE;
        goto done;
    }
    if (reason == ARG_REGISTRY_FORMAT) {
        ArgRegistryReason text_reason = launcher_prefix(discovery, &entry, prefix);
        if (text_reason) {
            reason = text_reason;
            goto done;
        }
        script = prefix;
        ArgRegistryReason special = classify_script(index, name, entry.path, script);
        if (special) {
            reason = special;
            goto done;
        }
        if (!script || strncmp(script, "#!", 2))
            goto done;
    } else if (reason) {
        goto done;
    }

    ElfInfo elf = {0};
    if (native) {
        /* Check native format before using installation metadata. */
        reason = inspect_elf(discovery, &entry, &elf);
        if (reason) {
            if (index == VSCODE && (reason == ARG_REGISTRY_FORMAT ||
                                    reason == ARG_REGISTRY_ARCHITECTURE))
                (void)inspect_vscode(discovery, &entry, NULL, managed, &payload,
                                     selection, identified);
            goto done;
        }
    }

    switch (index) {
    case VSCODE:
        reason = inspect_vscode(discovery, &entry, script, managed, &payload,
                                selection, identified);
        break;
    case CHROME:
        reason = inspect_chrome(discovery, &entry, script, &payload, identified);
        break;
    case CODEX:
        if (!native) {
            reason = npm_codex(discovery, &entry, script, &payload, selection, identified);
            break;
        }
        /* fall through */
    case CLAUDE:
        reason = native ? native_agent(discovery, index, &entry, &selection->version) :
                          ARG_REGISTRY_UNVERIFIED_PRODUCT;
        *identified = !reason;
        break;
    }
    if (reason)
        goto done;

    File *target = payload.fd >= 0 ? &payload : &entry;
    if (payload.fd >= 0) {
        reason = inspect_elf(discovery, target, &elf);
        if (reason)
            goto done;
    }
    reason = executable_access(discovery, &entry);
    if (!reason && target != &entry)
        reason = executable_access(discovery, target);
    if (reason)
        goto done;

    selection->interpreter = interpreter_state(discovery, &elf);
    if (script && index == CHROME) {
        selection->chrome_wrapper = true;
        selection->interpreter = require_both(selection->interpreter,
                                              fixed_shell(discovery, "/bin/bash"));
    }
    if (selection->node)
        selection->interpreter = require_both(selection->interpreter,
                                             fixed_shell(discovery, "/usr/bin/env"));
    reason = path_compare(discovery, name, managed, &entry.stat);
    if (!reason && strcmp(name, entry.path))
        reason = path_compare(discovery, entry.path, managed, &entry.stat);
    if (!reason && target != &entry)
        reason = path_compare(discovery, target->name, managed, &target->stat);
    if (reason)
        goto done;

    if (index == CHROME)
        selection->version = chrome_version(discovery, target->path);
    selection->path = copy_string(discovery, index == VSCODE ? target->path : entry.path);
    selection->target = copy_string(discovery, target->path);
    selection->entry_stat = entry.stat;
    selection->target_stat = target->stat;
    if (target != &entry)
        selection->payload_name = copy_string(discovery, target->name);
done:
    if (reason && !inspection_incomplete(reason)) {
        ArgRegistryReason current = file_unchanged(discovery, &entry);
        if (!current && payload.fd >= 0)
            current = file_unchanged(discovery, &payload);
        if (current)
            reason = current;
    }
    close_file(&payload);
    close_file(&entry);
    if (reason)
        free_selection(selection);
    return reason;
}

static ArgRegistryReason check_current_link(Discovery *discovery)
{
    int vscode = open_beneath(discovery->root_fd, "vscode", O_PATH | O_DIRECTORY);
    if (vscode < 0) {
        int error = errno;
        if (error != ENOENT)
            return path_error(discovery, error);
        struct stat info;
        if (fstatat_retry(discovery->root_fd, "vscode", &info, AT_SYMLINK_NOFOLLOW) == 0)
            return S_ISLNK(info.st_mode) ? ARG_REGISTRY_BROKEN_LINK : ARG_REGISTRY_REPLACED;
        error = errno;
        return error == ENOENT ? ARG_REGISTRY_NOT_FOUND : inspection_error(discovery, error);
    }

    struct stat link;
    if (fstatat_retry(vscode, "current", &link, AT_SYMLINK_NOFOLLOW) < 0) {
        int error = errno;
        close(vscode);
        return error == ENOENT ? ARG_REGISTRY_NOT_FOUND : inspection_error(discovery, error);
    }
    close(vscode);
    if (!S_ISLNK(link.st_mode))
        return ARG_REGISTRY_FILE_TYPE;

    int current = open_beneath(discovery->root_fd, "vscode/current", O_PATH | O_DIRECTORY);
    if (current < 0)
        return errno == ENOENT ? ARG_REGISTRY_BROKEN_LINK : path_error(discovery, errno);

    struct stat entry;
    int stat_result = fstatat_retry(current, "code", &entry, AT_SYMLINK_NOFOLLOW);
    int error = errno;
    close(current);
    if (stat_result < 0)
        return error == ENOENT ? ARG_REGISTRY_NOT_FOUND : inspection_error(discovery, error);
    if (S_ISLNK(entry.st_mode)) {
        int fd = open_beneath(discovery->root_fd, managed_entry, O_PATH);
        if (fd < 0)
            return errno == ENOENT ? ARG_REGISTRY_BROKEN_LINK : path_error(discovery, errno);
        close(fd);
    }
    return ARG_REGISTRY_REASON_NONE;
}

static ArgRegistryReason root_compare(Discovery *discovery, const ArgStateIo *io)
{
    char *current_path = NULL;
    int fd = -1;
    errno = 0;
    if (arg_state_apps_root(io, &current_path, &fd) != ARG_OK)
        return inspection_error(discovery, errno);
    struct stat first, second;
    ArgRegistryReason reason = ARG_REGISTRY_REASON_NONE;
    if (fstat_retry(fd, &first) < 0 || fstat_retry(discovery->root_fd, &second) < 0)
        reason = inspection_error(discovery, errno);
    else if (!same_directory(&first, &second) || !same_directory(&first, &discovery->root_stat) ||
             strcmp(current_path, discovery->root_path))
        reason = ARG_REGISTRY_REPLACED;
    close(fd);
    free(current_path);
    return reason;
}

static ArgRegistryReason cwd_name(Discovery *discovery, char name[PATH_MAX])
{
    int fd = discovery->scan->cwd_fd;
    char proc[32];
    fd_path(fd, proc);
    ssize_t length = readlinkat_retry(AT_FDCWD, proc, name, PATH_MAX);
    if (length < 0)
        return inspection_error(discovery, errno);
    if (length == 0 || length >= PATH_MAX || name[0] != '/')
        return ARG_REGISTRY_INSPECTION_FAILED;
    name[length] = '\0';
    struct stat pinned, named;
    if (fstat_retry(fd, &pinned) < 0)
        return inspection_error(discovery, errno);
    if (fstatat_retry(AT_FDCWD, name, &named, 0) < 0)
        return recheck_failure(path_error(discovery, errno));
    return same_directory(&pinned, &named) ? ARG_REGISTRY_REASON_NONE : ARG_REGISTRY_REPLACED;
}

static ArgRegistryReason relative_compare(Discovery *discovery, const char *name,
                                           const struct stat *expected)
{
    return name_compare(discovery, discovery->scan->cwd_fd, name, 0, expected);
}

static bool shell_skips(int error)
{
    return error == ENOENT || error == ENOTDIR || error == EACCES ||
           error == EPERM || error == ELOOP;
}

/* These errors from the pinned lookup make the path unusable as it stands.
 * An error resolving the separate absolute spelling does not prove this. */
static ArgRegistryReason relative_path_error(Discovery *discovery, const char *entry,
                                             int error)
{
    if (error == EACCES || error == EPERM) {
        /* A failed attribute lookup alone does not establish that lookup
         * for execution is denied. Test that through the same pinned base. */
        if (access_at(discovery->scan->cwd_fd, entry) == 0)
            return ARG_REGISTRY_INSPECTION_FAILED;
        int access_error = errno;
        note_resource(discovery, access_error);
        return access_error == EACCES || access_error == EPERM ? ARG_REGISTRY_PERMISSION :
                                                                ARG_REGISTRY_INSPECTION_FAILED;
    }
    if (shell_skips(error))
        return path_error(discovery, error);
    note_resource(discovery, error);
    return ARG_REGISTRY_INSPECTION_FAILED;
}

static ArgRegistryReason unmapped_program(Discovery *discovery, int cwd_fd,
                                          const char *entry, const struct stat *expected)
{
    /* Inspect only an already observed regular target. Reopen the pinned inode
     * for reading, so a replacement cannot turn the read into a special open. */
    File file = {.fd = openat_retry(cwd_fd, entry, O_PATH | O_CLOEXEC), .stat = *expected};
    if (file.fd < 0) {
        return inspection_error(discovery, errno);
    }
    ArgRegistryReason reason = fd_compare(discovery, file.fd, expected);
    if (!reason) {
        reason = executable_access(discovery, &file);
        if (!reason) {
            char proc[32];
            fd_path(file.fd, proc);
            int reader = open_retry(proc, O_RDONLY | O_CLOEXEC | O_NOCTTY);
            if (reader < 0)
                reason = inspection_error(discovery, errno);
            close(file.fd);
            file.fd = reader;
            if (reader >= 0 && !(reason = fd_compare(discovery, reader, expected))) {
                unsigned char ident[EI_NIDENT] = {0};
                reason = file_class(discovery, &file, ident);
                if (!reason) {
                    ElfInfo elf = {0};
                    reason = inspect_elf(discovery, &file, &elf);
                } else if (reason == ARG_REGISTRY_FORMAT && ident[0] == '#' && ident[1] == '!') {
                    /* A script may still be a supported launcher. */
                    reason = ARG_REGISTRY_INSPECTION_FAILED;
                }
            }
        }
    }
    close_file(&file);
    if ((reason == ARG_REGISTRY_PERMISSION || reason == ARG_REGISTRY_FORMAT ||
         reason == ARG_REGISTRY_ARCHITECTURE || reason == ARG_REGISTRY_WINDOWS_EXE) &&
        relative_compare(discovery, entry, expected) == ARG_REGISTRY_REASON_NONE)
        return reason;
    return ARG_REGISTRY_INSPECTION_FAILED;
}

/* Look up relative entries at the pinned directory before asking Linux for an
 * absolute spelling. Return an absolute diagnostic path for a rejected entry
 * when available. Only a potentially usable entry can block a later candidate.
 */
static ArgRegistryReason path_candidate(Discovery *discovery, const char *part,
                                       size_t length, const char *name, bool shell,
                                       char **path, char **relative)
{
    *path = NULL;
    *relative = NULL;
    char *directory = length ? strndup(part, length) : NULL;
    if (length && !directory) {
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        return ARG_REGISTRY_RESOURCES;
    }
    char *entry = directory ? join_path(discovery, directory, name) :
                              copy_string(discovery, name);
    free(directory);
    if (!entry)
        return ARG_REGISTRY_RESOURCES;
    if (entry[0] == '/') {
        *path = entry;
        return ARG_REGISTRY_REASON_NONE;
    }

    int fd = discovery->scan->cwd_fd;
    if (fd < 0) {
        free(entry);
        return ARG_REGISTRY_INSPECTION_FAILED;
    }
    if (shell && access_at(fd, entry) < 0) {
        int error = errno;
        free(entry);
        note_resource(discovery, error);
        return shell_skips(error) ? ARG_REGISTRY_NOT_FOUND : ARG_REGISTRY_INSPECTION_FAILED;
    }

    int flags = shell ? 0 : AT_SYMLINK_NOFOLLOW;
    struct stat pinned, target;
    bool observed = fstatat_retry(fd, entry, &pinned, flags) == 0;
    ArgRegistryReason reason = ARG_REGISTRY_REASON_NONE;
    if (!observed) {
        int error = errno;
        reason = relative_path_error(discovery, entry, error);
    } else if (shell && S_ISDIR(pinned.st_mode)) {
        reason = ARG_REGISTRY_NOT_FOUND;
    } else if (!shell) {
        target = pinned;
        if (S_ISLNK(pinned.st_mode) && fstatat_retry(fd, entry, &target, 0) < 0) {
            int error = errno;
            reason = error == ENOENT ? ARG_REGISTRY_BROKEN_LINK :
                                       relative_path_error(discovery, entry, error);
        } else if (!S_ISREG(target.st_mode)) {
            reason = ARG_REGISTRY_FILE_TYPE;
        }
    }
    if (shell && reason && reason != ARG_REGISTRY_INSPECTION_FAILED)
        reason = ARG_REGISTRY_NOT_FOUND;
    char base[PATH_MAX];
    if (reason != ARG_REGISTRY_NOT_FOUND && !discovery->scan->failure &&
        cwd_name(discovery, base) == ARG_REGISTRY_REASON_NONE) {
        char *absolute = join_path(discovery, base, entry);
        if (absolute) {
            if (observed &&
                name_compare(discovery, AT_FDCWD, absolute, flags, &pinned) ==
                    ARG_REGISTRY_REASON_NONE) {
                /* The normal inspector preserves product and boundary diagnostics. */
                *path = absolute;
                *relative = entry;
                return ARG_REGISTRY_REASON_NONE;
            }
            /* The spelling is unusable. A rejection still needs separate
             * evidence from the pinned entry, never just this failed check. */
            if (reason && reason != ARG_REGISTRY_INSPECTION_FAILED)
                *path = absolute;
            else
                free(absolute);
        }
    }
    if (!reason)
        reason = shell || discovery->scan->failure ? ARG_REGISTRY_INSPECTION_FAILED :
                                                   unmapped_program(discovery, fd, entry, &target);
    free(entry);
    return reason;
}

static bool record_candidate(Discovery *discovery, ArgRegistryProgram *program,
                             const char *path, ArgRegistrySource source,
                             ArgRegistryReason reason)
{
    size_t count = program->candidate_count;
    ArgRegistryCandidate *candidates = (ArgRegistryCandidate *)program->candidates;
    for (size_t i = 0; i < count; ++i) {
        if (!strcmp(candidates[i].path, path) && candidates[i].reason == reason)
            return true;
    }
    char *copy = copy_string(discovery, path);
    if (!copy)
        return false;
    if (count >= SIZE_MAX / sizeof(*candidates) - 1) {
        free(copy);
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        return false;
    }
    candidates = realloc(candidates, (count + 1) * sizeof(*candidates));
    if (!candidates) {
        free(copy);
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        return false;
    }
    candidates[count] = (ArgRegistryCandidate){copy, source, reason};
    program->candidates = candidates;
    program->candidate_count = count + 1;
    return true;
}

static bool foreign_candidate(ArgRegistryReason reason)
{
    return reason == ARG_REGISTRY_WINDOWS_EXE || reason == ARG_REGISTRY_WINDOWS_NPM ||
           reason == ARG_REGISTRY_VSCODE_WSL || reason == ARG_REGISTRY_VSCODE_REMOTE;
}

typedef struct {
    bool identified;
    bool incomplete;
    bool blocked;
    bool blocked_relative;
    Selection selection;
} Search;

static void candidate_failure(ArgRegistryProgram *program, Search *search,
                               ArgRegistryReason reason, bool identified)
{
    bool foreign = foreign_candidate(reason);
    bool product_failure = identified && !foreign;
    if (!program->reason || (product_failure && !search->identified))
        program->reason = reason;
    search->identified |= product_failure;
    search->incomplete |= !foreign && !identified;
    if (reason == ARG_REGISTRY_INSPECTION_FAILED) {
        search->blocked = true;
        if (!search->identified)
            program->reason = reason;
    }
}

static bool try_candidate(Discovery *discovery, ArgRegistryProgram *program,
                          int index, const char *path, ArgRegistrySource source,
                          Search *search)
{
    bool managed = source == ARG_REGISTRY_SOURCE_MANAGED;
    bool identified = false;
    ArgRegistryReason reason = managed ? check_current_link(discovery) :
                                        ARG_REGISTRY_REASON_NONE;
    if (!reason) {
        discovery->external_desktop = index == VSCODE && !managed;
        reason = inspect_candidate(discovery, index, path, managed, &search->selection,
                                   &identified);
        discovery->external_desktop = false;
    }
    if (reason == ARG_REGISTRY_NOT_FOUND)
        return false;
    if (discovery->scan->failure || !record_candidate(discovery, program, path, source, reason))
        return false;
    if (!reason) {
        program->source = source;
        return true;
    }
    candidate_failure(program, search, reason, identified);
    return false;
}

static void find_program(Discovery *discovery, int index, Search *search)
{
    ArgRegistryProgram *program = &discovery->scan->data->programs[index];
    if (index == VSCODE) {
        char *path = join_path(discovery, discovery->root_path, managed_entry);
        bool found = path && try_candidate(discovery, program, index, path,
                                           ARG_REGISTRY_SOURCE_MANAGED, search);
        free(path);
        if (found || search->blocked)
            return;
    }

    const ProgramSpec *spec = &catalog[index];
    const char *value = discovery->scan->environment[ENV_PATH];
    while (value && !discovery->scan->failure) {
        const char *end = strchr(value, ':');
        size_t length = end ? (size_t)(end - value) : strlen(value);
        for (size_t i = 0; spec->names[i] && !discovery->scan->failure; ++i) {
            char *path, *relative;
            ArgRegistryReason reason = path_candidate(discovery, value, length,
                                                       spec->names[i], false, &path, &relative);
            if (reason) {
                if (path)
                    record_candidate(discovery, program, path, ARG_REGISTRY_SOURCE_PATH, reason);
                free(path);
                if (reason != ARG_REGISTRY_NOT_FOUND)
                    candidate_failure(program, search, reason, false);
                if (search->blocked) {
                    search->blocked_relative = true;
                    return;
                }
                continue;
            }
            bool found = try_candidate(discovery, program, index, path,
                                       ARG_REGISTRY_SOURCE_PATH, search);
            free(path);
            if (found) {
                search->selection.relative_name = relative;
                return;
            }
            free(relative);
            if (search->blocked)
                return;
        }
        value = end ? end + 1 : NULL;
    }

    const char *home = discovery->scan->environment[ENV_HOME];
    for (size_t i = 0; spec->official[i] && !discovery->scan->failure; ++i) {
        const char *location = spec->official[i];
        char *local = NULL;
        if (location[0] != '/') {
            if (!home || home[0] != '/')
                continue;
            local = join_path(discovery, home, location);
            if (!local)
                break;
            location = local;
        }
        bool found = try_candidate(discovery, program, index, location,
                                   ARG_REGISTRY_SOURCE_OFFICIAL, search);
        free(local);
        if (found || search->blocked)
            return;
    }
}

static ArgRegistryReason selection_compare(Discovery *discovery, int index, const Search *search)
{
    const Selection *selection = &search->selection;
    const ArgRegistryProgram *program = &discovery->scan->data->programs[index];
    bool managed = program->source == ARG_REGISTRY_SOURCE_MANAGED;
    const char *name = program->candidates[program->candidate_count - 1].path;
    const struct stat *launch = index == VSCODE ? &selection->target_stat :
                                                   &selection->entry_stat;
    discovery->external_desktop = index == VSCODE && !managed;
    ArgRegistryReason reason = managed ? recheck_failure(check_current_link(discovery)) :
                                        ARG_REGISTRY_REASON_NONE;
    if (!reason && selection->relative_name)
        reason = relative_compare(discovery, selection->relative_name, &selection->entry_stat);
    const struct {
        const char *name;
        const struct stat *expected;
    } paths[] = {
        {name, &selection->entry_stat},
        {selection->path, launch},
        {selection->target, &selection->target_stat},
        {selection->payload_name, &selection->target_stat},
        {selection->vscode_product.name, &selection->vscode_product.stat},
        {selection->vscode_cli.name, &selection->vscode_cli.stat},
    };
    for (size_t i = 0; !reason && i < sizeof(paths) / sizeof(*paths); ++i)
        if (paths[i].name)
            reason = path_compare(discovery, paths[i].name, managed, paths[i].expected);
    discovery->external_desktop = false;
    return reason;
}

static void discard_selection(Discovery *discovery, int index, Search *search,
                               ArgRegistryReason reason)
{
    ArgRegistryProgram *program = &discovery->scan->data->programs[index];
    ArgRegistryCandidate *candidates = (ArgRegistryCandidate *)program->candidates;
    candidates[program->candidate_count - 1].reason = reason;
    program->source = ARG_REGISTRY_SOURCE_NONE;
    candidate_failure(program, search, reason, false);
    free_selection(&search->selection);
}

/* The execution environment uses the captured PATH. Recognise tools by
 * Ubuntu system locations, including aliases to the same file. */
static ArgCheckState command_state(Discovery *discovery, const char *name,
                                    ArgProgramPresence *presence)
{
    char installed[64];
    snprintf(installed, sizeof(installed), "/usr/bin/%s", name);
    bool identified = false, unknown = !discovery->scan->environment[ENV_PATH];
    for (const char *part = discovery->scan->environment[ENV_PATH];
         part && !discovery->scan->failure;) {
        const char *end = strchr(part, ':');
        size_t length = end ? (size_t)(end - part) : strlen(part);
        char *path, *relative;
        ArgRegistryReason reason = path_candidate(discovery, part, length, name,
                                                   !presence, &path, &relative);
        part = end ? end + 1 : NULL;
        if (reason) {
            free(path);
            if (inspection_incomplete(reason)) {
                unknown = true;
                break;
            }
            continue;
        }

        File file = {.fd = -1};
        reason = open_file(discovery, path, false, &file);
        if (!reason && presence) {
            reason = installed_file(discovery, installed, &file);
            identified |= !reason;
            if (reason == ARG_REGISTRY_UNVERIFIED_PRODUCT)
                reason = ARG_REGISTRY_REASON_NONE;
        }
        if (!reason)
            reason = executable_access(discovery, &file);
        if (!reason)
            reason = installed_file(discovery, installed, &file);
        ElfInfo elf = {0};
        if (!reason)
            reason = inspect_elf(discovery, &file, &elf);
        if (!reason && relative)
            reason = relative_compare(discovery, relative, &file.stat);
        if (!reason)
            reason = path_compare(discovery, path, false, &file.stat);
        ArgCheckState loader = !reason ? interpreter_state(discovery, &elf) : ARG_CHECK_FAILED;
        close_file(&file);
        free(relative);
        free(path);
        if (loader == ARG_CHECK_PASSED) {
            if (presence)
                *presence = ARG_PROGRAM_PRESENT;
            return loader;
        }
        if (inspection_incomplete(reason) || reason == ARG_REGISTRY_UNVERIFIED_PRODUCT ||
            loader == ARG_CHECK_UNKNOWN) {
            /* An executable earlier on PATH cannot be skipped as uninstalled. */
            unknown = true;
            break;
        }
        if (reason == ARG_REGISTRY_FORMAT || reason == ARG_REGISTRY_ARCHITECTURE ||
            reason == ARG_REGISTRY_WINDOWS_EXE || !reason)
            break;
    }
    if (presence) {
        if (!identified && !discovery->scan->failure) {
            File system = {.fd = -1};
            ArgRegistryReason reason = open_file(discovery, installed, false, &system);
            identified = !reason;
            unknown |= reason != ARG_REGISTRY_NOT_FOUND && !identified;
            close_file(&system);
        }
        *presence = identified ? ARG_PROGRAM_PRESENT :
                    unknown ? ARG_PROGRAM_PRESENCE_UNKNOWN : ARG_PROGRAM_ABSENT;
    }
    return unknown ? ARG_CHECK_UNKNOWN : ARG_CHECK_FAILED;
}

static ArgCheckState chrome_wrapper_tools(Discovery *discovery)
{
    if (!discovery->scan->environment[ENV_PATH] || discovery->scan->chrome_shell_override)
        return ARG_CHECK_UNKNOWN;
    ArgCheckState state = ARG_CHECK_PASSED;
    for (size_t i = 0; i < sizeof(chrome_tools) / sizeof(*chrome_tools); ++i)
        state = require_both(state, command_state(discovery, chrome_tools[i], NULL));
    return state;
}

static int64_t monotonic_ms(void);

typedef struct {
    ArgCheckState state;
    bool complete;
} ManagerReply;

static int manager_reply(sd_bus_message *message, void *userdata, sd_bus_error *error)
{
    (void)error;
    ManagerReply *reply = userdata;
    const sd_bus_error *remote = sd_bus_message_get_error(message);
    if (remote) {
        if (sd_bus_error_has_name(remote, SD_BUS_ERROR_SERVICE_UNKNOWN) ||
            sd_bus_error_has_name(remote, SD_BUS_ERROR_NAME_HAS_NO_OWNER) ||
            sd_bus_error_has_name(remote, SD_BUS_ERROR_ACCESS_DENIED))
            reply->state = ARG_CHECK_FAILED;
    } else {
        const char *version = NULL;
        if (sd_bus_message_read(message, "v", "s", &version) > 0 && version && *version)
            reply->state = ARG_CHECK_PASSED;
    }
    reply->complete = true;
    return 1;
}

static bool manager_unavailable(int error)
{
    return error == -ENOENT || error == -ECONNREFUSED ||
           error == -EACCES || error == -EPERM;
}

static ArgCheckState manager_state(Discovery *discovery)
{
    int64_t start = monotonic_ms();
    if (start < 0)
        return ARG_CHECK_UNKNOWN;
    const int64_t deadline = start + PROBE_MS;
    sd_bus *bus = NULL;
    sd_bus_slot *slot = NULL;
    ManagerReply reply = {0};
    char address[64];
    snprintf(address, sizeof(address), "unix:path=/run/user/%lu/bus",
             (unsigned long)geteuid());
    /* Use the Ubuntu user bus directly. Environment overrides may select
     * transports that start programs or connect to an unrelated session. */
    int result = sd_bus_new(&bus);
    if (result >= 0)
        result = sd_bus_set_address(bus, address);
    if (result >= 0)
        result = sd_bus_set_bus_client(bus, 1);
    if (result >= 0)
        result = sd_bus_set_method_call_timeout(bus, PROBE_MS * UINT64_C(1000));
    if (result >= 0) {
        result = sd_bus_start(bus);
        if (manager_unavailable(result))
            reply = (ManagerReply){.state = ARG_CHECK_FAILED, .complete = true};
    }
    int64_t now = monotonic_ms();
    if (result >= 0 && now >= 0 && now < deadline)
        result = sd_bus_call_method_async(bus, &slot, "org.freedesktop.systemd1",
                                         "/org/freedesktop/systemd1",
                                         "org.freedesktop.DBus.Properties", "Get",
                                         manager_reply, &reply, "ss",
                                         "org.freedesktop.systemd1.Manager", "Version");
    while (result >= 0 && !reply.complete && now >= 0 && now < deadline) {
        result = sd_bus_process(bus, NULL);
        now = monotonic_ms();
        if (result == 0 && !reply.complete && now >= 0 && now < deadline) {
            result = sd_bus_wait(bus, (uint64_t)(deadline - now) * 1000);
            if (result == -EINTR)
                result = 0;
            now = monotonic_ms();
        }
    }
    if (result < 0)
        note_resource(discovery, -result);
    sd_bus_slot_unref(slot);
    sd_bus_unref(bus);
    return reply.complete && now >= 0 && now < deadline ? reply.state : ARG_CHECK_UNKNOWN;
}

typedef enum { PROBE_SUCCESS, PROBE_REJECTED, PROBE_UNKNOWN } ProbeResult;

static int above_stdio(int fd)
{
    if (fd < 0 || fd >= 3)
        return fd;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    int error = errno;
    close(fd);
    errno = error;
    return copy;
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* Only known, verified native system probes reach this function. The parent
 * owns the PID until waitpid, including when it signals the probe group.
 */
static ProbeResult run_probe(Discovery *discovery, int program, char *const argv[],
                             char *const environment[])
{
    int pipes[2] = {-1, -1};
    int executable = -1;
    ProbeResult result = PROBE_UNKNOWN;
    int input = above_stdio(open_retry("/dev/null", O_RDONLY | O_CLOEXEC));
    if (input < 0) {
        note_resource(discovery, errno);
        goto close_fds;
    }
    executable = fcntl(program, F_DUPFD_CLOEXEC, 3);
    if (executable < 0 || pipe2(pipes, O_CLOEXEC) < 0) {
        note_resource(discovery, errno);
        goto close_fds;
    }
    pipes[0] = above_stdio(pipes[0]);
    if (pipes[0] < 0) {
        note_resource(discovery, errno);
        goto close_fds;
    }
    pipes[1] = above_stdio(pipes[1]);
    if (pipes[1] < 0 || fcntl(pipes[0], F_SETFL, O_NONBLOCK) < 0) {
        note_resource(discovery, errno);
        goto close_fds;
    }
    int64_t start = monotonic_ms();
    if (start < 0)
        goto close_fds;
    sigset_t signals;
    sigemptyset(&signals);
    pid_t pid = fork();
    if (pid < 0) {
        note_resource(discovery, errno);
        if (errno == EAGAIN)
            discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        goto close_fds;
    }
    if (pid == 0) {
        if (setpgid(0, 0) < 0 || sigprocmask(SIG_SETMASK, &signals, NULL) < 0 ||
            dup2(input, STDIN_FILENO) < 0 || dup2(pipes[1], STDOUT_FILENO) < 0 ||
            dup2(pipes[1], STDERR_FILENO) < 0 ||
            syscall(SYS_close_range, 3U, ~0U, CLOSE_RANGE_CLOEXEC) < 0)
            _exit(125);
        execveat(executable, "", argv, environment, AT_EMPTY_PATH);
        _exit(126);
    }

    (void)setpgid(pid, pid);
    close(pipes[1]);
    pipes[1] = -1;
    size_t total = 0;
    bool eof = false, reaped = false;
    int status;
    struct pollfd poller = {.fd = pipes[0], .events = POLLIN};
    for (;;) {
        int64_t now = monotonic_ms();
        if (now < 0 || now - start >= PROBE_MS)
            break;
        if (eof) {
            pid_t finished = waitpid(pid, &status, WNOHANG);
            if (finished == pid) {
                reaped = true;
                if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                    result = PROBE_SUCCESS;
                else if (WIFEXITED(status) && WEXITSTATUS(status) == 1)
                    result = PROBE_REJECTED;
                break;
            }
            if (finished < 0 && errno != EINTR) {
                reaped = errno == ECHILD;
                break;
            }
            poll(NULL, 0, 5);
            continue;
        }
        int count = poll(&poller, 1, (int)(PROBE_MS - (now - start)));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        char buffer[1024];
        ssize_t n = read(pipes[0], buffer, sizeof(buffer));
        if (n == 0)
            eof = true;
        else if (n < 0 && errno != EAGAIN && errno != EINTR) {
            note_resource(discovery, errno);
            break;
        } else if (n > 0) {
            total += (size_t)n;
            if (total > PROBE_OUTPUT)
                break;
        }
    }
    if (!reaped) {
        (void)kill(-pid, SIGKILL);
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
            ;
    }

close_fds:
    if (input >= 0)
        close(input);
    if (executable >= 0)
        close(executable);
    if (pipes[0] >= 0)
        close(pipes[0]);
    if (pipes[1] >= 0)
        close(pipes[1]);
    return result;
}

typedef struct {
    ArgCheckState state;
    const char *detail;
    bool configured;
} GuiCheck;

static GuiCheck gui_state(Discovery *discovery, bool wayland)
{
    char **saved = discovery->scan->environment;
    const char *display = saved[wayland ? ENV_WAYLAND : ENV_DISPLAY];
    if (wayland && (!display || !*display) && saved[ENV_RUNTIME] &&
        saved[ENV_RUNTIME][0] == '/') {
        char *socket = join_path(discovery, saved[ENV_RUNTIME], "wayland-0");
        struct stat info;
        if (socket) {
            int result = fstatat_retry(AT_FDCWD, socket, &info, 0);
            if (result == 0 && S_ISSOCK(info.st_mode))
                display = "wayland-0";
            else if (result < 0 && errno != ENOENT && errno != ENOTDIR) {
                note_resource(discovery, errno);
                free(socket);
                return (GuiCheck){ARG_CHECK_UNKNOWN,
                    "Wayland socket could not be checked. Verify the GUI session and retry.", true};
            }
        }
        free(socket);
    }
    if (!display || !*display)
        return (GuiCheck){ARG_CHECK_FAILED, wayland ?
            "No Wayland display or socket. Open ARG from a GUI terminal." :
            "No X11 display (DISPLAY is unset). Open ARG from a GUI terminal.", false};
    if (wayland && display[0] != '/' && (!saved[ENV_RUNTIME] || saved[ENV_RUNTIME][0] != '/'))
        return (GuiCheck){ARG_CHECK_UNKNOWN,
            "Wayland runtime directory is unavailable. Use the logged-in GUI session.", true};

    const char *path = wayland ? "/usr/bin/wayland-info" : "/usr/bin/xdpyinfo";
    File helper = {.fd = -1};
    ArgRegistryReason reason = open_file(discovery, path, false, &helper);
    ElfInfo elf = {0};
    if (reason || helper.stat.st_uid != 0 || (helper.stat.st_mode & 0022) ||
        inspect_elf(discovery, &helper, &elf) || executable_access(discovery, &helper) ||
        interpreter_state(discovery, &elf) != ARG_CHECK_PASSED) {
        close_file(&helper);
        return (GuiCheck){ARG_CHECK_UNKNOWN,
            reason == ARG_REGISTRY_NOT_FOUND ?
                (wayland ? "Wayland check tool /usr/bin/wayland-info is missing. Install it and retry." :
                           "X11 check tool /usr/bin/xdpyinfo is missing. Install it and retry.") :
                (wayland ? "Wayland check tool could not be verified. Check /usr/bin/wayland-info." :
                           "X11 check tool could not be verified. Check /usr/bin/xdpyinfo."), true};
    }

    char *environment[5] = {NULL};
    environment[0] = "LC_ALL=C";
    const int keys[3] = {wayland ? ENV_WAYLAND : ENV_DISPLAY,
                         wayland ? ENV_RUNTIME : ENV_XAUTHORITY, ENV_HOME};
    size_t count = 1;
    for (size_t i = 0; i < (wayland ? 2U : 3U); ++i) {
        int key = keys[i];
        const char *value = i ? saved[key] : display;
        if (value) {
            if (asprintf(&environment[count], "%s=%s", environment_names[key], value) < 0) {
                discovery->scan->failure = ARG_REGISTRY_RESOURCES;
                break;
            }
            ++count;
        }
    }
    char *argv[] = {(char *)path, NULL};
    ProbeResult result = discovery->scan->failure ? PROBE_UNKNOWN :
                         run_probe(discovery, helper.fd, argv, environment);
    for (size_t i = 1; i < count; ++i)
        free(environment[i]);
    close_file(&helper);
    if (result == PROBE_SUCCESS)
        return (GuiCheck){.state = ARG_CHECK_PASSED, .configured = true};
    return (GuiCheck){result == PROBE_REJECTED ? ARG_CHECK_FAILED : ARG_CHECK_UNKNOWN,
        result == PROBE_REJECTED ?
            (wayland ? "Wayland connection failed. Reopen ARG in the active GUI session." :
                       "X11 connection failed. Reopen ARG in the active GUI session.") :
            (wayland ? "Wayland connection could not be confirmed. Check the GUI session and retry." :
                       "X11 connection could not be confirmed. Check the GUI session and retry."), true};
}

typedef struct {
    ArgCheckState xterm;
    ArgProgramPresence xterm_presence;
    ArgCheckState systemd_run;
    ArgCheckState manager;
    GuiCheck x11;
    GuiCheck wayland;
    ArgCheckState node;
    ArgCheckState chrome_tools;
} Runtime;

static void add_dependency(RegistryData *data, int index, ArgRegistryDependencyId id,
                           ArgCheckState state, bool gui)
{
    ArgRegistryProgram *program = &data->programs[index];
    ArgRegistryReason reason = state == ARG_CHECK_PASSED ? ARG_REGISTRY_REASON_NONE :
                               state == ARG_CHECK_UNKNOWN ? ARG_REGISTRY_UNCONFIRMED :
                               gui ? ARG_REGISTRY_GUI_UNAVAILABLE :
                                     ARG_REGISTRY_DEPENDENCY_MISSING;
    static const char *const label[] = {
        [ARG_REGISTRY_XTERM] = "xterm",
        [ARG_REGISTRY_SYSTEMD_RUN] = "systemd-run",
        [ARG_REGISTRY_USER_MANAGER] = "systemd User Manager",
        [ARG_REGISTRY_X11] = "X11 or XWayland",
        [ARG_REGISTRY_WAYLAND] = "Wayland",
        [ARG_REGISTRY_NODE] = "Linux Node.js for the Codex npm launcher",
        [ARG_REGISTRY_INTERPRETER] = "ELF loader and launcher interpreter",
    };
    data->dependencies[index][program->dependency_count++] =
        (ArgRegistryDependency){.id = id, .state = state, .reason = reason,
                                .detail = label[id]};
}

static ArgProgramIssue public_issue(ArgRegistryReason reason)
{
    switch (reason) {
    case ARG_REGISTRY_REASON_NONE:
    case ARG_REGISTRY_UNCONFIRMED:
        return ARG_PROGRAM_ISSUE_NONE;
    case ARG_REGISTRY_NOT_FOUND:
        return ARG_PROGRAM_ISSUE_NOT_FOUND;
    case ARG_REGISTRY_PERMISSION:
        return ARG_PROGRAM_ISSUE_NO_EXEC_PERMISSION;
    case ARG_REGISTRY_DEPENDENCY_MISSING:
        return ARG_PROGRAM_ISSUE_MISSING_DEPENDENCY;
    case ARG_REGISTRY_GUI_UNAVAILABLE:
        return ARG_PROGRAM_ISSUE_GUI_UNAVAILABLE;
    case ARG_REGISTRY_INSPECTION_FAILED:
    case ARG_REGISTRY_REPLACED:
    case ARG_REGISTRY_ROOT_FAILED:
    case ARG_REGISTRY_RESOURCES:
    case ARG_REGISTRY_CANCELLED:
        return ARG_PROGRAM_ISSUE_DISCOVERY_FAILED;
    default:
        return ARG_PROGRAM_ISSUE_UNSUPPORTED_LAUNCHER;
    }
}

/* Explain only facts already collected by this scan; never probe from UI. */
static const char *runtime_detail(int index, const Selection *selection,
                                  const Runtime *runtime, ArgRegistryReason reason)
{
    bool agent = catalog[index].group == ARG_GROUP_AGENT;
    if (reason == ARG_REGISTRY_DEPENDENCY_MISSING) {
        if (runtime->systemd_run == ARG_CHECK_FAILED)
            return "systemd-run is unavailable on PATH. Check the systemd installation.";
        if (runtime->manager == ARG_CHECK_FAILED)
            return "systemd User Manager is unavailable. Use a normal user login session.";
        if (selection->interpreter == ARG_CHECK_FAILED)
            return "Program loader or interpreter is unavailable. Check the Linux installation.";
        if (selection->node && runtime->node == ARG_CHECK_FAILED)
            return "Linux Node.js is unavailable. Check the Codex npm runtime.";
        if (agent && runtime->xterm == ARG_CHECK_FAILED)
            return runtime->xterm_presence == ARG_PROGRAM_ABSENT ?
                "xterm is not installed. ARG opens Agents in an independent X11 terminal; install xterm." :
                "xterm is installed but unusable. Check its executable and runtime requirements.";
    }
    if (reason == ARG_REGISTRY_GUI_UNAVAILABLE || reason == ARG_REGISTRY_UNCONFIRMED) {
        if (agent && runtime->x11.state != ARG_CHECK_PASSED)
            return runtime->x11.detail;
        if (!agent && runtime->x11.state != ARG_CHECK_PASSED &&
            runtime->wayland.state != ARG_CHECK_PASSED) {
            if (runtime->x11.configured) return runtime->x11.detail;
            if (runtime->wayland.configured) return runtime->wayland.detail;
            return "No GUI display is configured. Open ARG from a desktop terminal with X11 or Wayland.";
        }
        if (agent && runtime->xterm == ARG_CHECK_UNKNOWN)
            return "xterm could not be verified. Check its installation and PATH, then retry.";
    }
    return arg_registry_reason_text(reason);
}

static void finish_program(RegistryData *data, int index, Search *search,
                           const Runtime *runtime)
{
    ArgRegistryProgram *program = &data->programs[index];
    Selection *selection = &search->selection;
    bool agent = catalog[index].group == ARG_GROUP_AGENT;
    add_dependency(data, index, ARG_REGISTRY_SYSTEMD_RUN, runtime->systemd_run, false);
    add_dependency(data, index, ARG_REGISTRY_USER_MANAGER, runtime->manager, false);
    add_dependency(data, index, ARG_REGISTRY_X11, runtime->x11.state, true);
    if (agent) {
        add_dependency(data, index, ARG_REGISTRY_XTERM, runtime->xterm, false);
        ArgRegistryDependency *xterm =
            &data->dependencies[index][program->dependency_count - 1];
        xterm->presence = runtime->xterm_presence;
        if (xterm->presence == ARG_PROGRAM_ABSENT)
            xterm->reason = ARG_REGISTRY_NOT_FOUND;
    } else {
        add_dependency(data, index, ARG_REGISTRY_WAYLAND, runtime->wayland.state, true);
    }

    if (selection->path) {
        program->path = selection->path;
        program->target = selection->target;
        program->version = selection->version;
        program->view.presence = ARG_PROGRAM_PRESENT;
        program->view.executable = ARG_CHECK_PASSED;
        selection->path = NULL;
        selection->target = NULL;
        selection->version = NULL;

        add_dependency(data, index, ARG_REGISTRY_INTERPRETER, selection->interpreter, false);
        ArgCheckState requirements = require_both(runtime->systemd_run, runtime->manager);
        requirements = require_both(requirements, selection->interpreter);
        if (selection->node) {
            add_dependency(data, index, ARG_REGISTRY_NODE, runtime->node, false);
            requirements = require_both(requirements, runtime->node);
        }
        if (agent)
            requirements = require_both(requirements, runtime->xterm);
        if (selection->chrome_wrapper)
            requirements = require_both(requirements, runtime->chrome_tools);

        ArgCheckState gui = runtime->x11.state;
        if (!agent) {
            if (gui == ARG_CHECK_PASSED || runtime->wayland.state == ARG_CHECK_PASSED)
                gui = ARG_CHECK_PASSED;
            else
                gui = gui == ARG_CHECK_FAILED && runtime->wayland.state == ARG_CHECK_FAILED ?
                      ARG_CHECK_FAILED : ARG_CHECK_UNKNOWN;
        }
        program->view.runtime = require_both(requirements, gui);
        program->reason = requirements == ARG_CHECK_FAILED ? ARG_REGISTRY_DEPENDENCY_MISSING :
                          gui == ARG_CHECK_FAILED ? ARG_REGISTRY_GUI_UNAVAILABLE :
                          program->view.runtime == ARG_CHECK_UNKNOWN ? ARG_REGISTRY_UNCONFIRMED :
                          ARG_REGISTRY_REASON_NONE;
    } else {
        program->view.presence = search->identified ? ARG_PROGRAM_PRESENT :
                                 search->incomplete ? ARG_PROGRAM_PRESENCE_UNKNOWN :
                                                      ARG_PROGRAM_ABSENT;
        if (program->reason) {
            program->view.executable = search->blocked || inspection_incomplete(program->reason) ?
                                       ARG_CHECK_UNKNOWN : ARG_CHECK_FAILED;
        } else {
            program->reason = ARG_REGISTRY_NOT_FOUND;
        }
    }
    program->view.issue = public_issue(program->reason);
    program->view.detail = program->path ?
        runtime_detail(index, selection, runtime, program->reason) :
        arg_registry_reason_text(program->reason);
    if (selection->chrome_wrapper && runtime->chrome_tools == ARG_CHECK_FAILED)
        program->view.detail = "Chrome wrapper tool unavailable on PATH";
    else if (selection->chrome_wrapper && program->reason == ARG_REGISTRY_UNCONFIRMED &&
             runtime->chrome_tools == ARG_CHECK_UNKNOWN)
        program->view.detail = "Chrome wrapper tools could not be verified in the launch environment";
    else if (search->blocked_relative && program->reason == ARG_REGISTRY_INSPECTION_FAILED)
        program->view.detail = "Earlier relative PATH candidate could not be verified by absolute path";
    if (program->path) {
        const char *detail = program->view.detail ? program->view.detail : "";
        snprintf(data->details[index], sizeof data->details[index],
                 "%s%sDetected executable: %s", detail, *detail ? "\n" : "", program->path);
        program->view.detail = data->details[index];
    }
}

static void initialize_data(RegistryData *data, bool initial)
{
    for (size_t i = 0; i < PROGRAM_COUNT; ++i) {
        data->programs[i].view = (ArgProgramView){
            .id = catalog[i].id, .group = catalog[i].group, .label = catalog[i].label
        };
        data->programs[i].dependencies = data->dependencies[i];
        if (!initial)
            continue;
        add_dependency(data, i, ARG_REGISTRY_SYSTEMD_RUN, ARG_CHECK_UNKNOWN, false);
        add_dependency(data, i, ARG_REGISTRY_USER_MANAGER, ARG_CHECK_UNKNOWN, false);
        add_dependency(data, i, ARG_REGISTRY_X11, ARG_CHECK_UNKNOWN, true);
        if (catalog[i].group == ARG_GROUP_AGENT)
            add_dependency(data, i, ARG_REGISTRY_XTERM, ARG_CHECK_UNKNOWN, false);
        else
            add_dependency(data, i, ARG_REGISTRY_WAYLAND, ARG_CHECK_UNKNOWN, true);
    }
}

static void destroy_data(RegistryData *data)
{
    if (!data)
        return;
    for (size_t i = 0; i < PROGRAM_COUNT; ++i) {
        ArgRegistryProgram *program = &data->programs[i];
        free((char *)program->path);
        free((char *)program->target);
        free((char *)program->version);
        for (size_t j = 0; j < program->candidate_count; ++j)
            free((char *)program->candidates[j].path);
        free((ArgRegistryCandidate *)program->candidates);
    }
    free(data);
}

static void destroy_scan(ArgRegistryScan *scan)
{
    for (size_t i = 0; i < ENV_COUNT; ++i)
        free(scan->environment[i]);
    if (scan->cwd_fd >= 0)
        close(scan->cwd_fd);
    destroy_data(scan->data);
    free(scan);
}

ArgResult arg_registry_create(ArgRegistry **out)
{
    if (!out)
        return ARG_INVALID;
    *out = calloc(1, sizeof(**out));
    if (!*out)
        return ARG_FAILED;
    initialize_data(&(*out)->initial, true);
    return ARG_OK;
}

void arg_registry_destroy(ArgRegistry *registry)
{
    if (registry) {
        destroy_data(registry->data);
        free(registry);
    }
}

static void fail_attempt(ArgRegistry *registry, ArgRegistryReason reason)
{
    registry->status.state = ARG_REGISTRY_FAILED;
    registry->status.result = ARG_FAILED;
    registry->status.reason = reason;
}

static bool capture_environment(ArgRegistryScan *scan)
{
    scan->cwd_fd = -1;
    for (size_t i = 0; i < ENV_COUNT; ++i) {
        const char *value = getenv(environment_names[i]);
        if (value && !(scan->environment[i] = strdup(value)))
            return false;
    }
    const char *bash_env = getenv("BASH_ENV");
    const char *shellopts = getenv("SHELLOPTS");
    scan->chrome_shell_override = (bash_env && *bash_env) ||
        (shellopts && (strstr(shellopts, "errexit") || strstr(shellopts, "noexec") ||
                       strstr(shellopts, "nounset")));
    for (size_t i = 0; i < sizeof(chrome_tools) / sizeof(*chrome_tools); ++i) {
        char key[64];
        snprintf(key, sizeof(key), "BASH_FUNC_%s%%%%", chrome_tools[i]);
        if (getenv(key))
            scan->chrome_shell_override = true;
    }
    const char *part = scan->environment[ENV_PATH];
    while (part && *part == '/') {
        const char *end = strchr(part, ':');
        part = end ? end + 1 : NULL;
    }
    if (!part)
        return true;
    /* Pin "." directly. Resolving its absolute name belongs to the worker. */
    scan->cwd_fd = open_retry(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
    return scan->cwd_fd >= 0 || !resource_error(errno);
}

ArgResult arg_registry_begin(ArgRegistry *registry, ArgRegistryScan **out)
{
    if (!out)
        return ARG_INVALID;
    *out = NULL;
    if (!registry)
        return ARG_INVALID;
    if (registry->status.state == ARG_REGISTRY_SCANNING)
        return ARG_BUSY;
    if (registry->status.attempt == UINT64_MAX) {
        fail_attempt(registry, ARG_REGISTRY_RESOURCES);
        return ARG_FAILED;
    }

    ++registry->status.attempt;
    ArgRegistryScan *scan = calloc(1, sizeof(*scan));
    bool captured = scan && capture_environment(scan);
    if (!captured) {
        int error = errno;
        if (scan)
            destroy_scan(scan);
        fail_attempt(registry, resource_error(error) ? ARG_REGISTRY_RESOURCES :
                                                      ARG_REGISTRY_INSPECTION_FAILED);
        return ARG_FAILED;
    }
    scan->owner = registry;
    scan->attempt = registry->status.attempt;
    registry->status.state = ARG_REGISTRY_SCANNING;
    registry->status.result = ARG_BUSY;
    registry->status.reason = ARG_REGISTRY_REASON_NONE;
    *out = scan;
    return ARG_OK;
}

ArgResult arg_registry_collect(ArgRegistryScan *scan, const ArgStateIo *io)
{
    if (!scan || !io || scan->collected)
        return ARG_INVALID;
    scan->collected = true;
    scan->data = calloc(1, sizeof(*scan->data));
    if (!scan->data) {
        scan->failure = ARG_REGISTRY_RESOURCES;
        return ARG_FAILED;
    }
    initialize_data(scan->data, false);

    Discovery discovery = {.scan = scan, .root_fd = -1};
    errno = 0;
    if (arg_state_apps_root(io, &discovery.root_path, &discovery.root_fd) != ARG_OK) {
        scan->failure = resource_error(errno) ? ARG_REGISTRY_RESOURCES :
                                               ARG_REGISTRY_ROOT_FAILED;
        return ARG_FAILED;
    }
    if (fstat_retry(discovery.root_fd, &discovery.root_stat) < 0) {
        int error = errno;
        close(discovery.root_fd);
        free(discovery.root_path);
        scan->failure = resource_error(error) ? ARG_REGISTRY_RESOURCES : ARG_REGISTRY_ROOT_FAILED;
        return ARG_FAILED;
    }

    Search search[PROGRAM_COUNT] = {0};
    for (int i = 0; i < PROGRAM_COUNT && !scan->failure; ++i)
        find_program(&discovery, i, &search[i]);
    if (!scan->failure) {
        Runtime runtime = {0};
        runtime.xterm = command_state(&discovery, "xterm", &runtime.xterm_presence);
        runtime.systemd_run = command_state(&discovery, "systemd-run", NULL);
        if (!scan->failure)
            runtime.manager = manager_state(&discovery);
        if (!scan->failure)
            runtime.x11 = gui_state(&discovery, false);
        if (!scan->failure)
            runtime.wayland = gui_state(&discovery, true);
        /* Retry changed selections once, including their launcher dependencies,
         * before doing the final path and resource checks. */
        for (unsigned pass = 0; pass < 2 && !scan->failure; ++pass) {
            runtime.node = search[CODEX].selection.node ?
                           command_state(&discovery, "node", NULL) :
                           ARG_CHECK_UNKNOWN;
            runtime.chrome_tools = search[CHROME].selection.chrome_wrapper ?
                                   chrome_wrapper_tools(&discovery) : ARG_CHECK_UNKNOWN;
            bool replaced[PROGRAM_COUNT] = {0};
            bool retry = false;
            for (int i = 0; i < PROGRAM_COUNT && !scan->failure; ++i) {
                if (search[i].selection.path) {
                    ArgRegistryReason reason = selection_compare(&discovery, i, &search[i]);
                    if (reason) {
                        discard_selection(&discovery, i, &search[i], reason);
                        replaced[i] = reason == ARG_REGISTRY_REPLACED;
                        retry |= replaced[i];
                    }
                }
            }
            if (!retry || pass == 1)
                break;
            for (int i = 0; i < PROGRAM_COUNT && !scan->failure; ++i)
                if (replaced[i])
                    find_program(&discovery, i, &search[i]);
        }
        if (!scan->failure && root_compare(&discovery, io) && !scan->failure)
            scan->failure = ARG_REGISTRY_ROOT_FAILED;
        if (!scan->failure) {
            for (int i = 0; i < PROGRAM_COUNT; ++i)
                finish_program(scan->data, i, &search[i], &runtime);
        }
    }

    for (int i = 0; i < PROGRAM_COUNT; ++i)
        free_selection(&search[i].selection);
    free(discovery.root_path);
    close(discovery.root_fd);
    return scan->failure ? ARG_FAILED : ARG_OK;
}

ArgResult arg_registry_publish(ArgRegistry *registry, ArgRegistryScan **scan)
{
    if (!registry || !scan || !*scan || (*scan)->owner != registry)
        return ARG_INVALID;
    ArgRegistryScan *result = *scan;
    *scan = NULL;
    ArgResult code;
    if (registry->status.state != ARG_REGISTRY_SCANNING ||
        registry->status.attempt != result->attempt) {
        code = ARG_UNAVAILABLE;
    } else if (!result->collected || result->failure) {
        fail_attempt(registry, result->failure ? result->failure : ARG_REGISTRY_CANCELLED);
        code = ARG_FAILED;
    } else {
        destroy_data(registry->data);
        registry->data = result->data;
        result->data = NULL;
        registry->status.state = ARG_REGISTRY_CURRENT;
        registry->status.generation = result->attempt;
        registry->status.result = ARG_OK;
        registry->status.reason = ARG_REGISTRY_REASON_NONE;
        code = ARG_OK;
    }
    destroy_scan(result);
    return code;
}

ArgResult arg_registry_cancel(ArgRegistry *registry, uint64_t attempt)
{
    if (!registry || !attempt)
        return ARG_INVALID;
    if (registry->status.state != ARG_REGISTRY_SCANNING ||
        registry->status.attempt != attempt)
        return ARG_UNAVAILABLE;
    fail_attempt(registry, ARG_REGISTRY_CANCELLED);
    return ARG_OK;
}

ArgRegistryStatus arg_registry_status(const ArgRegistry *registry)
{
    if (!registry)
        return (ArgRegistryStatus){.result = ARG_INVALID};
    return registry->status;
}

static const RegistryData *published_data(const ArgRegistry *registry)
{
    return registry->data ? registry->data : &registry->initial;
}

ArgResult arg_registry_find(const ArgRegistry *registry, ArgProgramId id,
                            const ArgRegistryProgram **out)
{
    if (!out)
        return ARG_INVALID;
    *out = NULL;
    if (!registry || !id || !*id)
        return ARG_INVALID;
    for (size_t i = 0; i < PROGRAM_COUNT; ++i) {
        if (!strcmp(catalog[i].id, id)) {
            *out = &published_data(registry)->programs[i];
            return ARG_OK;
        }
    }
    return ARG_UNAVAILABLE;
}

ArgResult arg_registry_group(const ArgRegistry *registry, ArgGroupId group,
                             const ArgRegistryProgram **out, size_t *count)
{
    if (out)
        *out = NULL;
    if (count)
        *count = 0;
    if (!registry || !out || !count || (group != ARG_GROUP_AGENT && group != ARG_GROUP_APP))
        return ARG_INVALID;
    size_t i = 0;
    while (i < PROGRAM_COUNT && catalog[i].group != group)
        ++i;
    if (i < PROGRAM_COUNT)
        *out = &published_data(registry)->programs[i];
    while (i < PROGRAM_COUNT && catalog[i].group == group) {
        ++*count;
        ++i;
    }
    return ARG_OK;
}

ArgResult arg_registry_dependencies(const ArgRegistry *registry, ArgProgramId id,
                                    const ArgRegistryDependency **out, size_t *count)
{
    if (out)
        *out = NULL;
    if (count)
        *count = 0;
    if (!out || !count)
        return ARG_INVALID;
    const ArgRegistryProgram *program;
    ArgResult result = arg_registry_find(registry, id, &program);
    if (result == ARG_OK) {
        *out = program->dependencies;
        *count = program->dependency_count;
    }
    return result;
}

ArgResult arg_registry_current_view(const ArgRegistry *registry, ArgProgramId id,
                                    ArgProgramView *out)
{
    if (!out)
        return ARG_INVALID;
    *out = (ArgProgramView){0};
    const ArgRegistryProgram *program;
    ArgResult result = arg_registry_find(registry, id, &program);
    if (result != ARG_OK)
        return result;
    *out = program->view;
    if (registry->status.state != ARG_REGISTRY_CURRENT) {
        out->presence = ARG_PROGRAM_PRESENCE_UNKNOWN;
        out->executable = ARG_CHECK_UNKNOWN;
        out->runtime = ARG_CHECK_UNKNOWN;
        if (registry->status.state == ARG_REGISTRY_FAILED) {
            out->issue = ARG_PROGRAM_ISSUE_DISCOVERY_FAILED;
            out->detail = arg_registry_reason_text(registry->status.reason);
        } else {
            out->issue = ARG_PROGRAM_ISSUE_NONE;
            out->detail = registry->status.state == ARG_REGISTRY_SCANNING ?
                          "Registry scan in progress" : "Registry has not scanned yet";
        }
    }
    return ARG_OK;
}

static ArgResult get_path(const ArgRegistry *registry, ArgProgramId id,
                          bool ready, const char **out)
{
    if (!out)
        return ARG_INVALID;
    *out = NULL;
    const ArgRegistryProgram *program;
    ArgResult result = arg_registry_find(registry, id, &program);
    if (result != ARG_OK)
        return result;
    if (registry->status.state != ARG_REGISTRY_CURRENT ||
        program->view.presence != ARG_PROGRAM_PRESENT ||
        program->view.executable != ARG_CHECK_PASSED ||
        !program->path || program->path[0] != '/' ||
        (ready && program->view.runtime != ARG_CHECK_PASSED))
        return ARG_UNAVAILABLE;
    *out = program->path;
    return ARG_OK;
}

ArgResult arg_registry_verified_path(const ArgRegistry *registry, ArgProgramId id,
                                     const char **out)
{
    return get_path(registry, id, false, out);
}

ArgResult arg_registry_ready_path(const ArgRegistry *registry, ArgProgramId id,
                                  const char **out)
{
    return get_path(registry, id, true, out);
}
