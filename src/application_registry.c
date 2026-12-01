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

enum { ENV_PATH, ENV_HOME, ENV_DISPLAY, ENV_XAUTHORITY, ENV_WAYLAND, ENV_RUNTIME,
       ENV_COUNT };
static const char *const environment_names[] = {
    "PATH", "HOME", "DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR"
};

typedef struct {
    ArgRegistryProgram programs[PROGRAM_COUNT];
    ArgRegistryDependency dependencies[PROGRAM_COUNT][MAX_DEPS];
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
    char *cwd;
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
    char *path;
    char *target;
    char *version;
    char *payload_name;
    struct stat entry_stat;
    struct stat target_stat;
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
    case EALREADY: return ARG_REGISTRY_MANAGED_ALIAS;
    case ELOOP: return ARG_REGISTRY_LINK_LOOP;
    case ENOTDIR: return ARG_REGISTRY_FILE_TYPE;
    default: return ARG_REGISTRY_INSPECTION_FAILED;
    }
}

static int open_beneath(int directory, const char *path, unsigned flags)
{
    const struct open_how how = {
        .flags = flags | O_CLOEXEC,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS
    };
    return (int)syscall(SYS_openat2, directory, path, &how, sizeof(how));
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

static bool fd_matches(int fd, const struct stat *expected)
{
    struct stat current;
    return fstat(fd, &current) == 0 && same_file(expected, &current);
}

/* Pin each component, including each symlink before reading it. A PATH alias
 * must not enter the managed tree and then follow an invalid link out of it.
 */
static int open_external_desktop(const Discovery *discovery, const char *name)
{
    char pending[PATH_MAX];
    if (strlen(name) >= sizeof(pending)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(pending, name);
    int directory = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0)
        return -1;

    unsigned links = 0;
    int failure = ENOENT;
    char *tail = pending;
    for (char *part; (part = strsep(&tail, "/")) != NULL;) {
        if (!*part)
            continue;
        int fd = openat(directory, part, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            failure = errno;
            break;
        }
        struct stat info;
        int error = 0;
        if (fstat(fd, &info) < 0) {
            error = errno;
        } else if (same_directory(&info, &discovery->root_stat)) {
            error = EALREADY;
        } else if (S_ISLNK(info.st_mode)) {
            char link[PATH_MAX];
            ssize_t length = ++links <= 40 ? readlinkat(fd, "", link, sizeof(link)) : -1;
            if (links > 40) {
                error = ELOOP;
            } else if (length < 0) {
                error = errno;
            } else if (length == 0 || length == (ssize_t)sizeof(link) ||
                       (tail && (size_t)length + 1 + strlen(tail) >= sizeof(pending))) {
                error = ENAMETOOLONG;
            } else {
                if (tail)
                    memmove(pending + length + 1, tail, strlen(tail) + 1);
                memcpy(pending, link, (size_t)length);
                pending[length] = tail ? '/' : '\0';
                tail = pending;
                if (*pending == '/') {
                    int top = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
                    if (top < 0) {
                        error = errno;
                    } else {
                        close(directory);
                        directory = top;
                    }
                }
            }
        } else if (!tail) {
            close(directory);
            return fd;
        } else if (!S_ISDIR(info.st_mode)) {
            error = ENOTDIR;
        } else {
            close(directory);
            directory = fd;
            continue;
        }
        close(fd);
        if (error) {
            failure = error;
            break;
        }
    }
    close(directory);
    errno = failure;
    return -1;
}

static int open_location(Discovery *discovery, const char *name, bool managed)
{
    if (!managed)
        return discovery->external_desktop ? open_external_desktop(discovery, name) :
                                             open(name, O_PATH | O_CLOEXEC);

    size_t length = strlen(discovery->root_path);
    if (strncmp(name, discovery->root_path, length) || name[length] != '/') {
        errno = EXDEV;
        return -1;
    }
    return open_beneath(discovery->root_fd, name + length + 1, O_PATH);
}

static bool path_matches(Discovery *discovery, const char *name, bool managed,
                         const struct stat *expected)
{
    int fd = open_location(discovery, name, managed);
    if (fd < 0) {
        note_resource(discovery, errno);
        return false;
    }
    bool same = fd_matches(fd, expected);
    close(fd);
    return same;
}

/* Resolve with O_PATH first so a special file cannot block or run a driver open
 * handler. Reopen the identified inode for reading rather than reopening its name.
 */
static ArgRegistryReason open_file(Discovery *discovery, const char *name,
                                   bool managed, File *out)
{
    int fd = open_location(discovery, name, managed);
    if (fd < 0) {
        int error = errno;
        if (error == ENOENT && !managed) {
            int link_fd = open(name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
            struct stat link;
            bool dangling = link_fd >= 0 && fstat(link_fd, &link) == 0 &&
                            S_ISLNK(link.st_mode);
            if (link_fd >= 0)
                close(link_fd);
            else
                note_resource(discovery, errno);
            if (dangling)
                return ARG_REGISTRY_BROKEN_LINK;
        }
        return path_error(discovery, error);
    }

    ArgRegistryReason reason = ARG_REGISTRY_INSPECTION_FAILED;
    struct stat info;
    char pinned[32], resolved[PATH_MAX];
    fd_path(fd, pinned);
    if (fstat(fd, &info) < 0)
        reason = path_error(discovery, errno);
    else if (!S_ISREG(info.st_mode))
        reason = ARG_REGISTRY_FILE_TYPE;
    else {
        ssize_t length = readlink(pinned, resolved, sizeof(resolved) - 1);
        if (length < 0)
            reason = path_error(discovery, errno);
        else if (length < (ssize_t)sizeof(resolved) - 1) {
            resolved[length] = '\0';
            const char *canonical = resolved;
            if (!path_matches(discovery, name, managed, &info) ||
                !path_matches(discovery, canonical, managed, &info)) {
                reason = ARG_REGISTRY_REPLACED;
            } else {
                int read_fd = open(pinned, O_RDONLY | O_CLOEXEC | O_NOCTTY);
                if (read_fd < 0)
                    reason = path_error(discovery, errno);
                else if (!fd_matches(read_fd, &info)) {
                    close(read_fd);
                    reason = ARG_REGISTRY_REPLACED;
                } else {
                    char *path = copy_string(discovery, canonical);
                    char *entry = path ? copy_string(discovery, name) : NULL;
                    if (entry) {
                        out->path = path;
                        out->name = entry;
                        out->fd = read_fd;
                        out->stat = info;
                        reason = ARG_REGISTRY_REASON_NONE;
                    } else {
                        free(path);
                        close(read_fd);
                    }
                }
            }
        }
    }
    close(fd);
    return reason;
}

static ssize_t read_at(int fd, void *buffer, size_t length, off_t offset)
{
    ssize_t n;
    do {
        n = pread(fd, buffer, length, offset);
    } while (n < 0 && errno == EINTR);
    return n;
}

static ArgRegistryReason file_class(Discovery *discovery, const File *file,
                                    unsigned char ident[EI_NIDENT])
{
    ssize_t n = read_at(file->fd, ident, EI_NIDENT, 0);
    if (n < 0)
        return path_error(discovery, errno);
    if (n >= 2 && ident[0] == 'M' && ident[1] == 'Z') {
        unsigned char offset[4], signature[4];
        if (read_at(file->fd, offset, sizeof(offset), 0x3c) == sizeof(offset)) {
            uint32_t pe = (uint32_t)offset[0] | ((uint32_t)offset[1] << 8) |
                          ((uint32_t)offset[2] << 16) | ((uint32_t)offset[3] << 24);
            if (pe >= 64 && read_at(file->fd, signature, sizeof(signature), pe) ==
                            sizeof(signature) && !memcmp(signature, "PE\0\0", 4))
                return ARG_REGISTRY_WINDOWS_EXE;
        }
        return ARG_REGISTRY_FORMAT;
    }
    if (n >= SELFMAG && memcmp(ident, ELFMAG, SELFMAG) == 0)
        return ARG_REGISTRY_REASON_NONE;
    return ARG_REGISTRY_FORMAT;
}

static ArgRegistryReason inspect_elf(Discovery *discovery, const File *file,
                                     ElfInfo *elf)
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
    if (read_at(file->fd, &header, sizeof(header), 0) != sizeof(header) ||
        header.e_ehsize != sizeof(header) || header.e_version != EV_CURRENT)
        return ARG_REGISTRY_FORMAT;
    if (HOST_MACHINE == EM_NONE || header.e_machine != HOST_MACHINE)
        return ARG_REGISTRY_ARCHITECTURE;
    uint64_t size = file->stat.st_size;
    if ((header.e_type != ET_EXEC && header.e_type != ET_DYN) ||
        header.e_entry == 0 || header.e_phentsize != sizeof(Elf64_Phdr) ||
        header.e_phnum == 0 || header.e_phnum > 1024 ||
        header.e_phoff < sizeof(header) || header.e_phoff > size ||
        (uint64_t)header.e_phnum * sizeof(Elf64_Phdr) > size - header.e_phoff)
        return ARG_REGISTRY_FORMAT;

    bool entry_executable = false;
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr segment;
        off_t offset = (off_t)(header.e_phoff + i * sizeof(segment));
        if (read_at(file->fd, &segment, sizeof(segment), offset) != sizeof(segment) ||
            segment.p_offset > size || segment.p_filesz > size - segment.p_offset)
            return ARG_REGISTRY_FORMAT;
        if (segment.p_type == PT_LOAD && (segment.p_flags & PF_X) &&
            segment.p_memsz >= segment.p_filesz && header.e_entry >= segment.p_vaddr &&
            header.e_entry - segment.p_vaddr < segment.p_filesz)
            entry_executable = true;
        if (segment.p_type == PT_INTERP) {
            if (elf->interpreter[0] || segment.p_filesz < 2 ||
                segment.p_filesz > sizeof(elf->interpreter) ||
                read_at(file->fd, elf->interpreter, segment.p_filesz,
                        segment.p_offset) != (ssize_t)segment.p_filesz ||
                elf->interpreter[0] != '/' ||
                memchr(elf->interpreter, '\0', segment.p_filesz) !=
                elf->interpreter + segment.p_filesz - 1)
                return ARG_REGISTRY_FORMAT;
        }
    }
    return entry_executable ? ARG_REGISTRY_REASON_NONE : ARG_REGISTRY_FORMAT;
}

static ArgRegistryReason executable_access(Discovery *discovery, const File *file)
{
    if (syscall(SYS_faccessat2, file->fd, "", X_OK, AT_EACCESS | AT_EMPTY_PATH) < 0)
        return path_error(discovery, errno);
    return ARG_REGISTRY_REASON_NONE;
}

static char *read_bounded(Discovery *discovery, const File *file, off_t limit)
{
    if (file->stat.st_size < 0 || file->stat.st_size > limit)
        return NULL;
    size_t size = (size_t)file->stat.st_size;
    char *text = malloc(size + 1);
    if (!text) {
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        return NULL;
    }
    size_t offset = 0;
    while (offset < size) {
        ssize_t n = read_at(file->fd, text + offset, size - offset, (off_t)offset);
        if (n <= 0) {
            if (n < 0)
                note_resource(discovery, errno);
            free(text);
            return NULL;
        }
        offset += (size_t)n;
    }
    if (memchr(text, '\0', size) || !fd_matches(file->fd, &file->stat)) {
        free(text);
        return NULL;
    }
    text[size] = '\0';
    return text;
}

static char *read_text(Discovery *discovery, const File *file)
{
    return read_bounded(discovery, file, TEXT_LIMIT);
}

static struct json_object *read_json(Discovery *discovery, const char *directory,
                                    const char *name, bool managed)
{
    char *path = join_path(discovery, directory, name);
    File file = {.fd = -1};
    char *text = NULL;
    if (path && !open_file(discovery, path, managed, &file))
        text = read_text(discovery, &file);
    struct json_object *object = NULL;
    if (text) {
        struct json_tokener *tokener = json_tokener_new();
        if (!tokener)
            discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        else {
            json_tokener_set_flags(tokener, JSON_TOKENER_STRICT);
            object = json_tokener_parse_ex(tokener, text, strlen(text) + 1);
            if (json_tokener_get_error(tokener) != json_tokener_success) {
                json_object_put(object);
                object = NULL;
            }
            json_tokener_free(tokener);
        }
    }
    free(text);
    close_file(&file);
    free(path);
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

static bool has_file(Discovery *discovery, const char *directory,
                     const char *name, bool managed)
{
    char *path = join_path(discovery, directory, name);
    File file = {.fd = -1};
    bool found = path && !open_file(discovery, path, managed, &file) &&
                 file.stat.st_size > 0;
    close_file(&file);
    free(path);
    return found;
}

/* Look for independent product strings without mapping or executing the inode.
 * Keep overlap between chunks and bound work on unexpected very large files.
 */
static bool binary_identity(Discovery *discovery, const File *file,
                            const char *first, const char *second)
{
    enum { CHUNK = 32768, OVERLAP = 64, LIMIT = 256 * 1024 * 1024 };
    unsigned char data[CHUNK + OVERLAP];
    size_t overlap = 0;
    bool seen_first = false, seen_second = false;
    for (off_t offset = 0; offset < file->stat.st_size && offset < LIMIT;) {
        ssize_t n = read_at(file->fd, data + overlap, CHUNK, offset);
        if (n <= 0) {
            if (n < 0)
                note_resource(discovery, errno);
            break;
        }
        size_t length = overlap + (size_t)n;
        seen_first |= memmem(data, length, first, strlen(first)) != NULL;
        seen_second |= memmem(data, length, second, strlen(second)) != NULL;
        if (seen_first && seen_second)
            return true;
        overlap = length < OVERLAP ? length : OVERLAP;
        memmove(data, data + length - overlap, overlap);
        offset += n;
    }
    return false;
}

/* Electron's fuse wire is part of the mapped image. Require its schema and
 * runtime marker there so an unrelated ELF with appended text is rejected. */
static bool vscode_desktop_binary(Discovery *discovery, const File *file)
{
    static const char sentinel[] = "dL7pKGdnNz796PbbjQWNKmHXBZaB9tsX";
    static const char runtime[] = "ELECTRON_RUN_AS_NODE";
    enum { CHUNK = 32768, OVERLAP = 512, LIMIT = 512 * 1024 * 1024 };
    Elf64_Ehdr header;
    if (read_at(file->fd, &header, sizeof(header), 0) != sizeof(header) ||
        header.e_phnum > 1024)
        return false;
    bool fuse = false, node = false;
    size_t budget = LIMIT;
    for (unsigned i = 0; i < header.e_phnum && budget; ++i) {
        Elf64_Phdr segment;
        uint64_t size = (uint64_t)file->stat.st_size;
        uint64_t offset = header.e_phoff + i * sizeof(segment);
        if (offset > size || size - offset < sizeof(segment) ||
            read_at(file->fd, &segment, sizeof(segment), (off_t)offset) != sizeof(segment) ||
            segment.p_offset > size || segment.p_filesz > size - segment.p_offset)
            return false;
        if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_R))
            continue;
        unsigned char bytes[CHUNK + OVERLAP];
        size_t overlap = 0;
        for (uint64_t pos = 0; pos < segment.p_filesz && budget;) {
            uint64_t left = segment.p_filesz - pos;
            size_t length = left < CHUNK ? (size_t)left : CHUNK;
            if (length > budget)
                length = budget;
            ssize_t count = read_at(file->fd, bytes + overlap, length,
                                    (off_t)(segment.p_offset + pos));
            if (count <= 0) {
                if (count < 0)
                    note_resource(discovery, errno);
                return false;
            }
            length = (size_t)count + overlap;
            node |= memmem(bytes, length, runtime, sizeof(runtime)) != NULL;
            for (size_t at = 0; !fuse && at < length;) {
                const unsigned char *match =
                    memmem(bytes + at, length - at, sentinel, sizeof(sentinel) - 1);
                if (!match)
                    break;
                at = (size_t)(match - bytes) + sizeof(sentinel) - 1;
                if (length - at < 2)
                    break;
                unsigned count_fuses = bytes[at + 1];
                if (bytes[at] != 1 || !count_fuses || length - at - 2 < count_fuses)
                    continue;
                fuse = true;
                for (unsigned n = 0; n < count_fuses; ++n) {
                    unsigned char state = bytes[at + 2 + n];
                    if (state != '0' && state != '1' && state != 'r')
                        fuse = false;
                }
            }
            if (fuse && node)
                return true;
            pos += (size_t)count;
            budget -= (size_t)count;
            overlap = length < OVERLAP ? length : OVERLAP;
            memmove(bytes, bytes + length - overlap, overlap);
        }
    }
    return false;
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
    return reason == ARG_REGISTRY_INSPECTION_FAILED ||
           reason == ARG_REGISTRY_REPLACED ? ARG_CHECK_UNKNOWN :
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
                          reason == ARG_REGISTRY_INSPECTION_FAILED ||
                          reason == ARG_REGISTRY_REPLACED ? ARG_CHECK_UNKNOWN :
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

static bool codex_identity(Discovery *discovery, const File *file)
{
    return binary_identity(discovery, file, "CODEX_HOME", "codex-cli") ||
           binary_identity(discovery, file, "CODEX_HOME", "codex_core");
}

static bool claude_identity(Discovery *discovery, const File *file)
{
    return binary_identity(discovery, file, "Claude Code", "CLAUDE_CODE") ||
           binary_identity(discovery, file, "Claude Code", "@anthropic-ai/claude-code");
}

static char *chrome_version(Discovery *discovery, const char *target)
{
    File file = {.fd = -1};
    if (open_file(discovery, "/var/lib/dpkg/info/google-chrome-stable.list", false, &file))
        return NULL;
    char *entries = read_text(discovery, &file);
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
    char *status = read_bounded(discovery, &file, 16 * 1024 * 1024);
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

static char *native_agent_version(Discovery *discovery, int index, const File *file)
{
    if (index == CLAUDE) {
        if (strstr(file->path, "/claude/versions/"))
            return version_prefix(discovery, base_name(file->path), '\0');
        if (strstr(file->path, "/node_modules/")) {
            char *bin = parent_path(discovery, file->path);
            char *root = bin && !strcmp(base_name(bin), "bin") ?
                         parent_path(discovery, bin) : bin;
            struct json_object *package = root ?
                read_json(discovery, root, "package.json", false) : NULL;
            const char *name = json_string(package, "name");
            char *version = name && (strcmp(name, "@anthropic-ai/claude-code") == 0 ||
                                     strstr(name, "@anthropic-ai/claude-code-linux-") == name) ?
                            version_prefix(discovery, json_string(package, "version"), '\0') : NULL;
            json_object_put(package);
            if (root != bin)
                free(root);
            free(bin);
            return version;
        }
    } else if (strstr(file->path, "/packages/standalone/releases/")) {
        char *bin = parent_path(discovery, file->path);
        char *root = bin && !strcmp(base_name(bin), "bin") ?
                     parent_path(discovery, bin) : bin;
        struct json_object *package = root ?
            read_json(discovery, root, "codex-package.json", false) : NULL;
        char *version = version_prefix(discovery, json_string(package, "version"), '\0');
        if (!version && root && ends_with(base_name(root), "-" CODEX_TRIPLE)) {
            char *release = copy_string(discovery, base_name(root));
            if (release) {
                release[strlen(release) - sizeof(CODEX_TRIPLE)] = '\0';
                version = version_prefix(discovery, release, '\0');
                free(release);
            }
        }
        json_object_put(package);
        if (root != bin)
            free(root);
        free(bin);
        return version;
    }
    return NULL;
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

static ArgRegistryReason npm_codex_target(Discovery *discovery, const char *package,
                                           const char *script, File *payload)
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
            struct json_object *metadata = read_json(discovery, platform, "package.json", false);
            platform_found = metadata != NULL;
            if (platform_found) {
                if (!json_equals(metadata, "name", platform_package) &&
                    !json_equals(metadata, "name", "@openai/codex")) {
                    reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
                } else {
                    const char *relative = strstr(script, "\"bin\"") ||
                                           strstr(script, "\"bin/codex\"") ?
                                           "vendor/" CODEX_TRIPLE "/bin/codex" :
                                           "vendor/" CODEX_TRIPLE "/codex/codex";
                    reason = open_relative(discovery, platform, relative, false, payload);
                }
            }
            json_object_put(metadata);
            free(platform);
            if (platform_found)
                break;
        }
        char *slash = strrchr(directory, '/');
        slash[slash == directory ? 1 : 0] = '\0';
    }
    free(directory);
    if (!platform_found && !discovery->scan->failure) {
        const char *relative = strstr(script, "\"bin\"") || strstr(script, "\"bin/codex\"") ?
                               "vendor/" CODEX_TRIPLE "/bin/codex" :
                               "vendor/" CODEX_TRIPLE "/codex/codex";
        reason = open_relative(discovery, package, relative, false, payload);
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
        !node_shebang(script) || !text_contains(script, "vendor", "process.platform") ||
        !text_contains(script, "child_process", "spawn("))
        return ARG_REGISTRY_UNVERIFIED_PRODUCT;

    char *bin = parent_path(discovery, entry->path);
    char *package = bin ? parent_path(discovery, bin) : NULL;
    struct json_object *metadata = package ?
        read_json(discovery, package, "package.json", false) : NULL;
    struct json_object *bin_map = NULL;
    bool has_bin = metadata && json_object_object_get_ex(metadata, "bin", &bin_map) &&
                   (json_equals(bin_map, "codex", "bin/codex.js") ||
                    json_equals(bin_map, "codex", "./bin/codex.js"));
    ArgRegistryReason reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
    if (has_bin && json_equals(metadata, "name", "@openai/codex")) {
        *identified = true;
        reason = npm_codex_target(discovery, package, script, payload);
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
        if (managed || !ends_with(entry->path, "/bin/code") ||
            !text_contains(script, "ELECTRON_RUN_AS_NODE", "resources/app/out/cli.js")) {
            free(directory);
            return ARG_REGISTRY_UNVERIFIED_PRODUCT;
        }
        char *root = parent_path(discovery, directory);
        free(directory);
        directory = root;
    }
    struct json_object *product = directory ?
        read_json(discovery, directory, "resources/app/product.json", managed) : NULL;
    static const char desktop_name[] = "Visual Studio Code";
    struct json_object *long_name;
    /* Legacy metadata used the full name in nameShort and omitted nameLong. */
    bool official = !strcmp(base_name(entry->path), "code") &&
                    json_equals(product, "applicationName", "code") &&
                    (json_equals(product, "nameLong", desktop_name) ||
                     (!json_object_object_get_ex(product, "nameLong", &long_name) &&
                      json_equals(product, "nameShort", desktop_name)));
    ArgRegistryReason reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
    if (official) {
        *identified = true;
        if (has_file(discovery, directory, "resources/app/out/cli.js", managed)) {
            reason = script ? open_relative(discovery, directory, "code", managed, payload) :
                              ARG_REGISTRY_REASON_NONE;
            struct json_object *package = read_json(discovery, directory,
                                                    "resources/app/package.json", managed);
            if (!reason)
                selection->version = version_prefix(discovery,
                                      json_string(package, "version"), '\0');
            json_object_put(package);
        }
    }
    json_object_put(product);
    free(directory);
    return reason;
}

static const char *next_shell_line(const char **script, size_t *length)
{
    while (**script) {
        const char *start = *script;
        const char *end = strchr(start, '\n');
        if (!end)
            end = start + strlen(start);
        *script = *end ? end + 1 : end;
        while (start < end && (*start == ' ' || *start == '\t'))
            ++start;
        if (start != end && *start != '#') {
            *length = (size_t)(end - start);
            return start;
        }
    }
    *length = 0;
    return NULL;
}

static bool shell_line(const char **script, const char *expected)
{
    size_t size;
    const char *line = next_shell_line(script, &size);
    return line && size == strlen(expected) && memcmp(line, expected, size) == 0;
}

/* Check the complete command sequence. The supported wrappers derive HERE
 * from the resolved wrapper name and end with an unconditional sibling exec.
 */
static bool chrome_wrapper(const char *script, bool legacy)
{
    static const char shebang[] = "#!/bin/bash\n";
    if (strncmp(script, shebang, sizeof(shebang) - 1) != 0)
        return false;
    script += sizeof(shebang) - 1;
    if (!legacy &&
        (!shell_line(&script, "unset chrome_posixly_correct") ||
         !shell_line(&script, "if [[ \"$(declare -p POSIXLY_CORRECT 2>/dev/null)\" == \"declare -x \"* ]]; then") ||
         !shell_line(&script, "chrome_posixly_correct=\"$POSIXLY_CORRECT\"") ||
         !shell_line(&script, "fi") || !shell_line(&script, "set +o posix")))
        return false;

    if (!shell_line(&script, "export CHROME_WRAPPER=\"`readlink -f \"$0\"`\"") ||
        !shell_line(&script, "HERE=\"`dirname \"$CHROME_WRAPPER\"`\"") ||
        !shell_line(&script, "xdg_app_dir=\"${XDG_DATA_HOME:-$HOME/.local/share/applications}\"") ||
        !shell_line(&script, "mkdir -p \"$xdg_app_dir\"") ||
        !shell_line(&script, "[ -f \"$xdg_app_dir/mimeapps.list\" ] || touch \"$xdg_app_dir/mimeapps.list\""))
        return false;

    const char *channel = script;
    if (!shell_line(&script, "export CHROME_VERSION_EXTRA=\"stable\"")) {
        script = channel;
        if (!shell_line(&script, "export CHROME_VERSION_EXTRA=\"beta\"")) {
            script = channel;
            if (!shell_line(&script, "export CHROME_VERSION_EXTRA=\"unstable\""))
                return false;
        }
    }
    if (!shell_line(&script, "export GNOME_DISABLE_CRASH_DIALOG=SET_BY_GOOGLE_CHROME") ||
        !shell_line(&script, "exec < /dev/null") ||
        !shell_line(&script, "exec > >(exec cat)") ||
        !shell_line(&script, "exec 2> >(exec cat >&2)"))
        return false;
    if (!legacy &&
        (!shell_line(&script, "if [ -v chrome_posixly_correct ]; then") ||
         !shell_line(&script, "export POSIXLY_CORRECT=\"$chrome_posixly_correct\"") ||
         !shell_line(&script, "fi")))
        return false;
    size_t remaining;
    return shell_line(&script, legacy ? "exec -a \"$0\" \"$HERE/chrome\" \"$@\"" :
                                       "exec \"$HERE/chrome\" \"$@\"") &&
           !next_shell_line(&script, &remaining);
}

static ArgRegistryReason inspect_chrome(Discovery *discovery, const File *entry,
                                        const char *script, File *payload,
                                        bool *identified)
{
    if (script && !chrome_wrapper(script, true) && !chrome_wrapper(script, false))
        return ARG_REGISTRY_UNVERIFIED_PRODUCT;
    if (!script && strcmp(base_name(entry->path), "chrome"))
        return ARG_REGISTRY_UNVERIFIED_PRODUCT;

    char *directory = parent_path(discovery, entry->path);
    ArgRegistryReason reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
    if (directory && has_file(discovery, directory, "icudtl.dat", false) &&
        has_file(discovery, directory, "resources.pak", false)) {
        reason = script ? open_relative(discovery, directory, "chrome", false, payload) :
                          ARG_REGISTRY_REASON_NONE;
        if (!reason && !binary_identity(discovery, script ? payload : entry,
                                        "Google Chrome", "google-chrome"))
            reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
        *identified = !reason;
    }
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
    *selection = (Selection){0};
}

static ArgRegistryReason inspect_candidate(Discovery *discovery, int index,
                                            const char *name, bool managed,
                                            Selection *selection, bool *identified)
{
    File entry = {.fd = -1}, payload = {.fd = -1};
    char *script = NULL;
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
        script = read_text(discovery, &entry);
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
        /* Parse before looking for product strings in an arbitrary ELF. */
        reason = inspect_elf(discovery, &entry, &elf);
        if (reason) {
            if (index == VSCODE)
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
        *identified = codex_identity(discovery, &entry);
        if (*identified)
            selection->version = native_agent_version(discovery, index, &entry);
        reason = *identified ? ARG_REGISTRY_REASON_NONE : ARG_REGISTRY_UNVERIFIED_PRODUCT;
        break;
    case CLAUDE:
        *identified = native && claude_identity(discovery, &entry);
        if (*identified)
            selection->version = native_agent_version(discovery, index, &entry);
        reason = *identified ? ARG_REGISTRY_REASON_NONE : ARG_REGISTRY_UNVERIFIED_PRODUCT;
        break;
    }
    if (reason)
        goto done;

    File *target = payload.fd >= 0 ? &payload : &entry;
    if (payload.fd >= 0) {
        reason = inspect_elf(discovery, target, &elf);
        if (reason)
            goto done;
        if (index == CODEX && !codex_identity(discovery, target)) {
            reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
            goto done;
        }
    }
    /* Code's Linux Desktop build ships Electron. Its fuse wire and runtime
     * marker are independent of the adjacent product and CLI resources. */
    if (index == VSCODE && !vscode_desktop_binary(discovery, target)) {
        *identified = false;
        reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
        goto done;
    }
    reason = executable_access(discovery, &entry);
    if (!reason && target != &entry)
        reason = executable_access(discovery, target);
    if (reason)
        goto done;

    selection->interpreter = interpreter_state(discovery, &elf);
    if (script && index == CHROME)
        selection->interpreter = require_both(selection->interpreter,
                                              fixed_shell(discovery, "/bin/bash"));
    if (selection->node)
        selection->interpreter = require_both(selection->interpreter,
                                             fixed_shell(discovery, "/usr/bin/env"));
    if (!path_matches(discovery, name, managed, &entry.stat) ||
        !path_matches(discovery, entry.path, managed, &entry.stat) ||
        !path_matches(discovery, target->name, managed, &target->stat) ||
        !path_matches(discovery, target->path, managed, &target->stat)) {
        reason = ARG_REGISTRY_REPLACED;
        goto done;
    }

    if (index == CHROME)
        selection->version = chrome_version(discovery, target->path);
    selection->path = copy_string(discovery, index == VSCODE ? target->path : entry.path);
    selection->target = copy_string(discovery, target->path);
    selection->entry_stat = entry.stat;
    selection->target_stat = target->stat;
    if (target != &entry)
        selection->payload_name = copy_string(discovery, target->name);
done:
    free(script);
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
        struct stat info;
        if (error == ENOENT && fstatat(discovery->root_fd, "vscode", &info,
                                       AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(info.st_mode))
            return ARG_REGISTRY_BROKEN_LINK;
        return path_error(discovery, error);
    }

    struct stat link;
    if (fstatat(vscode, "current", &link, AT_SYMLINK_NOFOLLOW) < 0) {
        int error = errno;
        close(vscode);
        return path_error(discovery, error);
    }
    close(vscode);
    if (!S_ISLNK(link.st_mode))
        return ARG_REGISTRY_FILE_TYPE;

    int current = open_beneath(discovery->root_fd, "vscode/current", O_PATH | O_DIRECTORY);
    if (current < 0)
        return errno == ENOENT ? ARG_REGISTRY_BROKEN_LINK : path_error(discovery, errno);

    struct stat entry;
    bool is_link = fstatat(current, "code", &entry, AT_SYMLINK_NOFOLLOW) == 0 &&
                   S_ISLNK(entry.st_mode);
    close(current);
    if (is_link) {
        int fd = open_beneath(discovery->root_fd, managed_entry, O_PATH);
        if (fd < 0)
            return errno == ENOENT ? ARG_REGISTRY_BROKEN_LINK : path_error(discovery, errno);
        close(fd);
    }
    return ARG_REGISTRY_REASON_NONE;
}

static bool root_matches(Discovery *discovery, const ArgStateIo *io)
{
    char *current_path = NULL;
    int fd = -1;
    errno = 0;
    if (arg_state_apps_root(io, &current_path, &fd) != ARG_OK) {
        note_resource(discovery, errno);
        return false;
    }
    struct stat first, second;
    bool same = fstat(fd, &first) == 0 && fstat(discovery->root_fd, &second) == 0 &&
                same_directory(&first, &second) &&
                strcmp(current_path, discovery->root_path) == 0;
    close(fd);
    free(current_path);
    return same;
}

static char *path_directory(Discovery *discovery, const char *part, size_t length)
{
    if (!length)
        return copy_string(discovery, discovery->scan->cwd);
    char *name = strndup(part, length);
    if (!name) {
        discovery->scan->failure = ARG_REGISTRY_RESOURCES;
        return NULL;
    }
    if (name[0] == '/')
        return name;
    char *absolute = join_path(discovery, discovery->scan->cwd, name);
    free(name);
    return absolute;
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
    Selection selection;
} Search;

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
    search->identified |= identified && !foreign_candidate(reason);
    search->incomplete |= !foreign_candidate(reason) && !identified;
    if (!program->reason) {
        program->reason = reason;
    }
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
        if (found)
            return;
    }

    const ProgramSpec *spec = &catalog[index];
    const char *value = discovery->scan->environment[ENV_PATH];
    while (value && !discovery->scan->failure) {
        const char *end = strchr(value, ':');
        size_t length = end ? (size_t)(end - value) : strlen(value);
        char *dir = path_directory(discovery, value, length);
        if (!dir)
            return;
        bool found = false;
        for (size_t i = 0; spec->names[i] && !discovery->scan->failure; ++i) {
            char *path = join_path(discovery, dir, spec->names[i]);
            found = path && try_candidate(discovery, program, index, path,
                                          ARG_REGISTRY_SOURCE_PATH, search);
            free(path);
            if (found)
                break;
        }
        free(dir);
        if (found)
            return;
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
        if (found)
            return;
    }
}

static bool selection_matches(Discovery *discovery, int index, const Search *search)
{
    const Selection *selection = &search->selection;
    const ArgRegistryProgram *program = &discovery->scan->data->programs[index];
    bool managed = program->source == ARG_REGISTRY_SOURCE_MANAGED;
    const char *name = program->candidates[program->candidate_count - 1].path;
    const struct stat *launch = index == VSCODE ? &selection->target_stat :
                                                   &selection->entry_stat;
    discovery->external_desktop = index == VSCODE && !managed;
    bool matches = (!managed || check_current_link(discovery) == ARG_REGISTRY_REASON_NONE) &&
           path_matches(discovery, name, managed, &selection->entry_stat) &&
           path_matches(discovery, selection->path, managed, launch) &&
           path_matches(discovery, selection->target, managed, &selection->target_stat) &&
           (!selection->payload_name ||
            path_matches(discovery, selection->payload_name, managed, &selection->target_stat));
    discovery->external_desktop = false;
    return matches;
}

static void discard_replaced(Discovery *discovery, int index, Search *search)
{
    ArgRegistryProgram *program = &discovery->scan->data->programs[index];
    ArgRegistryCandidate *candidates = (ArgRegistryCandidate *)program->candidates;
    candidates[program->candidate_count - 1].reason = ARG_REGISTRY_REPLACED;
    program->source = ARG_REGISTRY_SOURCE_NONE;
    if (!program->reason)
        program->reason = ARG_REGISTRY_REPLACED;
    search->incomplete = true;
    free_selection(&search->selection);
}

static ArgCheckState command_state(Discovery *discovery, const char *name, bool node,
                                    const char *fixed_path, ArgProgramPresence *presence)
{
    const char *part = discovery->scan->environment[ENV_PATH];
    bool tried_fixed = false;
    bool unknown = false;
    bool identified = false;
    bool incomplete = false;
    while (!discovery->scan->failure) {
        const char *end = part ? strchr(part, ':') : NULL;
        char *path;
        if (part) {
            char *dir = path_directory(discovery, part,
                                       end ? (size_t)(end - part) : strlen(part));
            path = dir ? join_path(discovery, dir, name) : NULL;
            free(dir);
        } else if (!tried_fixed && fixed_path) {
            path = copy_string(discovery, fixed_path);
            tried_fixed = true;
        } else {
            break;
        }
        if (!path)
            break;
        part = end ? end + 1 : NULL;

        File file = {.fd = -1};
        ArgRegistryReason reason = open_file(discovery, path, false, &file);
        free(path);
        incomplete |= reason != ARG_REGISTRY_REASON_NONE && reason != ARG_REGISTRY_NOT_FOUND;
        if (!reason && presence) {
            if (binary_identity(discovery, &file, "XTerm", "xterm"))
                identified = true;
            else
                reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
        }
        ElfInfo elf = {0};
        if (!reason)
            reason = executable_access(discovery, &file);
        bool runnable_name = !reason;
        if (!reason)
            reason = inspect_elf(discovery, &file, &elf);
        if (!reason && node &&
            !binary_identity(discovery, &file, "libnode.so", "_ZN4node5Start") &&
            !binary_identity(discovery, &file, "NODE_OPTIONS", "node::"))
            reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
        if (!reason && !node && !presence &&
            !binary_identity(discovery, &file, "org.freedesktop.systemd1", "systemd-run"))
            reason = ARG_REGISTRY_UNVERIFIED_PRODUCT;
        ArgCheckState loader = !reason ? interpreter_state(discovery, &elf) : ARG_CHECK_FAILED;
        close_file(&file);
        if (loader == ARG_CHECK_PASSED) {
            if (presence)
                *presence = ARG_PROGRAM_PRESENT;
            return loader;
        }
        if (node && runnable_name)
            return reason == ARG_REGISTRY_UNVERIFIED_PRODUCT ||
                   reason == ARG_REGISTRY_INSPECTION_FAILED ? ARG_CHECK_UNKNOWN : loader;
        unknown |= loader == ARG_CHECK_UNKNOWN || reason == ARG_REGISTRY_REPLACED ||
                   reason == ARG_REGISTRY_INSPECTION_FAILED ||
                   reason == ARG_REGISTRY_UNVERIFIED_PRODUCT;
    }
    if (presence)
        *presence = identified ? ARG_PROGRAM_PRESENT :
                    unknown || incomplete ? ARG_PROGRAM_PRESENCE_UNKNOWN : ARG_PROGRAM_ABSENT;
    return unknown ? ARG_CHECK_UNKNOWN : ARG_CHECK_FAILED;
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
    int input = above_stdio(open("/dev/null", O_RDONLY | O_CLOEXEC));
    int executable = fcntl(program, F_DUPFD_CLOEXEC, 3);
    ProbeResult result = PROBE_UNKNOWN;
    if (input < 0 || executable < 0 || pipe2(pipes, O_CLOEXEC) < 0) {
        note_resource(discovery, errno);
        goto close_fds;
    }
    pipes[0] = above_stdio(pipes[0]);
    pipes[1] = above_stdio(pipes[1]);
    if (pipes[0] < 0 || pipes[1] < 0 ||
        fcntl(pipes[0], F_SETFL, O_NONBLOCK) < 0) {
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
        else if (n < 0 && errno != EAGAIN && errno != EINTR)
            break;
        else if (n > 0) {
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

static ArgCheckState gui_state(Discovery *discovery, bool wayland)
{
    char **saved = discovery->scan->environment;
    const char *display = saved[wayland ? ENV_WAYLAND : ENV_DISPLAY];
    if (wayland && (!display || !*display) && saved[ENV_RUNTIME] &&
        saved[ENV_RUNTIME][0] == '/') {
        char *socket = join_path(discovery, saved[ENV_RUNTIME], "wayland-0");
        struct stat info;
        if (socket) {
            int result = stat(socket, &info);
            if (result == 0 && S_ISSOCK(info.st_mode))
                display = "wayland-0";
            else if (result < 0 && errno != ENOENT && errno != ENOTDIR) {
                note_resource(discovery, errno);
                free(socket);
                return ARG_CHECK_UNKNOWN;
            }
        }
        free(socket);
    }
    if (!display || !*display)
        return ARG_CHECK_FAILED;
    if (wayland && display[0] != '/' && (!saved[ENV_RUNTIME] || saved[ENV_RUNTIME][0] != '/'))
        return ARG_CHECK_UNKNOWN;

    const char *path = wayland ? "/usr/bin/wayland-info" : "/usr/bin/xdpyinfo";
    File helper = {.fd = -1};
    ArgRegistryReason reason = open_file(discovery, path, false, &helper);
    ElfInfo elf = {0};
    if (reason || helper.stat.st_uid != 0 || (helper.stat.st_mode & 0022) ||
        inspect_elf(discovery, &helper, &elf) || executable_access(discovery, &helper) ||
        interpreter_state(discovery, &elf) != ARG_CHECK_PASSED) {
        close_file(&helper);
        return ARG_CHECK_UNKNOWN;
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
    return result == PROBE_SUCCESS ? ARG_CHECK_PASSED :
           result == PROBE_REJECTED ? ARG_CHECK_FAILED : ARG_CHECK_UNKNOWN;
}

typedef struct {
    ArgCheckState xterm;
    ArgProgramPresence xterm_presence;
    ArgCheckState systemd_run;
    ArgCheckState manager;
    ArgCheckState x11;
    ArgCheckState wayland;
    ArgCheckState node;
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

static void finish_program(RegistryData *data, int index, Search *search,
                           const Runtime *runtime)
{
    ArgRegistryProgram *program = &data->programs[index];
    Selection *selection = &search->selection;
    bool agent = catalog[index].group == ARG_GROUP_AGENT;
    add_dependency(data, index, ARG_REGISTRY_SYSTEMD_RUN, runtime->systemd_run, false);
    add_dependency(data, index, ARG_REGISTRY_USER_MANAGER, runtime->manager, false);
    add_dependency(data, index, ARG_REGISTRY_X11, runtime->x11, true);
    if (agent) {
        add_dependency(data, index, ARG_REGISTRY_XTERM, runtime->xterm, false);
        ArgRegistryDependency *xterm =
            &data->dependencies[index][program->dependency_count - 1];
        xterm->presence = runtime->xterm_presence;
        if (xterm->presence == ARG_PROGRAM_ABSENT)
            xterm->reason = ARG_REGISTRY_NOT_FOUND;
    } else {
        add_dependency(data, index, ARG_REGISTRY_WAYLAND, runtime->wayland, true);
    }

    if (selection->path) {
        program->path = selection->path;
        program->target = selection->target;
        program->version = selection->version;
        program->view.presence = ARG_PROGRAM_PRESENT;
        program->view.executable = ARG_CHECK_PASSED;
        free(selection->payload_name);
        *selection = (Selection){.node = selection->node,
                                 .interpreter = selection->interpreter};

        add_dependency(data, index, ARG_REGISTRY_INTERPRETER, selection->interpreter, false);
        ArgCheckState requirements = require_both(runtime->systemd_run, runtime->manager);
        requirements = require_both(requirements, selection->interpreter);
        if (selection->node) {
            add_dependency(data, index, ARG_REGISTRY_NODE, runtime->node, false);
            requirements = require_both(requirements, runtime->node);
        }
        if (agent)
            requirements = require_both(requirements, runtime->xterm);

        ArgCheckState gui = runtime->x11;
        if (!agent) {
            if (gui == ARG_CHECK_PASSED || runtime->wayland == ARG_CHECK_PASSED)
                gui = ARG_CHECK_PASSED;
            else
                gui = gui == ARG_CHECK_FAILED && runtime->wayland == ARG_CHECK_FAILED ?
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
            program->view.executable = program->reason == ARG_REGISTRY_INSPECTION_FAILED ||
                                       program->reason == ARG_REGISTRY_REPLACED ?
                                       ARG_CHECK_UNKNOWN : ARG_CHECK_FAILED;
        } else {
            program->reason = ARG_REGISTRY_NOT_FOUND;
        }
    }
    program->view.issue = public_issue(program->reason);
    program->view.detail = arg_registry_reason_text(program->reason);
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
    free(scan->cwd);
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
    for (size_t i = 0; i < ENV_COUNT; ++i) {
        const char *value = getenv(environment_names[i]);
        if (value && !(scan->environment[i] = strdup(value)))
            return false;
    }
    scan->cwd = getcwd(NULL, 0);
    if (!scan->cwd)
        return false;
    return true;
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
    if (fstat(discovery.root_fd, &discovery.root_stat) < 0) {
        close(discovery.root_fd);
        free(discovery.root_path);
        scan->failure = ARG_REGISTRY_ROOT_FAILED;
        return ARG_FAILED;
    }

    Search search[PROGRAM_COUNT] = {0};
    for (int i = 0; i < PROGRAM_COUNT && !scan->failure; ++i)
        find_program(&discovery, i, &search[i]);
    if (!scan->failure) {
        Runtime runtime = {0};
        runtime.xterm = command_state(&discovery, "xterm", false, "/usr/bin/xterm",
                                      &runtime.xterm_presence);
        runtime.systemd_run = command_state(&discovery, "systemd-run", false,
                                            "/usr/bin/systemd-run", NULL);
        if (!scan->failure)
            runtime.manager = manager_state(&discovery);
        if (!scan->failure)
            runtime.x11 = gui_state(&discovery, false);
        if (!scan->failure)
            runtime.wayland = gui_state(&discovery, true);
        /* Retry changed selections once. Any new launcher can change the Node
         * requirement. Check every surviving selection after that probe too. */
        for (unsigned pass = 0; pass < 2 && !scan->failure; ++pass) {
            runtime.node = search[CODEX].selection.node ?
                           command_state(&discovery, "node", true, NULL, NULL) :
                           ARG_CHECK_UNKNOWN;
            bool replaced[PROGRAM_COUNT] = {0};
            bool retry = false;
            for (int i = 0; i < PROGRAM_COUNT && !scan->failure; ++i) {
                if (search[i].selection.path &&
                    !selection_matches(&discovery, i, &search[i])) {
                    discard_replaced(&discovery, i, &search[i]);
                    replaced[i] = true;
                    retry = true;
                }
            }
            if (!retry || pass == 1)
                break;
            for (int i = 0; i < PROGRAM_COUNT && !scan->failure; ++i)
                if (replaced[i])
                    find_program(&discovery, i, &search[i]);
        }
        if (!scan->failure && !root_matches(&discovery, io) && !scan->failure)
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
