#define _GNU_SOURCE
#include "application_registry.h"

#include <assert.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

static bool fixture_mode;
static char root[PATH_MAX], home[PATH_MAX], first[PATH_MAX], second[PATH_MAX];
static char apps[PATH_MAX], sys[PATH_MAX], self[PATH_MAX];
static char swap_target[PATH_MAX], swap_from[PATH_MAX];
static struct stat probe_inode;
static bool fail_allocation;
static bool swap_during_manager;
static bool swap_during_node;
static int manager_error;
static bool manager_stalls;
static unsigned manager_waits;
static bool check_owner_io;
static bool deny_cwd_pin;
static unsigned owner_cwd_pins;
static sd_bus *const fixture_bus = (sd_bus *)(uintptr_t)1;
static sd_bus_message *const fixture_message = (sd_bus_message *)(uintptr_t)1;
static sd_bus_message_handler_t manager_handler;
static void *manager_userdata;

typedef enum { READ_ERRNO, READ_PARTIAL, READ_EOF, READ_TRUNCATE } ReadFault;
static struct {
    struct stat target;
    off_t offset;
    size_t size;
    unsigned remaining;
    unsigned hits;
    ReadFault action;
    int error;
    const char *truncate_path;
} read_fault;

static struct {
    struct stat target;
    const char *name;
    unsigned skip;
    unsigned remaining;
    unsigned seen;
    unsigned hits;
    int error;
    bool after_manager;
    bool manager_replied;
} stat_fault;

static void path(char buffer[PATH_MAX], const char *directory, const char *relative)
{
    int length = snprintf(buffer, PATH_MAX, "%s/%s", directory, relative);
    assert(length > 0 && length < PATH_MAX);
}

int __real_open(const char *name, int flags, ...);
int __wrap_open(const char *name, int flags, ...)
{
    if (check_owner_io) {
        assert(!strcmp(name, ".") && flags == (O_PATH | O_DIRECTORY | O_CLOEXEC));
        ++owner_cwd_pins;
        if (deny_cwd_pin) {
            errno = EACCES;
            return -1;
        }
    }
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode_t mode = va_arg(args, mode_t);
        va_end(args);
        return __real_open(name, flags, mode);
    }
    static const char *const redirected[] = {
        "/usr/local/bin/codex", "/usr/bin/codex", "/usr/local/bin/claude",
        "/usr/bin/claude", "/usr/bin/code", "/usr/bin/node", "/usr/share/code/bin/code",
        "/usr/share/code/code", "/usr/bin/google-chrome-stable",
        "/usr/bin/google-chrome", "/opt/google/chrome/google-chrome",
        "/opt/google/chrome/chrome", "/usr/bin/xterm", "/usr/bin/systemd-run",
        "/usr/bin/xdpyinfo", "/usr/bin/wayland-info",
        "/var/lib/dpkg/info/google-chrome-stable.list", "/var/lib/dpkg/status"
    };
    if (fixture_mode) {
        for (size_t i = 0; i < sizeof(redirected) / sizeof(*redirected); ++i) {
            if (!strcmp(name, redirected[i])) {
                char redirected_name[PATH_MAX];
                path(redirected_name, sys, name + 1);
                return __real_open(redirected_name, flags);
            }
        }
    }
    return __real_open(name, flags);
}

/* An optimized glibc build uses this entry point for two-argument open()
 * calls with variable flags. Keep those calls within the same fixture. */
int __wrap___open_2(const char *name, int flags)
{
    assert(!(flags & O_CREAT) && (flags & O_TMPFILE) != O_TMPFILE);
    return __wrap_open(name, flags);
}

char *__real_getcwd(char *buffer, size_t size);
char *__wrap_getcwd(char *buffer, size_t size)
{
    assert(!check_owner_io);
    return __real_getcwd(buffer, size);
}

int __real_openat(int directory, const char *name, int flags, ...);
int __wrap_openat(int directory, const char *name, int flags, ...)
{
    assert(!check_owner_io);
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode_t mode = va_arg(args, mode_t);
        va_end(args);
        return __real_openat(directory, name, flags, mode);
    }
    if (fixture_mode && directory >= 0 && !strcmp(name, "code")) {
        char proc[32], dirname[PATH_MAX], redirected[PATH_MAX];
        snprintf(proc, sizeof(proc), "/proc/self/fd/%d", directory);
        ssize_t size = readlink(proc, dirname, sizeof(dirname) - 1);
        if (size >= 0) {
            dirname[size] = '\0';
            if (!strcmp(dirname, "/usr/bin") || !strcmp(dirname, "/usr/share")) {
                path(redirected, sys, !strcmp(dirname, "/usr/bin") ?
                                      "usr/bin/code" : "usr/share/code");
                return __real_open(redirected, flags);
            }
        }
    }
    return __real_openat(directory, name, flags);
}

int __real_fstat(int fd, struct stat *info);

static void inject_stat(const char *target, const char *name, unsigned skip,
                        int error, unsigned count, bool after_manager)
{
    assert(stat(target, &stat_fault.target) == 0);
    stat_fault.name = name;
    stat_fault.skip = skip;
    stat_fault.remaining = count;
    stat_fault.seen = 0;
    stat_fault.hits = 0;
    stat_fault.error = error;
    stat_fault.after_manager = after_manager;
    stat_fault.manager_replied = false;
}

static bool stat_injected(const struct stat *info, const char *name)
{
    if (!stat_fault.remaining || (stat_fault.after_manager && !stat_fault.manager_replied) ||
        (name && !stat_fault.name) || (!name && stat_fault.name) ||
        (name && strcmp(name, stat_fault.name)) ||
        info->st_dev != stat_fault.target.st_dev || info->st_ino != stat_fault.target.st_ino)
        return false;
    if (++stat_fault.seen <= stat_fault.skip)
        return false;
    --stat_fault.remaining;
    ++stat_fault.hits;
    errno = stat_fault.error;
    return true;
}

static void finish_stat_fault(unsigned hits)
{
    assert(stat_fault.hits == hits);
    stat_fault.remaining = 0;
}

int __real_fstatat(int fd, const char *name, struct stat *info, int flags);
int __wrap_fstatat(int fd, const char *name, struct stat *info, int flags)
{
    assert(!check_owner_io);
    struct stat parent;
    if (stat_fault.remaining && stat_fault.name && fd != AT_FDCWD &&
        __real_fstat(fd, &parent) == 0 && stat_injected(&parent, name))
        return -1;
    return __real_fstatat(fd, name, info, flags);
}

ssize_t __real_pread(int fd, void *buffer, size_t size, off_t offset);
ssize_t __wrap_pread(int fd, void *buffer, size_t size, off_t offset)
{
    assert(!check_owner_io);
    struct stat info;
    if (!read_fault.remaining || offset != read_fault.offset ||
        (read_fault.size && size != read_fault.size) || __real_fstat(fd, &info) < 0 ||
        info.st_dev != read_fault.target.st_dev || info.st_ino != read_fault.target.st_ino)
        return __real_pread(fd, buffer, size, offset);

    --read_fault.remaining;
    ++read_fault.hits;
    switch (read_fault.action) {
    case READ_ERRNO:
        errno = read_fault.error;
        return -1;
    case READ_PARTIAL:
        assert(size > 1);
        return __real_pread(fd, buffer, size / 2, offset);
    case READ_EOF:
        return 0;
    case READ_TRUNCATE: {
        ssize_t count = __real_pread(fd, buffer, size, offset);
        assert(count == (ssize_t)size && truncate(read_fault.truncate_path, 0) == 0);
        return count;
    }
    }
    abort();
}

static void inject_read(const char *path, off_t offset, size_t size, ReadFault action,
                        int error, unsigned count)
{
    assert(stat(path, &read_fault.target) == 0);
    read_fault.offset = offset;
    read_fault.size = size;
    read_fault.action = action;
    read_fault.error = error;
    read_fault.truncate_path = path;
    read_fault.remaining = count;
    read_fault.hits = 0;
}

static void finish_read_fault(unsigned hits)
{
    assert(read_fault.hits == hits);
    read_fault.remaining = 0;
}

int __wrap_fstat(int fd, struct stat *info)
{
    int result = __real_fstat(fd, info);
    if (result == 0 && stat_injected(info, NULL))
        return -1;
    if (result == 0 && fixture_mode && info->st_dev == probe_inode.st_dev &&
        info->st_ino == probe_inode.st_ino)
        info->st_uid = 0; /* Simulates the system ownership of fixed GUI tools. */
    if (result == 0 && !swap_during_manager && swap_target[0]) {
        char proc[32], buffer[PATH_MAX];
        snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
        ssize_t n = readlink(proc, buffer, sizeof(buffer));
        char node[PATH_MAX];
        if (swap_during_node)
            path(node, first, "node");
        const char *trigger = swap_during_node ? node : swap_target;
        if (n > 0 && (size_t)n == strlen(trigger) &&
            memcmp(buffer, trigger, (size_t)n) == 0) {
            assert(rename(swap_from, swap_target) == 0);
            *swap_target = '\0';
            swap_during_node = false;
        }
    }
    return result;
}

void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size)
{
    if (fail_allocation) {
        fail_allocation = false;
        errno = ENOMEM;
        return NULL;
    }
    return __real_calloc(count, size);
}

int __real_sd_bus_new(sd_bus **bus);
int __wrap_sd_bus_new(sd_bus **bus)
{
    if (!fixture_mode)
        return __real_sd_bus_new(bus);
    *bus = fixture_bus;
    return 0;
}

int __real_sd_bus_set_address(sd_bus *bus, const char *address);
int __wrap_sd_bus_set_address(sd_bus *bus, const char *address)
{
    if (bus != fixture_bus)
        return __real_sd_bus_set_address(bus, address);
    char expected[64];
    snprintf(expected, sizeof(expected), "unix:path=/run/user/%lu/bus",
             (unsigned long)geteuid());
    assert(!strcmp(address, expected));
    return 0;
}

int __real_sd_bus_set_bus_client(sd_bus *bus, int client);
int __wrap_sd_bus_set_bus_client(sd_bus *bus, int client)
{
    if (bus != fixture_bus)
        return __real_sd_bus_set_bus_client(bus, client);
    assert(client == 1);
    return 0;
}

int __real_sd_bus_start(sd_bus *bus);
int __wrap_sd_bus_start(sd_bus *bus)
{
    return bus == fixture_bus ? (manager_error == -ECONNREFUSED ? manager_error : 0) :
                                __real_sd_bus_start(bus);
}

int __real_sd_bus_set_method_call_timeout(sd_bus *bus, uint64_t timeout);
int __wrap_sd_bus_set_method_call_timeout(sd_bus *bus, uint64_t timeout)
{
    if (bus != fixture_bus)
        return __real_sd_bus_set_method_call_timeout(bus, timeout);
    assert(timeout > 0 && timeout <= 1000000);
    return 0;
}

int __wrap_sd_bus_call_method_async(sd_bus *bus, sd_bus_slot **slot,
                                  const char *service, const char *object,
                                  const char *interface, const char *method,
                                  sd_bus_message_handler_t handler, void *userdata,
                                  const char *types, ...)
{
    va_list args;
    va_start(args, types);
    if (bus != fixture_bus) {
        int result = sd_bus_call_method_asyncv(bus, slot, service, object, interface,
                                               method, handler, userdata, types, args);
        va_end(args);
        return result;
    }
    assert(!strcmp(service, "org.freedesktop.systemd1"));
    assert(!strcmp(object, "/org/freedesktop/systemd1"));
    assert(!strcmp(interface, "org.freedesktop.DBus.Properties"));
    assert(!strcmp(method, "Get") && !strcmp(types, "ss"));
    assert(!strcmp(va_arg(args, const char *), "org.freedesktop.systemd1.Manager"));
    assert(!strcmp(va_arg(args, const char *), "Version"));
    va_end(args);
    assert(!manager_handler);
    manager_handler = handler;
    manager_userdata = userdata;
    return 0;
}

int __real_sd_bus_process(sd_bus *bus, sd_bus_message **message);
int __wrap_sd_bus_process(sd_bus *bus, sd_bus_message **message)
{
    if (bus != fixture_bus)
        return __real_sd_bus_process(bus, message);
    if (manager_stalls)
        return 0;
    stat_fault.manager_replied = true;
    if (swap_during_manager) {
        if (*swap_from)
            assert(rename(swap_from, swap_target) == 0);
        else
            assert(unlink(swap_target) == 0);
        swap_during_manager = false;
        *swap_target = '\0';
    }
    if (manager_error && manager_error != -EBADMSG && manager_error != -EHOSTUNREACH)
        return manager_error;
    assert(manager_handler);
    return manager_handler(fixture_message, manager_userdata, NULL);
}

int __real_sd_bus_wait(sd_bus *bus, uint64_t timeout);
int __wrap_sd_bus_wait(sd_bus *bus, uint64_t timeout)
{
    if (bus != fixture_bus)
        return __real_sd_bus_wait(bus, timeout);
    assert(manager_stalls && timeout > 0 && timeout <= 1000000);
    ++manager_waits;
    struct timespec delay = {.tv_sec = (time_t)(timeout / 1000000),
                             .tv_nsec = (long)(timeout % 1000000) * 1000};
    while (nanosleep(&delay, &delay) < 0)
        assert(errno == EINTR);
    return 0;
}

const sd_bus_error *__real_sd_bus_message_get_error(sd_bus_message *message);
const sd_bus_error *__wrap_sd_bus_message_get_error(sd_bus_message *message)
{
    if (message != fixture_message)
        return __real_sd_bus_message_get_error(message);
    static const sd_bus_error missing =
        SD_BUS_ERROR_MAKE_CONST(SD_BUS_ERROR_SERVICE_UNKNOWN, "fixture");
    return manager_error == -EHOSTUNREACH ? &missing : NULL;
}

int __wrap_sd_bus_message_read(sd_bus_message *message, const char *types, ...)
{
    va_list args;
    va_start(args, types);
    int result;
    if (message != fixture_message) {
        result = sd_bus_message_readv(message, types, args);
    } else {
        assert(!strcmp(types, "v") && !strcmp(va_arg(args, const char *), "s"));
        *va_arg(args, const char **) = "255";
        result = manager_error == -EBADMSG ? -EBADMSG : 1;
    }
    va_end(args);
    return result;
}

sd_bus *__real_sd_bus_unref(sd_bus *bus);
sd_bus *__wrap_sd_bus_unref(sd_bus *bus)
{
    if (bus != fixture_bus)
        return __real_sd_bus_unref(bus);
    manager_handler = NULL;
    manager_userdata = NULL;
    return NULL;
}

static void mkdirs(const char *directory)
{
    char scratch[PATH_MAX];
    assert(snprintf(scratch, sizeof(scratch), "%s", directory) < PATH_MAX);
    for (char *p = scratch + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            assert(mkdir(scratch, 0700) == 0 || errno == EEXIST);
            *p = '/';
        }
    }
    assert(mkdir(scratch, 0700) == 0 || errno == EEXIST);
}

static void ensure_parent(const char *name)
{
    char parent[PATH_MAX];
    strcpy(parent, name);
    *strrchr(parent, '/') = '\0';
    mkdirs(parent);
}

static void write_all(int fd, const void *buffer, size_t size)
{
    const char *bytes = buffer;
    while (size) {
        ssize_t n = write(fd, bytes, size);
        assert(n > 0);
        bytes += n;
        size -= (size_t)n;
    }
}

static void content(const char *name, const char *text, mode_t mode)
{
    ensure_parent(name);
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    assert(fd >= 0);
    write_all(fd, text, strlen(text));
    assert(fchmod(fd, mode) == 0 && close(fd) == 0);
}

static void copy_elf_fixture(const char *name, const char *source,
                             mode_t mode)
{
    ensure_parent(name);
    int in = open(source, O_RDONLY | O_CLOEXEC);
    int out = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    assert(in >= 0 && out >= 0);
    char buffer[8192];
    ssize_t n;
    while ((n = read(in, buffer, sizeof(buffer))) > 0)
        write_all(out, buffer, (size_t)n);
    assert(n == 0);
    assert(fchmod(out, mode) == 0 && close(out) == 0 && close(in) == 0);
}

static void elf_fixture(const char *name, mode_t mode)
{
    copy_elf_fixture(name, "/usr/bin/true", mode);
}

static void codex_fixture(const char *name, mode_t mode)
{
    elf_fixture(name, mode);
    char metadata[PATH_MAX];
    strcpy(metadata, name);
    strcpy(strrchr(metadata, '/') + 1, "codex-package.json");
#if defined(__aarch64__)
    const char target[] = "aarch64-unknown-linux-musl";
#else
    const char target[] = "x86_64-unknown-linux-musl";
#endif
    char json[160];
    assert(snprintf(json, sizeof(json),
                    "{\"version\":\"1.2.3\",\"target\":\"%s\",\"entrypoint\":\"codex\"}", target) > 0);
    content(metadata, json, 0600);
}

static void claude_fixture(const char *name)
{
    elf_fixture(name, 0700);
    if (strstr(name, "/claude/versions/"))
        return;
    char metadata[PATH_MAX];
    strcpy(metadata, name);
    char *leaf = strrchr(metadata, '/');
    if (leaf - metadata >= 4 && !strncmp(leaf - 4, "/bin", 4)) {
        leaf -= 4;
        strcpy(leaf + 1, "package.json");
        content(metadata, "{\"name\":\"@anthropic-ai/claude-code\",\"version\":\"2.1.7\"}", 0600);
    } else {
        strcpy(leaf + 1, "package.json");
        content(metadata, "{\"name\":\"@anthropic-ai/claude-code\","
                          "\"bin\":{\"claude\":\"claude\"}}", 0600);
    }
}

static void tool_fixture(const char *name)
{
    elf_fixture(name, 0700);
    char directory[PATH_MAX], reference[PATH_MAX];
    path(directory, sys, "usr/bin");
    path(reference, directory, strrchr(name, '/') + 1);
    ensure_parent(reference);
    assert(link(name, reference) == 0);
}

static void pe_fixture(const char *name)
{
    unsigned char headers[96] = {'M', 'Z', [0x3c] = 0x40, [0x40] = 'P', [0x41] = 'E'};
    ensure_parent(name);
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
    assert(fd >= 0);
    write_all(fd, headers, sizeof(headers));
    assert(close(fd) == 0);
}

static void link_at(const char *name, const char *target)
{
    ensure_parent(name);
    assert(symlink(target, name) == 0);
}

static int remove_entry(const char *name, const struct stat *info, int type,
                        struct FTW *state)
{
    (void)info;
    (void)type;
    (void)state;
    return remove(name);
}

static void end_fixture(void)
{
    assert(nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) == 0);
}

static void env(const char *key, const char *value)
{
    assert((value ? setenv(key, value, 1) : unsetenv(key)) == 0);
}

static ArgStateIo *start_fixture(void)
{
    assert(snprintf(root, sizeof(root), "/tmp/arg-registry-XXXXXX") > 0);
    assert(mkdtemp(root));
    path(home, root, "home");
    path(first, root, "first");
    path(second, root, "second");
    path(apps, root, "data/arg/apps");
    path(sys, root, "system");
    mkdirs(home);
    mkdirs(first);
    mkdirs(second);
    char list[2 * PATH_MAX + 1];
    assert(snprintf(list, sizeof(list), "%s:%s", first, second) > 0);
    env("PATH", list);
    env("HOME", home);
    char name[PATH_MAX];
    path(name, root, "state");
    env("XDG_STATE_HOME", name);
    path(name, root, "data");
    env("XDG_DATA_HOME", name);
    env("XDG_RUNTIME_DIR", root);
    env("DISPLAY", NULL);
    env("WAYLAND_DISPLAY", NULL);
    env("BASH_ENV", NULL);
    env("SHELLOPTS", NULL);
    env("ARG_REGISTRY_TEST_SECRET", "must-not-reach-probe");
    manager_error = 0;
    ArgStateIo *io = NULL;
    assert(arg_state_io_open(&io) == ARG_OK);
    return io;
}

static ArgRegistry *new_registry(void)
{
    ArgRegistry *registry = NULL;
    assert(arg_registry_create(&registry) == ARG_OK);
    return registry;
}

static void refresh(ArgRegistry *registry, ArgStateIo *io, ArgResult expected)
{
    ArgRegistryScan *scan = NULL;
    assert(arg_registry_begin(registry, &scan) == ARG_OK);
    assert(arg_registry_collect(scan, io) == expected);
    assert(arg_registry_publish(registry, &scan) == expected);
    assert(!scan);
}

static const ArgRegistryProgram *get(ArgRegistry *registry, const char *id)
{
    const ArgRegistryProgram *program = NULL;
    assert(arg_registry_find(registry, id, &program) == ARG_OK);
    return program;
}

static bool candidate(const ArgRegistryProgram *program, ArgRegistryReason reason)
{
    for (size_t i = 0; i < program->candidate_count; ++i)
        if (program->candidates[i].reason == reason)
            return true;
    return false;
}

static const ArgRegistryDependency *dependency_info(ArgRegistry *registry, const char *id,
                                                    ArgRegistryDependencyId dependency_id)
{
    const ArgRegistryDependency *deps;
    size_t count;
    assert(arg_registry_dependencies(registry, id, &deps, &count) == ARG_OK);
    for (size_t i = 0; i < count; ++i)
        if (deps[i].id == dependency_id)
            return &deps[i];
    assert(!"dependency missing");
    return NULL;
}

static ArgCheckState dependency(ArgRegistry *registry, const char *id,
                                 ArgRegistryDependencyId dependency_id)
{
    return dependency_info(registry, id, dependency_id)->state;
}

static const char vscode_product[] =
    "{\"applicationName\":\"code\",\"nameShort\":\"Code\","
    "\"nameLong\":\"Visual Studio Code\"}";

static void create_vscode(const char *directory)
{
    char name[PATH_MAX];
    path(name, directory, "code");
    elf_fixture(name, 0700);
    path(name, directory, "resources/app/product.json");
    content(name, vscode_product, 0600);
    path(name, directory, "resources/app/package.json");
    content(name, "{\"name\":\"code-oss\",\"version\":\"1.148.0\"}", 0600);
    path(name, directory, "resources/app/out/cli.js");
    content(name, "/* desktop CLI */", 0600);
    path(name, directory, "bin/code");
    content(name, "#!/usr/bin/env sh\nELECTRON_RUN_AS_NODE=1 ./code resources/app/out/cli.js\n", 0700);
}

static void chrome_wrapper_fixture(const char *name, bool legacy, bool wrong_target)
{
    static const char prologue[] =
        "unset chrome_posixly_correct\n"
        "if [[ \"$(declare -p POSIXLY_CORRECT 2>/dev/null)\" == \"declare -x \"* ]]; then\n"
        "  chrome_posixly_correct=\"$POSIXLY_CORRECT\"\n"
        "fi\nset +o posix\n";
    static const char body[] =
        "xdg_app_dir=\"${XDG_DATA_HOME:-$HOME/.local/share/applications}\"\n"
        "mkdir -p \"$xdg_app_dir\"\n"
        "[ -f \"$xdg_app_dir/mimeapps.list\" ] || touch \"$xdg_app_dir/mimeapps.list\"\n"
        "export CHROME_VERSION_EXTRA=\"stable\"\n"
        "export GNOME_DISABLE_CRASH_DIALOG=SET_BY_GOOGLE_CHROME\n"
        "exec < /dev/null\nexec > >(exec cat)\nexec 2> >(exec cat >&2)\n";
    static const char epilogue[] =
        "if [ -v chrome_posixly_correct ]; then\n"
        "  export POSIXLY_CORRECT=\"$chrome_posixly_correct\"\n"
        "fi\nexec \"$HERE/chrome\" \"$@\"\n";
    char wrapper[2048];
    int length = snprintf(wrapper, sizeof(wrapper),
        "#!/bin/bash\n# package launcher fixture\n%s"
        "export CHROME_WRAPPER=\"`readlink -f \"$0\"`\"\n%s\n%s%s",
        legacy ? "" : prologue,
        wrong_target ? "HERE=/another-directory" : "HERE=\"`dirname \"$CHROME_WRAPPER\"`\"",
        body, legacy ? "exec -a \"$0\" \"$HERE/chrome\" \"$@\"\n" : epilogue);
    assert(length > 0 && (size_t)length < sizeof(wrapper));
    content(name, wrapper, 0700);
}

static void create_chrome(const char *directory)
{
    char name[PATH_MAX];
    path(name, directory, "chrome");
    elf_fixture(name, 0700);
    path(name, directory, "icudtl.dat");
    content(name, "icu", 0600);
    path(name, directory, "resources.pak");
    content(name, "resources", 0600);
    path(name, directory, "google-chrome");
    chrome_wrapper_fixture(name, false, false);
}

static void create_npm_codex(void)
{
    char name[PATH_MAX];
    path(name, home, "npm/lib/node_modules/@openai/codex/package.json");
    content(name, "{\"name\":\"@openai/codex\",\"version\":\"1.2.3\","
                  "\"bin\":{\"codex\":\"bin/codex.js\"}}", 0600);
    path(name, home, "npm/lib/node_modules/@openai/codex-linux-x64/package.json");
#if defined(__aarch64__)
    path(name, home, "npm/lib/node_modules/@openai/codex-linux-arm64/package.json");
#endif
    content(name, "{\"name\":\"@openai/codex\"}", 0600);
#if defined(__aarch64__)
    path(name, home, "npm/lib/node_modules/@openai/codex-linux-arm64/vendor/aarch64-unknown-linux-musl/bin/codex");
#else
    path(name, home, "npm/lib/node_modules/@openai/codex-linux-x64/vendor/x86_64-unknown-linux-musl/bin/codex");
#endif
    elf_fixture(name, 0700);
    char js[PATH_MAX];
    path(js, home, "npm/lib/node_modules/@openai/codex/bin/codex.js");
    content(js, "#!/usr/bin/env node\nimport {spawn} from 'node:child_process';\n"
                "const target = [process.platform, \"vendor\", \"bin\", "
                "process.platform === 'win32' ? 'codex.exe' : 'codex'];\n"
                "spawn(target.join('/'));\n", 0700);
    path(name, second, "codex");
    link_at(name, js);
}

static void install_dependencies(void)
{
    char name[PATH_MAX];
    path(name, first, "xterm");
    tool_fixture(name);
    path(name, first, "systemd-run");
    tool_fixture(name);
}

static void install_probes(void)
{
    char name[PATH_MAX];
    assert(stat(self, &probe_inode) == 0);
    path(name, sys, "usr/bin/xdpyinfo");
    link_at(name, self);
    path(name, sys, "usr/bin/wayland-info");
    link_at(name, self);
}

static int probe_main(bool wayland)
{
    char byte;
    assert(read(STDIN_FILENO, &byte, 1) == 0);
    assert(!getenv("ARG_REGISTRY_TEST_SECRET") && !getenv("PATH"));
    const char *mode = getenv(wayland ? "WAYLAND_DISPLAY" : "DISPLAY");
    assert(mode);
    if (!strcmp(mode, "timeout")) {
        for (;;)
            pause();
    }
    if (!strcmp(mode, "overflow")) {
        char buffer[1024] = {0};
        for (unsigned i = 0; i < 256; ++i)
            write_all(STDOUT_FILENO, buffer, sizeof(buffer));
        return 0;
    }
    if (!strcmp(mode, "signal"))
        raise(SIGTERM);
    if (!strcmp(mode, "reject"))
        return 1;
    return strcmp(mode, "pass") != 0;
}

static void test_discovery(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    const ArgRegistryProgram *group;
    size_t count;
    assert(arg_registry_group(registry, ARG_GROUP_AGENT, &group, &count) == ARG_OK);
    assert(count == 2 && !strcmp(group[0].view.id, "codex") &&
           !strcmp(group[1].view.id, "claude"));
    assert(arg_registry_group(registry, ARG_GROUP_APP, &group, &count) == ARG_OK);
    assert(count == 2 && !strcmp(group[0].view.id, "chrome") &&
           !strcmp(group[1].view.id, "vscode"));
    assert(arg_registry_group(registry, (ArgGroupId)99, &group, &count) == ARG_INVALID);
    assert(!group && count == 0);
    assert(arg_registry_find(registry, "code", &group) == ARG_UNAVAILABLE && !group);
    assert(arg_registry_find(registry, NULL, &group) == ARG_INVALID);
    assert(arg_registry_find(registry, "codex", NULL) == ARG_INVALID);
    assert(get(registry, "codex")->view.presence == ARG_PROGRAM_PRESENCE_UNKNOWN);
    refresh(registry, io, ARG_OK);
    assert(get(registry, "codex")->view.presence == ARG_PROGRAM_ABSENT);

    char name[PATH_MAX], other[PATH_MAX], directory[PATH_MAX];
    path(name, first, "codex");
    elf_fixture(name, 0700);
    path(other, second, "codex");
    codex_fixture(other, 0700);
    path(name, home, ".local/bin/codex");
    codex_fixture(name, 0700);
    path(name, home, ".local/share/claude/versions/2.1.8");
    claude_fixture(name);
    path(other, home, ".local/bin/claude");
    link_at(other, "../share/claude/versions/2.1.8");

    path(directory, sys, "opt/google/chrome");
    create_chrome(directory);
    path(name, sys, "var/lib/dpkg/info/google-chrome-stable.list");
    path(other, directory, "chrome");
    content(name, other, 0600);
    path(name, sys, "var/lib/dpkg/status");
    content(name, "Package: google-chrome-stable\nStatus: install ok installed\n"
                  "Version: 145.0.0.1-1\n\n", 0600);
    path(name, sys, "usr/bin/google-chrome-stable");
    path(other, directory, "google-chrome");
    link_at(name, other);

    path(directory, sys, "usr/share/code");
    create_vscode(directory);
    path(name, sys, "usr/bin/code");
    path(other, directory, "bin/code");
    link_at(name, other);

    refresh(registry, io, ARG_OK);
    const ArgRegistryProgram *codex = get(registry, "codex");
    assert(codex->source == ARG_REGISTRY_SOURCE_PATH &&
           candidate(codex, ARG_REGISTRY_UNVERIFIED_PRODUCT));
    path(other, second, "codex");
    assert(!strcmp(codex->path, other));
    path(name, first, "codex");
    codex_fixture(name, 0700);
    const ArgRegistryProgram *claude = get(registry, "claude");
    assert(claude->source == ARG_REGISTRY_SOURCE_OFFICIAL &&
           !strcmp(claude->version, "2.1.8"));
    const ArgRegistryProgram *chrome = get(registry, "chrome");
    assert(chrome->source == ARG_REGISTRY_SOURCE_OFFICIAL &&
           strstr(chrome->path, "/google-chrome") && strstr(chrome->target, "/chrome"));
    assert(chrome->version && !strcmp(chrome->version, "145.0.0.1-1"));
    char chrome_wrapper[PATH_MAX];
    path(chrome_wrapper, sys, "opt/google/chrome/google-chrome");
    chrome_wrapper_fixture(chrome_wrapper, true, false);
    const ArgRegistryProgram *code = get(registry, "vscode");
    assert(code->source == ARG_REGISTRY_SOURCE_OFFICIAL &&
           !strcmp(code->version, "1.148.0") && !strcmp(code->target, code->path));
    assert(strstr(code->path, "/usr/share/code/code"));
    refresh(registry, io, ARG_OK);
    assert(!strcmp(get(registry, "codex")->path, name));
    assert(!strcmp(get(registry, "chrome")->path, chrome_wrapper));

    /* A similarly named wrapper outside the supported installation is not selected. */
    path(directory, first, "chrome-app");
    create_chrome(directory);
    path(other, directory, "google-chrome");
    chrome_wrapper_fixture(other, true, true);
    path(name, first, "google-chrome-stable");
    link_at(name, other);
    refresh(registry, io, ARG_OK);
    chrome = get(registry, "chrome");
    assert(candidate(chrome, ARG_REGISTRY_UNVERIFIED_PRODUCT));
    assert(!strcmp(chrome->path, chrome_wrapper));

    char standalone[PATH_MAX];
    path(standalone, home, ".codex/packages/standalone/current");
    path(other, standalone, "codex-package.json");
    content(other, "{\"entrypoint\":\"bin/codex\",\"version\":\"1.2.3\",\"target\":"
#if defined(__aarch64__)
                   "\"aarch64-unknown-linux-musl\"}", 0600);
#else
                   "\"x86_64-unknown-linux-musl\"}", 0600);
#endif
    path(other, standalone, "bin/codex");
    elf_fixture(other, 0700);
    path(name, standalone, "bin");
    env("PATH", name);
    refresh(registry, io, ARG_OK);
    const char *verified = NULL;
    assert(arg_registry_verified_path(registry, "codex", &verified) == ARG_OK &&
           !strcmp(verified, other));
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    end_fixture();
}

static void test_run_diagnostics(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    char executable[PATH_MAX], name[PATH_MAX], system[PATH_MAX];
    path(executable, home, ".codex/packages/standalone/current/codex");
    codex_fixture(executable, 0700); /* Official fallback, outside captured PATH. */
    install_dependencies(); install_probes();
    refresh(registry, io, ARG_OK);
    const ArgRegistryProgram *program = get(registry, "codex");
    assert(program->source == ARG_REGISTRY_SOURCE_OFFICIAL);
    assert(program->view.presence == ARG_PROGRAM_PRESENT && program->view.executable == ARG_CHECK_PASSED);
    assert(program->view.runtime == ARG_CHECK_FAILED && program->reason == ARG_REGISTRY_GUI_UNAVAILABLE);
    assert(strstr(program->view.detail, "DISPLAY is unset") && strstr(program->view.detail, "GUI terminal"));
    assert(strstr(program->view.detail, "Detected executable: ") && strstr(program->view.detail, executable));
    assert(get(registry, "claude")->view.presence == ARG_PROGRAM_ABSENT);
    assert(!strstr(get(registry, "claude")->view.detail, "Detected executable:"));
    const char *verified = NULL;
    assert(arg_registry_verified_path(registry, "codex", &verified) == ARG_OK && !strcmp(verified, executable));
    assert(arg_registry_ready_path(registry, "codex", &verified) == ARG_UNAVAILABLE && !verified);

    env("DISPLAY", "reject"); refresh(registry, io, ARG_OK);
    assert(strstr(get(registry, "codex")->view.detail, "X11 connection failed"));
    assert(!strstr(get(registry, "codex")->view.detail, "DISPLAY is unset"));
    env("DISPLAY", "pass"); refresh(registry, io, ARG_OK);
    assert(arg_registry_ready_path(registry, "codex", &verified) == ARG_OK && !strcmp(verified, executable));
    assert(strstr(get(registry, "codex")->view.detail, executable));
    assert(!strstr(get(registry, "codex")->view.detail, "failed"));

    path(name, sys, "usr/bin/xdpyinfo"); assert(unlink(name) == 0);
    refresh(registry, io, ARG_OK);
    assert(get(registry, "codex")->view.runtime == ARG_CHECK_UNKNOWN);
    assert(strstr(get(registry, "codex")->view.detail, "/usr/bin/xdpyinfo is missing"));
    link_at(name, self); /* Restore only the removed X11 probe. */
    path(name, first, "xterm"); path(system, sys, "usr/bin/xterm");
    assert(unlink(name) == 0 && unlink(system) == 0);
    refresh(registry, io, ARG_OK);
    assert(get(registry, "codex")->view.presence == ARG_PROGRAM_PRESENT);
    assert(get(registry, "codex")->view.runtime == ARG_CHECK_FAILED);
    assert(strstr(get(registry, "codex")->view.detail, "xterm is not installed"));
    assert(strstr(get(registry, "codex")->view.detail, "install xterm"));
    tool_fixture(name); assert(chmod(name, 0600) == 0);
    refresh(registry, io, ARG_OK);
    assert(strstr(get(registry, "codex")->view.detail, "xterm is installed but unusable"));
    assert(!strstr(get(registry, "codex")->view.detail, "must-not-reach-probe"));
    arg_registry_destroy(registry); arg_state_io_close(io); end_fixture();
}

static void test_vscode_product_metadata(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    char desktop[PATH_MAX], bin[PATH_MAX], launcher[PATH_MAX], product[PATH_MAX];
    char executable[PATH_MAX], cli[PATH_MAX];
    path(desktop, first, "usr/share/code");
    create_vscode(desktop);
    path(bin, desktop, "bin");
    path(launcher, bin, "code");
    path(product, desktop, "resources/app/product.json");
    path(executable, desktop, "code");
    path(cli, desktop, "resources/app/out/cli.js");
    env("PATH", bin);

    static const char legacy[] =
        "{\"applicationName\":\"code\",\"nameShort\":\"Visual Studio Code\"}";
    const char *const supported[] = {vscode_product, legacy};
    for (size_t i = 0; i < sizeof(supported) / sizeof(*supported); ++i) {
        content(product, supported[i], 0600);
        refresh(registry, io, ARG_OK);
        const ArgRegistryProgram *code = get(registry, "vscode");
        const char *verified = NULL;
        assert(code->source == ARG_REGISTRY_SOURCE_PATH);
        assert(code->view.presence == ARG_PROGRAM_PRESENT &&
               code->view.executable == ARG_CHECK_PASSED);
        assert(code->candidate_count == 1 && !strcmp(code->candidates[0].path, launcher));
        assert(arg_registry_verified_path(registry, "vscode", &verified) == ARG_OK);
        assert(verified[0] == '/' && !strcmp(verified, executable) &&
               !strcmp(code->target, executable));
    }

    static const char *const unsupported[] = {
        NULL,
        "{\"applicationName\":\"code\",\"nameShort\":\"Code\"}",
        "{\"applicationName\":\"code-oss\",\"nameLong\":\"Visual Studio Code\"}",
        "{\"applicationName\":\"code\",\"nameShort\":\"Visual Studio Code\","
         "\"nameLong\":\"Visual Studio Code Server\"}",
        "{\"applicationName\":\"code\",\"nameShort\":\"Visual Studio Code\",\"nameLong\":null}"
    };
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(*unsupported); ++i) {
        if (unsupported[i])
            content(product, unsupported[i], 0600);
        else
            assert(unlink(product) == 0);
        refresh(registry, io, ARG_OK);
        const ArgRegistryProgram *code = get(registry, "vscode");
        assert(code->view.executable == ARG_CHECK_FAILED && !code->path);
        assert(candidate(code, ARG_REGISTRY_UNVERIFIED_PRODUCT));
    }

    content(product, vscode_product, 0600);
    assert(unlink(cli) == 0);
    refresh(registry, io, ARG_OK);
    assert(!get(registry, "vscode")->path &&
           candidate(get(registry, "vscode"), ARG_REGISTRY_UNVERIFIED_PRODUCT));

    content(cli, "/* desktop CLI */", 0600);
    pe_fixture(launcher);
    refresh(registry, io, ARG_OK);
    assert(!get(registry, "vscode")->path &&
           candidate(get(registry, "vscode"), ARG_REGISTRY_WINDOWS_EXE));
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    end_fixture();
}

static void test_bad_candidates(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    char name[PATH_MAX], other[PATH_MAX], marker[PATH_MAX], script[PATH_MAX * 2];
    path(name, first, "codex");
    path(marker, root, "executed");
    assert(snprintf(script, sizeof(script), "#!/bin/sh\nprintf bad > '%s'\n", marker) > 0);
    content(name, script, 0700);
    path(name, second, "codex");
    codex_fixture(name, 0600);
    path(name, first, "codex.exe");
    pe_fixture(name);
    path(name, first, "codex.cmd");
    content(name, "@node.exe codex.js", 0700);
    path(name, first, "claude");
    content(name, "not an ELF file", 0700);
    path(name, second, "claude");
    claude_fixture(name);
    int fd = open(name, O_RDWR);
    assert(fd >= 0);
#if defined(__aarch64__)
    uint16_t machine = EM_X86_64;
#else
    uint16_t machine = EM_AARCH64;
#endif
    assert(pwrite(fd, &machine, sizeof(machine), offsetof(Elf64_Ehdr, e_machine)) == sizeof(machine));
    assert(close(fd) == 0);

    path(name, first, "code");
    content(name, "#!/bin/sh\nwslCode.sh Code.exe\n", 0700);
    path(name, second, "code");
    path(other, home, ".vscode-server/bin/id/bin/remote-cli/code");
    elf_fixture(other, 0700);
    link_at(name, other);
    path(name, first, "google-chrome");
    pe_fixture(name);

    refresh(registry, io, ARG_OK);
    const ArgRegistryProgram *codex = get(registry, "codex");
    assert(codex->view.presence == ARG_PROGRAM_PRESENT && !codex->path);
    assert(candidate(codex, ARG_REGISTRY_PERMISSION) && candidate(codex, ARG_REGISTRY_WINDOWS_EXE));
    assert(candidate(codex, ARG_REGISTRY_WINDOWS_NPM) &&
           candidate(codex, ARG_REGISTRY_UNVERIFIED_PRODUCT));
    const ArgRegistryProgram *claude = get(registry, "claude");
    assert(candidate(claude, ARG_REGISTRY_FORMAT) && candidate(claude, ARG_REGISTRY_ARCHITECTURE));
    path(name, first, "claude");
    content(name, "\177ELF", 0700);
    refresh(registry, io, ARG_OK);
    assert(candidate(get(registry, "claude"), ARG_REGISTRY_FORMAT));
    const ArgRegistryProgram *code = get(registry, "vscode");
    assert(code->view.presence == ARG_PROGRAM_ABSENT && !code->path);
    assert(candidate(code, ARG_REGISTRY_VSCODE_WSL) && candidate(code, ARG_REGISTRY_VSCODE_REMOTE));
    assert(candidate(get(registry, "chrome"), ARG_REGISTRY_WINDOWS_EXE));
    assert(access(marker, F_OK) < 0 && errno == ENOENT);

    path(name, first, "codex");
    content(name, "unrelated text file", 0700);
    path(other, second, "codex");
    refresh(registry, io, ARG_OK);
    codex = get(registry, "codex");
    ArgProgramView view;
    assert(arg_registry_current_view(registry, "codex", &view) == ARG_OK);
    assert(view.presence == ARG_PROGRAM_PRESENT && view.executable == ARG_CHECK_FAILED);
    assert(view.issue == ARG_PROGRAM_ISSUE_NO_EXEC_PERMISSION);
    assert(codex->candidates[0].reason == ARG_REGISTRY_FORMAT &&
           !strcmp(codex->candidates[0].path, name));
    assert(candidate(codex, ARG_REGISTRY_FORMAT) && candidate(codex, ARG_REGISTRY_PERMISSION));
    assert(unlink(other) == 0);
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "codex", &view) == ARG_OK);
    assert(view.presence == ARG_PROGRAM_PRESENCE_UNKNOWN &&
           view.issue == ARG_PROGRAM_ISSUE_UNSUPPORTED_LAUNCHER);
    codex_fixture(other, 0700);
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "codex", &view) == ARG_OK);
    assert(view.presence == ARG_PROGRAM_PRESENT && view.executable == ARG_CHECK_PASSED);
    assert(!strcmp(get(registry, "codex")->path, other));
    assert(candidate(get(registry, "codex"), ARG_REGISTRY_FORMAT));

    arg_registry_destroy(registry);
    arg_state_io_close(io);
    end_fixture();
}

static void test_managed(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    char current[PATH_MAX], release[PATH_MAX], name[PATH_MAX], official[PATH_MAX];
    path(current, apps, "vscode/current");
    path(release, apps, "vscode/releases/one");
    create_vscode(release);
    link_at(current, "releases/one");
    path(official, sys, "usr/share/code");
    create_vscode(official);

    refresh(registry, io, ARG_OK);
    path(name, release, "code");
    const ArgRegistryProgram *code = get(registry, "vscode");
    assert(code->source == ARG_REGISTRY_SOURCE_MANAGED && !strcmp(code->path, name));
    assert(code->view.presence == ARG_PROGRAM_PRESENT &&
           code->view.executable == ARG_CHECK_PASSED && !strcmp(code->target, name));
    assert(strstr(code->candidates[0].path, "/vscode/current/code"));

    /* PATH can reach the same invalid managed entry through directory or
     * executable symlinks. An independent official candidate still works. */
    char alias[PATH_MAX], leaf_alias[PATH_MAX], managed_path[PATH_MAX];
    char path_list[3 * PATH_MAX + 3];
    path(alias, first, "active-alias");
    path(leaf_alias, first, "code");
    path(managed_path, current, "code");
    char *saved_path = strdup(getenv("PATH"));
    assert(saved_path);
    assert(unlink(current) == 0);
    link_at(current, official);
    link_at(alias, current);
    link_at(leaf_alias, managed_path);
    assert(snprintf(path_list, sizeof(path_list), "%s:%s:%s", current, alias, first) <
           (int)sizeof(path_list));
    env("PATH", path_list);
    refresh(registry, io, ARG_OK);
    code = get(registry, "vscode");
    assert(code->source == ARG_REGISTRY_SOURCE_OFFICIAL);
    assert(candidate(code, ARG_REGISTRY_OUTSIDE_ROOT) &&
           candidate(code, ARG_REGISTRY_MANAGED_ALIAS));
    char directory_alias[PATH_MAX];
    path(directory_alias, alias, "code");
    size_t rejected_aliases = 0;
    for (size_t i = 0; i < code->candidate_count; ++i) {
        const ArgRegistryCandidate *entry = &code->candidates[i];
        if (entry->reason == ARG_REGISTRY_MANAGED_ALIAS &&
            (!strcmp(entry->path, managed_path) || !strcmp(entry->path, directory_alias) ||
             !strcmp(entry->path, leaf_alias)))
            ++rejected_aliases;
    }
    assert(rejected_aliases == 3);
    env("PATH", saved_path);
    free(saved_path);
    assert(unlink(alias) == 0 && unlink(leaf_alias) == 0);

    static const struct {
        const char *link;
        ArgRegistryReason reason;
    } rejected[] = {
        {"../../../outside", ARG_REGISTRY_OUTSIDE_ROOT},
        {"current", ARG_REGISTRY_LINK_LOOP},
        {"releases/missing", ARG_REGISTRY_BROKEN_LINK},
        {"releases/one/code", ARG_REGISTRY_FILE_TYPE}
    };
    for (size_t i = 0; i < sizeof(rejected) / sizeof(*rejected); ++i) {
        assert(unlink(current) == 0);
        link_at(current, rejected[i].link);
        refresh(registry, io, ARG_OK);
        code = get(registry, "vscode");
        assert(code->source == ARG_REGISTRY_SOURCE_OFFICIAL);
        assert(candidate(code, rejected[i].reason));
    }

    assert(unlink(current) == 0);
    link_at(current, release); /* An absolute link is outside the relative contract. */
    refresh(registry, io, ARG_OK);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_OUTSIDE_ROOT));
    assert(unlink(current) == 0);
    char middle[PATH_MAX];
    path(middle, apps, "vscode/middle");
    link_at(current, "middle");
    link_at(middle, "releases/one");
    refresh(registry, io, ARG_OK);
    assert(get(registry, "vscode")->source == ARG_REGISTRY_SOURCE_MANAGED);

    create_vscode(release);
    assert(chmod(name, 0600) == 0);
    refresh(registry, io, ARG_OK);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_PERMISSION));
    assert(chmod(name, 0700) == 0);

    strcpy(swap_target, name);
    path(swap_from, release, "replacement");
    elf_fixture(swap_from, 0700);
    refresh(registry, io, ARG_OK);
    assert(!swap_target[0]);
    code = get(registry, "vscode");
    assert(code->source == ARG_REGISTRY_SOURCE_OFFICIAL);
    assert(candidate(code, ARG_REGISTRY_REPLACED));

    strcpy(swap_target, name);
    path(swap_from, release, "late-replacement");
    content(swap_from, "changed while checking the user Manager", 0700);
    swap_during_manager = true;
    refresh(registry, io, ARG_OK);
    assert(!swap_during_manager && !swap_target[0]);
    code = get(registry, "vscode");
    assert(code->source == ARG_REGISTRY_SOURCE_OFFICIAL);
    assert(candidate(code, ARG_REGISTRY_REPLACED) && candidate(code, ARG_REGISTRY_FORMAT));

    assert(unlink(name) == 0);
    link_at(name, "missing");
    refresh(registry, io, ARG_OK);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_BROKEN_LINK));
    assert(unlink(name) == 0 && mkfifo(name, 0700) == 0);
    refresh(registry, io, ARG_OK);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_FILE_TYPE));
    assert(unlink(name) == 0);
    link_at(name, official);
    refresh(registry, io, ARG_OK);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_OUTSIDE_ROOT));

    char moved[PATH_MAX];
    path(moved, root, "moved");
    assert(rename(apps, moved) == 0 && mkdir(apps, 0700) == 0);
    uint64_t generation = arg_registry_status(registry).generation;
    refresh(registry, io, ARG_FAILED);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_ROOT_FAILED);
    assert(arg_registry_status(registry).generation == generation);
    assert(rmdir(apps) == 0 && rename(moved, apps) == 0);
    refresh(registry, io, ARG_OK);

    arg_registry_destroy(registry);
    arg_state_io_close(io);
    end_fixture();
}

static unsigned fd_count(void)
{
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    unsigned count = 0;
    while (readdir(dir))
        ++count;
    assert(closedir(dir) == 0);
    return count;
}

static void children_reaped(void)
{
    errno = 0;
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
}

static void test_chrome_wrapper_tools(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");
    char directory[PATH_MAX], wrapper[PATH_MAX], tool[PATH_MAX], source[PATH_MAX];
    path(directory, sys, "opt/google/chrome");
    create_chrome(directory);
    path(wrapper, directory, "google-chrome");
    refresh(registry, io, ARG_OK);
    ArgProgramView view;
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.presence == ARG_PROGRAM_PRESENT && view.executable == ARG_CHECK_PASSED &&
           view.runtime == ARG_CHECK_FAILED && view.issue == ARG_PROGRAM_ISSUE_MISSING_DEPENDENCY);
    const char *verified = NULL;
    assert(arg_registry_verified_path(registry, "chrome", &verified) == ARG_OK &&
           !strcmp(verified, wrapper));
    assert(arg_registry_ready_path(registry, "chrome", &verified) == ARG_UNAVAILABLE && !verified);

    static const char *const commands[] = {"readlink", "dirname", "cat"};
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); ++i) {
        path(tool, first, commands[i]);
        path(source, "/usr/bin", commands[i]);
        link_at(tool, source);
    }
    env("XDG_DATA_HOME", "relative-unverifiable");
    refresh(registry, io, ARG_OK);
    assert(arg_registry_ready_path(registry, "chrome", &verified) == ARG_OK &&
           !strcmp(verified, wrapper)); /* Optional XDG preparation is absent. */

    path(tool, first, "readlink");
    assert(unlink(tool) == 0);
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.executable == ARG_CHECK_PASSED && view.runtime == ARG_CHECK_FAILED);
    assert(arg_registry_ready_path(registry, "chrome", &verified) == ARG_UNAVAILABLE);
    link_at(tool, "/usr/bin/readlink");
    path(tool, first, "cat");
    assert(unlink(tool) == 0);
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.executable == ARG_CHECK_PASSED && view.runtime == ARG_CHECK_FAILED);
    assert(arg_registry_ready_path(registry, "chrome", &verified) == ARG_UNAVAILABLE);
    link_at(tool, "/usr/bin/cat");

    path(tool, first, "dirname");
    assert(unlink(tool) == 0);
    elf_fixture(tool, 0600);
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.executable == ARG_CHECK_PASSED && view.runtime == ARG_CHECK_FAILED);

    path(source, second, "dirname");
    link_at(source, "/usr/bin/dirname");
    refresh(registry, io, ARG_OK);
    assert(arg_registry_ready_path(registry, "chrome", &verified) == ARG_OK);

    assert(unlink(tool) == 0);
    link_at(tool, "/usr/bin/true");
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.executable == ARG_CHECK_PASSED && view.runtime == ARG_CHECK_UNKNOWN);
    assert(arg_registry_ready_path(registry, "chrome", &verified) == ARG_UNAVAILABLE);
    assert(unlink(tool) == 0);
    content(tool, "#!/bin/sh\nexit 0\n", 0700);
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.executable == ARG_CHECK_PASSED && view.runtime == ARG_CHECK_UNKNOWN);
    assert(arg_registry_ready_path(registry, "chrome", &verified) == ARG_UNAVAILABLE);
    assert(unlink(tool) == 0);
    env("SHELLOPTS", "braceexpand:errexit:hashall");
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.executable == ARG_CHECK_PASSED && view.runtime == ARG_CHECK_UNKNOWN);
    env("SHELLOPTS", NULL);
    env("BASH_ENV", "/unverified/profile");
    refresh(registry, io, ARG_OK);
    assert(arg_registry_current_view(registry, "chrome", &view) == ARG_OK);
    assert(view.executable == ARG_CHECK_PASSED && view.runtime == ARG_CHECK_UNKNOWN);
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    children_reaped();
    end_fixture();
}

static void test_vscode_resource_replacement(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");
    char release[PATH_MAX], current[PATH_MAX], managed[PATH_MAX], external[PATH_MAX];
    char launcher[PATH_MAX], external_elf[PATH_MAX], cli[PATH_MAX], metadata[PATH_MAX];
    path(release, apps, "vscode/releases/one");
    path(current, apps, "vscode/current");
    path(managed, release, "code");
    create_vscode(release);
    link_at(current, "releases/one");
    unsigned before = fd_count();
    refresh(registry, io, ARG_OK);
    const char *ready = NULL;
    assert(arg_registry_ready_path(registry, "vscode", &ready) == ARG_OK &&
           !strcmp(ready, managed));

    path(external, first, "desktop");
    create_vscode(external);
    path(launcher, first, "code");
    path(external_elf, external, "code");
    link_at(launcher, "desktop/bin/code");
    path(cli, release, "resources/app/out/cli.js");
    strcpy(swap_target, cli);
    *swap_from = '\0';
    swap_during_manager = true;
    refresh(registry, io, ARG_OK);
    assert(!swap_during_manager);
    const ArgRegistryProgram *program = get(registry, "vscode");
    assert(program->source == ARG_REGISTRY_SOURCE_PATH &&
           candidate(program, ARG_REGISTRY_REPLACED) &&
           candidate(program, ARG_REGISTRY_UNVERIFIED_PRODUCT));
    assert(arg_registry_ready_path(registry, "vscode", &ready) == ARG_OK &&
           !strcmp(ready, external_elf));

    assert(unlink(launcher) == 0);
    content(cli, "/* desktop CLI */", 0600);
    path(metadata, release, "resources/app/product.json");
    strcpy(swap_target, metadata);
    path(swap_from, release, "changed-product.json");
    content(swap_from, "{\"applicationName\":\"code-oss\"}", 0600);
    swap_during_manager = true;
    refresh(registry, io, ARG_OK);
    assert(!swap_during_manager);
    program = get(registry, "vscode");
    assert(!program->path && candidate(program, ARG_REGISTRY_REPLACED) &&
           candidate(program, ARG_REGISTRY_UNVERIFIED_PRODUCT));
    assert(arg_registry_ready_path(registry, "vscode", &ready) == ARG_UNAVAILABLE && !ready);
    assert(fd_count() == before);
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    children_reaped();
    end_fixture();
}

static void test_runtime(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    create_npm_codex();
    char directory[PATH_MAX], name[PATH_MAX], claude[PATH_MAX];
    path(directory, first, "desktop");
    create_vscode(directory);
    path(name, first, "code");
    link_at(name, "desktop/bin/code");
    path(claude, home, "npm/lib/node_modules/@anthropic-ai/claude-code/bin/claude");
    claude_fixture(claude);
    path(name, home, "npm/lib/node_modules/@anthropic-ai/claude-code/package.json");
    content(name, "{\"name\":\"@anthropic-ai/claude-code\",\"version\":\"2.1.7\"}", 0600);
    path(name, first, "claude");
    link_at(name, claude);

    env("DISPLAY", "pass");
    env("WAYLAND_DISPLAY", "pass");
    refresh(registry, io, ARG_OK);
    const ArgRegistryProgram *codex = get(registry, "codex");
    assert(codex->view.executable == ARG_CHECK_PASSED && codex->path && codex->target);
    assert(strstr(codex->path, "/bin/codex.js") && strstr(codex->target, "/bin/codex"));
    assert(!strcmp(codex->version, "1.2.3"));
    assert(!strcmp(get(registry, "claude")->version, "2.1.7"));
    assert(dependency(registry, "codex", ARG_REGISTRY_SYSTEMD_RUN) == ARG_CHECK_FAILED);
    assert(dependency(registry, "codex", ARG_REGISTRY_XTERM) == ARG_CHECK_FAILED);
    const ArgRegistryDependency *xterm = dependency_info(registry, "codex", ARG_REGISTRY_XTERM);
    assert(xterm->presence == ARG_PROGRAM_ABSENT && xterm->reason == ARG_REGISTRY_NOT_FOUND);
    assert(dependency(registry, "codex", ARG_REGISTRY_NODE) == ARG_CHECK_FAILED);
    assert(dependency(registry, "codex", ARG_REGISTRY_X11) == ARG_CHECK_UNKNOWN);
    assert(dependency(registry, "vscode", ARG_REGISTRY_WAYLAND) == ARG_CHECK_UNKNOWN);
    const char *launch_path = NULL;
    assert(arg_registry_verified_path(registry, "codex", &launch_path) == ARG_OK && launch_path);
    assert(arg_registry_ready_path(registry, "codex", &launch_path) == ARG_UNAVAILABLE &&
           !launch_path);

    install_dependencies();
    install_probes();
    path(name, first, "xterm");
    assert(chmod(name, 0600) == 0);
    env("DISPLAY", "pass");
    refresh(registry, io, ARG_OK);
    xterm = dependency_info(registry, "claude", ARG_REGISTRY_XTERM);
    assert(xterm->presence == ARG_PROGRAM_PRESENT && xterm->state == ARG_CHECK_FAILED &&
           xterm->reason == ARG_REGISTRY_DEPENDENCY_MISSING);
    assert(chmod(name, 0700) == 0);
    env("DISPLAY", "reject");
    unsigned before = fd_count();
    refresh(registry, io, ARG_OK);
    assert(get(registry, "vscode")->view.runtime == ARG_CHECK_PASSED);
    assert(dependency(registry, "vscode", ARG_REGISTRY_X11) == ARG_CHECK_FAILED);
    assert(dependency(registry, "vscode", ARG_REGISTRY_WAYLAND) == ARG_CHECK_PASSED);
    assert(get(registry, "claude")->reason == ARG_REGISTRY_GUI_UNAVAILABLE);
    assert(get(registry, "codex")->reason == ARG_REGISTRY_DEPENDENCY_MISSING);
    xterm = dependency_info(registry, "codex", ARG_REGISTRY_XTERM);
    assert(xterm->presence == ARG_PROGRAM_PRESENT && xterm->state == ARG_CHECK_PASSED);

    path(name, first, "node");
    tool_fixture(name);
    env("DISPLAY", "pass");
    env("WAYLAND_DISPLAY", "reject");
    refresh(registry, io, ARG_OK);
    assert(get(registry, "codex")->view.runtime == ARG_CHECK_PASSED);
    assert(get(registry, "claude")->view.runtime == ARG_CHECK_PASSED);
    assert(get(registry, "vscode")->view.runtime == ARG_CHECK_PASSED);
    path(name, first, "node");
    assert(unlink(name) == 0);
    elf_fixture(name, 0700);
    refresh(registry, io, ARG_OK);
    assert(dependency(registry, "codex", ARG_REGISTRY_NODE) == ARG_CHECK_UNKNOWN);
    assert(get(registry, "claude")->view.runtime == ARG_CHECK_PASSED);

    manager_error = -ETIMEDOUT;
    refresh(registry, io, ARG_OK);
    assert(get(registry, "vscode")->view.runtime == ARG_CHECK_UNKNOWN);
    manager_error = -ECONNREFUSED;
    refresh(registry, io, ARG_OK);
    assert(get(registry, "vscode")->reason == ARG_REGISTRY_DEPENDENCY_MISSING);
    manager_error = -EHOSTUNREACH;
    refresh(registry, io, ARG_OK);
    assert(dependency(registry, "vscode", ARG_REGISTRY_USER_MANAGER) == ARG_CHECK_FAILED);
    manager_error = -EBADMSG;
    refresh(registry, io, ARG_OK);
    assert(dependency(registry, "vscode", ARG_REGISTRY_USER_MANAGER) == ARG_CHECK_UNKNOWN);
    manager_error = 0;
    manager_stalls = true;
    manager_waits = 0;
    struct timespec bus_start, bus_finish;
    assert(clock_gettime(CLOCK_MONOTONIC, &bus_start) == 0);
    refresh(registry, io, ARG_OK);
    assert(clock_gettime(CLOCK_MONOTONIC, &bus_finish) == 0);
    long elapsed_ms = (bus_finish.tv_sec - bus_start.tv_sec) * 1000L +
                      (bus_finish.tv_nsec - bus_start.tv_nsec) / 1000000L;
    assert(manager_waits > 0 && elapsed_ms >= 900 && elapsed_ms < 2500);
    assert(dependency(registry, "vscode", ARG_REGISTRY_USER_MANAGER) == ARG_CHECK_UNKNOWN);
    assert(!manager_handler && fd_count() == before);
    manager_stalls = false;

    const char *const probe_failures[] = {"timeout", "overflow", "signal"};
    for (size_t i = 0; i < sizeof(probe_failures) / sizeof(*probe_failures); ++i) {
        env("DISPLAY", probe_failures[i]);
        struct timespec start, finish;
        assert(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
        refresh(registry, io, ARG_OK);
        assert(clock_gettime(CLOCK_MONOTONIC, &finish) == 0);
        assert(finish.tv_sec - start.tv_sec < 4);
        assert(dependency(registry, "claude", ARG_REGISTRY_X11) == ARG_CHECK_UNKNOWN);
        assert(get(registry, "claude")->view.runtime == ARG_CHECK_UNKNOWN);
        children_reaped();
        assert(fd_count() == before);
    }

    env("DISPLAY", "reject");
    refresh(registry, io, ARG_OK);
    assert(get(registry, "vscode")->reason == ARG_REGISTRY_GUI_UNAVAILABLE);
    assert(strstr(get(registry, "vscode")->view.detail, "X11 connection failed"));
    env("DISPLAY", NULL);
    refresh(registry, io, ARG_OK);
    assert(strstr(get(registry, "vscode")->view.detail, "Wayland connection failed"));
    env("WAYLAND_DISPLAY", NULL);
    refresh(registry, io, ARG_OK);
    assert(strstr(get(registry, "vscode")->view.detail, "No GUI display is configured"));
    env("DISPLAY", "pass");
    path(swap_target, directory, "code");
    path(swap_from, directory, "node-probe-replacement");
    content(swap_from, "changed during Linux Node lookup", 0700);
    swap_during_node = true;
    refresh(registry, io, ARG_OK);
    assert(!swap_during_node && !swap_target[0]);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_REPLACED));
    assert(arg_registry_ready_path(registry, "vscode", &launch_path) == ARG_UNAVAILABLE);
    assert(unlink(get(registry, "codex")->target) == 0);
    path(name, home, "npm/lib/node_modules/@openai/codex-win32-x64/vendor/x86_64-pc-windows-msvc/bin/codex.exe");
    pe_fixture(name);
    refresh(registry, io, ARG_OK);
    assert(get(registry, "codex")->view.presence == ARG_PROGRAM_ABSENT);
    assert(candidate(get(registry, "codex"), ARG_REGISTRY_WINDOWS_NPM));
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    end_fixture();
}

typedef struct {
    ArgRegistryScan *scan;
    const ArgStateIo *io;
    ArgResult result;
} Work;

static void *collect_worker(void *arg)
{
    Work *work = arg;
    work->result = arg_registry_collect(work->scan, work->io);
    return NULL;
}

static void begin_with_cwd_pin(ArgRegistry *registry, ArgRegistryScan **scan, unsigned pins)
{
    owner_cwd_pins = 0;
    check_owner_io = true;
    assert(arg_registry_begin(registry, scan) == ARG_OK);
    check_owner_io = false;
    assert(owner_cwd_pins == pins);
}

static void publish_without_lookup(ArgRegistry *registry, ArgRegistryScan **scan,
                                   ArgResult expected)
{
    owner_cwd_pins = 0;
    check_owner_io = true;
    assert(arg_registry_publish(registry, scan) == expected);
    check_owner_io = false;
    assert(!*scan && owner_cwd_pins == 0);
}

static void install_path_chrome(char wrapper[PATH_MAX])
{
    char directory[PATH_MAX], name[PATH_MAX], source[PATH_MAX];
    path(directory, sys, "opt/google/chrome");
    create_chrome(directory);
    path(wrapper, directory, "google-chrome");
    path(name, first, "google-chrome-stable");
    link_at(name, wrapper);
    const char *const tools[] = {"readlink", "dirname", "cat"};
    for (size_t i = 0; i < sizeof(tools) / sizeof(*tools); ++i) {
        path(name, first, tools[i]);
        path(source, "/usr/bin", tools[i]);
        link_at(name, source);
    }
}

static void assert_candidate_at(const ArgRegistryProgram *program, const char *name,
                                ArgRegistryReason reason)
{
    for (size_t i = 0; i < program->candidate_count; ++i)
        if (!strcmp(program->candidates[i].path, name)) {
            assert(program->candidates[i].source == ARG_REGISTRY_SOURCE_PATH);
            assert(program->candidates[i].reason == reason);
            return;
        }
    assert(false && "expected PATH candidate diagnostic");
}

static void assert_chrome_path(ArgRegistry *registry, const char *wrapper, ArgRegistrySource source)
{
    const char *verified = NULL;
    assert(arg_registry_verified_path(registry, "chrome", &verified) == ARG_OK);
    assert(verified[0] == '/' && !strcmp(verified, wrapper));
    assert(get(registry, "chrome")->source == source);
}

static void test_relative_path_rejections(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    int saved = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(saved >= 0 && chdir(second) == 0);
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");
    char wrapper[PATH_MAX], locked[PATH_MAX], entry[PATH_MAX], good[PATH_MAX];
    char search[2 * PATH_MAX + 16];
    install_path_chrome(wrapper);
    path(good, first, "google-chrome-stable");
    path(locked, second, "locked");
    assert(mkdir(locked, 0000) == 0 && chmod(locked, 0000) == 0);
    struct stat info;
    assert(fstatat(AT_FDCWD, "locked/google-chrome-stable", &info, 0) < 0 && errno == EACCES);
    path(entry, locked, "google-chrome-stable");
    const char *const locked_paths[] = {"locked", locked};
    for (size_t i = 0; i < sizeof(locked_paths) / sizeof(*locked_paths); ++i) {
        assert(snprintf(search, sizeof(search), "%s:%s", locked_paths[i], first) > 0);
        env("PATH", search);
        refresh(registry, io, ARG_OK);
        assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
        const ArgRegistryProgram *chrome = get(registry, "chrome");
        assert_candidate_at(chrome, entry, ARG_REGISTRY_PERMISSION);
        assert_candidate_at(chrome, good, ARG_REGISTRY_REASON_NONE);
        const char *ready = NULL;
        assert(arg_registry_ready_path(registry, "chrome", &ready) == ARG_OK &&
               !strcmp(ready, wrapper));
    }
    env("PATH", "locked");
    refresh(registry, io, ARG_OK);
    assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_OFFICIAL);
    assert_candidate_at(get(registry, "chrome"), entry, ARG_REGISTRY_PERMISSION);
    assert(chmod(locked, 0700) == 0);

    char not_dir[PATH_MAX], rel_dir[PATH_MAX], codex[PATH_MAX], bad_codex[PATH_MAX];
    path(not_dir, second, "not-dir");
    content(not_dir, "not a directory", 0600);
    path(rel_dir, second, "tools");
    mkdirs(rel_dir);
    assert(snprintf(search, sizeof(search), "missing:not-dir:tools:%s", first) > 0);
    env("PATH", search);
    path(entry, rel_dir, "google-chrome-stable");
    path(not_dir, second, "not-dir/google-chrome-stable");
    assert(mkdir(entry, 0700) == 0);
    refresh(registry, io, ARG_OK);
    assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
    assert_candidate_at(get(registry, "chrome"), not_dir, ARG_REGISTRY_FILE_TYPE);
    assert_candidate_at(get(registry, "chrome"), entry, ARG_REGISTRY_FILE_TYPE);
    assert(rmdir(entry) == 0);
    link_at(entry, "missing-target");
    refresh(registry, io, ARG_OK);
    assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
    assert_candidate_at(get(registry, "chrome"), entry, ARG_REGISTRY_BROKEN_LINK);
    assert(unlink(entry) == 0);
    link_at(entry, wrapper);
    refresh(registry, io, ARG_OK);
    assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
    assert_candidate_at(get(registry, "chrome"), entry, ARG_REGISTRY_REASON_NONE);
    const ArgRegistryProgram *selected = get(registry, "chrome");
    assert(!strcmp(selected->candidates[selected->candidate_count - 1].path, entry));
    assert(unlink(entry) == 0);
    content(entry, "not an executable format", 0700);
    refresh(registry, io, ARG_OK);
    assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
    assert_candidate_at(get(registry, "chrome"), entry, ARG_REGISTRY_FORMAT);

    path(bad_codex, rel_dir, "codex");
    path(codex, first, "codex");
    content(bad_codex, "not an executable format", 0700);
    codex_fixture(codex, 0600);
    assert(snprintf(search, sizeof(search), "tools:%s", first) > 0);
    env("PATH", search);
    refresh(registry, io, ARG_OK);
    assert_candidate_at(get(registry, "codex"), bad_codex, ARG_REGISTRY_FORMAT);
    assert_candidate_at(get(registry, "codex"), codex, ARG_REGISTRY_PERMISSION);
    ArgProgramView view;
    assert(arg_registry_current_view(registry, "codex", &view) == ARG_OK &&
           view.presence == ARG_PROGRAM_PRESENT && view.issue == ARG_PROGRAM_ISSUE_NO_EXEC_PERMISSION);
    assert(chmod(codex, 0700) == 0);
    refresh(registry, io, ARG_OK);
    const char *verified = NULL;
    assert(arg_registry_verified_path(registry, "codex", &verified) == ARG_OK &&
           !strcmp(verified, codex));
    assert(fchdir(saved) == 0 && close(saved) == 0);
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    children_reaped();
    end_fixture();
}

static void assert_ready_path(ArgRegistry *registry, const char *id, const char *expected)
{
    const char *verified = NULL, *ready = NULL;
    assert(arg_registry_verified_path(registry, id, &verified) == ARG_OK &&
           !strcmp(verified, expected));
    assert(arg_registry_ready_path(registry, id, &ready) == ARG_OK && !strcmp(ready, expected));
}

static void assert_inspection_blocked(ArgRegistry *registry, const char *id)
{
    const char *value = "sentinel";
    const ArgRegistryProgram *program = get(registry, id);
    assert(program->view.executable == ARG_CHECK_UNKNOWN &&
           program->reason == ARG_REGISTRY_INSPECTION_FAILED);
    assert(arg_registry_verified_path(registry, id, &value) == ARG_UNAVAILABLE && !value);
    assert(arg_registry_ready_path(registry, id, &value) == ARG_UNAVAILABLE && !value);
}

static void test_file_identity_checks(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    int saved = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(saved >= 0);
    create_npm_codex();
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");
    char native[PATH_MAX], npm[PATH_MAX], npm_link[PATH_MAX], node[PATH_MAX], claude[PATH_MAX];
    path(native, first, "codex");
    path(npm, home, "npm/lib/node_modules/@openai/codex/bin/codex.js");
    path(npm_link, second, "codex");
    path(node, first, "node");
    path(claude, first, "claude");
    codex_fixture(native, 0700);
    tool_fixture(node);
    claude_fixture(claude);
    unsigned before = fd_count();
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", native);
    struct stat original, current;
    assert(stat(native, &original) == 0);

    /* Fail the second fstat on this inode, after obtaining the initial stamp. */
    inject_stat(native, NULL, 1, EIO, 1, false);
    refresh(registry, io, ARG_OK);
    assert(stat_fault.seen == 2);
    finish_stat_fault(1);
    assert(stat(native, &current) == 0 && original.st_dev == current.st_dev &&
           original.st_ino == current.st_ino);
    assert_inspection_blocked(registry, "codex");
    assert_candidate_at(get(registry, "codex"), native, ARG_REGISTRY_INSPECTION_FAILED);
    assert(!candidate(get(registry, "codex"), ARG_REGISTRY_REPLACED));
    assert_ready_path(registry, "claude", claude);

    inject_stat(native, NULL, 1, EIO, 4, false);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        refresh(registry, io, ARG_OK);
        assert_inspection_blocked(registry, "codex");
        assert_ready_path(registry, "claude", claude);
    }
    finish_stat_fault(2);
    inject_stat(native, NULL, 1, EINTR, 1, false);
    refresh(registry, io, ARG_OK);
    finish_stat_fault(1);
    assert_ready_path(registry, "codex", native);
    inject_stat(native, NULL, 1, ENOMEM, 1, false);
    refresh(registry, io, ARG_FAILED);
    finish_stat_fault(1);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_RESOURCES);
    const char *ready = NULL;
    assert(arg_registry_ready_path(registry, "claude", &ready) == ARG_UNAVAILABLE && !ready);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", native);

    /* This error is on the runtime-final executable recheck. A retry or a
     * fallthrough to the npm candidate would incorrectly publish Ready. */
    inject_stat(native, NULL, 0, EIO, 1, true);
    refresh(registry, io, ARG_OK);
    finish_stat_fault(1);
    assert_inspection_blocked(registry, "codex");
    assert_candidate_at(get(registry, "codex"), native, ARG_REGISTRY_INSPECTION_FAILED);
    assert_ready_path(registry, "claude", claude);

    assert(chdir(first) == 0);
    char search[3 * PATH_MAX + 16];
    char encountered[PATH_MAX];
    path(encountered, first, "./codex");
    assert(snprintf(search, sizeof(search), ".:%s:%s", second, first) > 0);
    env("PATH", search);
    inject_stat(native, NULL, 1, EIO, 1, false);
    refresh(registry, io, ARG_OK);
    finish_stat_fault(1);
    assert_inspection_blocked(registry, "codex");
    assert_candidate_at(get(registry, "codex"), encountered, ARG_REGISTRY_INSPECTION_FAILED);
    inject_stat(first, "./codex", 0, EIO, 1, true);
    refresh(registry, io, ARG_OK);
    finish_stat_fault(1);
    assert_inspection_blocked(registry, "codex");
    assert_candidate_at(get(registry, "codex"), encountered, ARG_REGISTRY_INSPECTION_FAILED);
    assert_ready_path(registry, "claude", claude);
    assert(fchdir(saved) == 0);
    assert(snprintf(search, sizeof(search), "%s:%s", first, second) > 0);
    env("PATH", search);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", native);

    path(swap_from, first, "replacement");
    codex_fixture(swap_from, 0700);
    strcpy(swap_target, native);
    refresh(registry, io, ARG_OK);
    assert(!swap_target[0] && stat(native, &current) == 0 && current.st_ino != original.st_ino);
    assert_candidate_at(get(registry, "codex"), native, ARG_REGISTRY_REPLACED);
    assert_ready_path(registry, "codex", npm);
    assert(unlink(npm_link) == 0);
    const ino_t previous = current.st_ino;
    content(swap_from, "now an invalid executable", 0700);
    strcpy(swap_target, native);
    refresh(registry, io, ARG_OK);
    assert(!swap_target[0] && stat(native, &current) == 0 && current.st_ino != previous);
    assert_candidate_at(get(registry, "codex"), native, ARG_REGISTRY_REPLACED);
    assert(arg_registry_verified_path(registry, "codex", &ready) == ARG_UNAVAILABLE && !ready);
    assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_UNAVAILABLE && !ready);
    assert_ready_path(registry, "claude", claude);
    assert(fd_count() == before && close(saved) == 0);
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    children_reaped();
    end_fixture();
}

static void test_elf_reads(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    int saved = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(saved >= 0);
    create_npm_codex();
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");
    char native[PATH_MAX], npm[PATH_MAX], node[PATH_MAX], claude[PATH_MAX];
    char absolute[3 * PATH_MAX + 16], mixed[2 * PATH_MAX + 16];
    path(native, first, "lead/codex");
    path(npm, home, "npm/lib/node_modules/@openai/codex/bin/codex.js");
    path(node, first, "node");
    path(claude, first, "claude");
    codex_fixture(native, 0700);
    tool_fixture(node);
    claude_fixture(claude);
    assert(snprintf(absolute, sizeof(absolute), "%s/lead:%s:%s", first, second, first) > 0);
    assert(snprintf(mixed, sizeof(mixed), "lead:%s:%s", second, first) > 0);
    int image = open(native, O_RDONLY | O_CLOEXEC);
    Elf64_Ehdr header;
    Elf64_Phdr segment;
    assert(image >= 0 && __real_pread(image, &header, sizeof(header), 0) == sizeof(header));
    assert(__real_pread(image, &segment, sizeof(segment), header.e_phoff) == sizeof(segment));
    size_t interpreter_size = 0;
    off_t interpreter_offset = 0;
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr ph;
        off_t offset = header.e_phoff + i * sizeof(ph);
        assert(__real_pread(image, &ph, sizeof(ph), offset) == sizeof(ph));
        if (ph.p_type == PT_INTERP) {
            interpreter_size = ph.p_filesz;
            interpreter_offset = ph.p_offset;
        }
    }
    assert(interpreter_size > 1 && close(image) == 0);
    unsigned before = fd_count();
    env("PATH", absolute);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", native);

    /* A named candidate is blocked identically with an absolute or relative PATH. */
    assert(chdir(first) == 0);
    const char *const paths[] = {absolute, mixed};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        env("PATH", paths[i]);
        inject_read(native, 0, sizeof(header), READ_ERRNO, EIO, 1);
        refresh(registry, io, ARG_OK);
        finish_read_fault(1);
        assert_inspection_blocked(registry, "codex");
        assert_candidate_at(get(registry, "codex"), native, ARG_REGISTRY_INSPECTION_FAILED);
        assert_ready_path(registry, "claude", claude);
        inject_read(native, header.e_phoff, sizeof(segment), READ_ERRNO, EIO, 1);
        refresh(registry, io, ARG_OK);
        finish_read_fault(1);
        assert_inspection_blocked(registry, "codex");
    }
    inject_read(native, 0, sizeof(header), READ_ERRNO, EINTR, 2);
    refresh(registry, io, ARG_OK);
    finish_read_fault(2);
    assert_ready_path(registry, "codex", native);
    inject_read(native, header.e_phoff, sizeof(segment), READ_PARTIAL, 0, 1);
    refresh(registry, io, ARG_OK);
    finish_read_fault(1);
    assert_ready_path(registry, "codex", native);
    assert(chmod(native, 0100) == 0);
    refresh(registry, io, ARG_OK);
    assert_inspection_blocked(registry, "codex");
    assert(chmod(native, 0700) == 0);
    inject_read(native, 0, sizeof(header), READ_TRUNCATE, 0, 1);
    refresh(registry, io, ARG_OK);
    finish_read_fault(1);
    assert_inspection_blocked(registry, "codex");
    assert_candidate_at(get(registry, "codex"), native, ARG_REGISTRY_INSPECTION_FAILED);
    const char *ready = NULL;
    assert_ready_path(registry, "claude", claude);
    codex_fixture(native, 0700);

    enum { DEPTH = 47 };
    char component[101];
    memset(component, 'e', sizeof(component) - 1);
    component[sizeof(component) - 1] = '\0';
    int chain[DEPTH + 1];
    chain[0] = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(chain[0] >= 0);
    for (unsigned i = 0; i < DEPTH; ++i) {
        assert(mkdirat(chain[i], component, 0700) == 0);
        chain[i + 1] = openat(chain[i], component, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        assert(chain[i + 1] >= 0);
    }
    int deep = chain[DEPTH];
    assert(mkdirat(deep, "lead", 0700) == 0);
    assert(linkat(AT_FDCWD, native, deep, "lead/codex", 0) == 0 && fchdir(deep) == 0);
    char *long_cwd = __real_getcwd(NULL, 0);
    assert(long_cwd && strlen(long_cwd) > PATH_MAX);
    free(long_cwd);
    env("PATH", mixed);
    refresh(registry, io, ARG_OK);
    assert_inspection_blocked(registry, "codex");
    assert_ready_path(registry, "claude", claude);

    const struct {
        off_t offset;
        size_t size;
        ReadFault action;
        int error;
        unsigned count;
    } faults[] = {
        {0, sizeof(header), READ_ERRNO, EIO, 1},
        {header.e_phoff, sizeof(segment), READ_ERRNO, EIO, 1},
        {interpreter_offset, interpreter_size, READ_ERRNO, EIO, 1},
        {0, sizeof(header), READ_ERRNO, EIO, 4},
        {0, sizeof(header), READ_EOF, 0, 1},
        {0, sizeof(header), READ_TRUNCATE, 0, 1},
    };
    for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); ++i) {
        unsigned open_before = fd_count();
        inject_read(native, faults[i].offset, faults[i].size, faults[i].action,
                    faults[i].error, faults[i].count);
        refresh(registry, io, ARG_OK);
        assert_inspection_blocked(registry, "codex");
        assert_ready_path(registry, "claude", claude);
        if (faults[i].count > 1) {
            refresh(registry, io, ARG_OK);
            assert_inspection_blocked(registry, "codex");
            assert_ready_path(registry, "claude", claude);
        }
        finish_read_fault(faults[i].count > 1 ? 2 : 1);
        children_reaped();
        assert(fd_count() == open_before);
    }
    codex_fixture(native, 0700);
    refresh(registry, io, ARG_OK);
    assert_inspection_blocked(registry, "codex");

    inject_read(native, 0, sizeof(header), READ_ERRNO, ENOMEM, 1);
    refresh(registry, io, ARG_FAILED);
    finish_read_fault(1);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_RESOURCES);
    assert(arg_registry_ready_path(registry, "claude", &ready) == ARG_UNAVAILABLE && !ready);
    refresh(registry, io, ARG_OK);
    assert_inspection_blocked(registry, "codex");
    assert_ready_path(registry, "claude", claude);

    /* Stable malformed magic, a truncated ELF and an invalid loader-table header
     * each allow the later verified npm installation. */
    content(native, "not an ELF image", 0700);
    inject_stat(native, NULL, 0, EIO, 1, false);
    refresh(registry, io, ARG_OK);
    finish_stat_fault(1);
    assert_inspection_blocked(registry, "codex");
    assert_ready_path(registry, "claude", claude);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", npm);
    codex_fixture(native, 0700);
    assert(truncate(native, EI_NIDENT) == 0);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", npm);
    codex_fixture(native, 0700);
    uint16_t bad_entry_size = 0;
    image = open(native, O_WRONLY | O_CLOEXEC);
    assert(image >= 0 && pwrite(image, &bad_entry_size, sizeof(bad_entry_size),
                               offsetof(Elf64_Ehdr, e_phentsize)) == sizeof(bad_entry_size) &&
           close(image) == 0);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", npm);
    assert(unlinkat(deep, "lead/codex", 0) == 0 && unlinkat(deep, "lead", AT_REMOVEDIR) == 0);
    assert(fchdir(saved) == 0);
    for (unsigned i = DEPTH; i > 0; --i)
        assert(close(chain[i]) == 0 && unlinkat(chain[i - 1], component, AT_REMOVEDIR) == 0);
    assert(close(chain[0]) == 0);
    env("PATH", absolute);
    refresh(registry, io, ARG_OK);
    assert_candidate_at(get(registry, "codex"), native, ARG_REGISTRY_FORMAT);
    assert_ready_path(registry, "codex", npm);
    codex_fixture(native, 0700);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "codex", native);
    assert(fd_count() == before);
    assert(close(saved) == 0);
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    children_reaped();
    end_fixture();
}

static void test_required_evidence_reads(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    unsigned before = fd_count();
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");
    char chrome[PATH_MAX], payload[PATH_MAX], release[PATH_MAX], name[PATH_MAX];
    char code[PATH_MAX], cli[PATH_MAX], product[PATH_MAX], package[PATH_MAX];
    install_path_chrome(chrome);
    path(payload, sys, "opt/google/chrome/chrome");
    path(release, apps, "vscode/one");
    create_vscode(release);
    path(name, apps, "vscode/current");
    link_at(name, "one");
    path(code, release, "code");
    path(cli, release, "resources/app/out/cli.js");
    path(product, release, "resources/app/product.json");
    path(package, release, "resources/app/package.json");
    path(name, second, "desktop");
    create_vscode(name);
    path(name, second, "code");
    link_at(name, "desktop/bin/code");
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "vscode", code);
    assert_ready_path(registry, "chrome", chrome);
    const char *const stamps[] = {product, cli};
    for (size_t i = 0; i < sizeof(stamps) / sizeof(*stamps); ++i) {
        inject_stat(stamps[i], NULL, 0, EIO, 1, true);
        refresh(registry, io, ARG_OK);
        finish_stat_fault(1);
        assert_inspection_blocked(registry, "vscode");
        const ArgRegistryProgram *vscode = get(registry, "vscode");
        assert(vscode->candidate_count == 1 &&
               vscode->candidates[0].source == ARG_REGISTRY_SOURCE_MANAGED &&
               vscode->candidates[0].reason == ARG_REGISTRY_INSPECTION_FAILED);
        assert_ready_path(registry, "chrome", chrome);
    }
    inject_stat(release, "code", 0, EIO, 1, false);
    refresh(registry, io, ARG_OK);
    finish_stat_fault(1);
    assert_inspection_blocked(registry, "vscode");
    assert_ready_path(registry, "chrome", chrome);
    inject_stat(apps, NULL, 0, EIO, 1, true);
    refresh(registry, io, ARG_FAILED);
    finish_stat_fault(1);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_ROOT_FAILED);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "vscode", code);
    assert_ready_path(registry, "chrome", chrome);

    struct stat info;
    assert(stat(chrome, &info) == 0 && info.st_size > EI_NIDENT);
    inject_read(chrome, 0, info.st_size, READ_ERRNO, EIO, 1);
    refresh(registry, io, ARG_OK);
    finish_read_fault(1);
    assert_inspection_blocked(registry, "chrome");
    assert_ready_path(registry, "vscode", code);
    assert(stat(payload, &info) == 0 && info.st_size > (off_t)sizeof(Elf64_Ehdr));
    inject_read(payload, 0, sizeof(Elf64_Ehdr), READ_ERRNO, EIO, 1);
    refresh(registry, io, ARG_OK);
    finish_read_fault(1);
    assert_inspection_blocked(registry, "chrome");

    inject_read(product, 0, 0, READ_ERRNO, EIO, 1);
    refresh(registry, io, ARG_OK);
    finish_read_fault(1);
    assert_inspection_blocked(registry, "vscode");
    assert_ready_path(registry, "chrome", chrome);
    assert(chmod(cli, 0000) == 0);
    refresh(registry, io, ARG_OK);
    assert_inspection_blocked(registry, "vscode");
    assert(chmod(cli, 0600) == 0);
    inject_read(package, 0, 0, READ_ERRNO, EIO, 1);
    refresh(registry, io, ARG_OK);
    finish_read_fault(1);
    assert_ready_path(registry, "vscode", code);
    assert(!get(registry, "vscode")->version);
    refresh(registry, io, ARG_OK);
    assert_ready_path(registry, "vscode", code);
    assert(!strcmp(get(registry, "vscode")->version, "1.148.0"));

    create_npm_codex();
    path(name, home, "npm/lib/node_modules/@openai/codex/package.json");
    inject_read(name, 0, 0, READ_ERRNO, EIO, 1);
    refresh(registry, io, ARG_OK);
    finish_read_fault(1);
    assert_inspection_blocked(registry, "codex");
    assert_ready_path(registry, "vscode", code);
    assert(fd_count() == before);
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    children_reaped();
    end_fixture();
}

static void test_cwd_snapshot(void)
{
    ArgStateIo *io = start_fixture();
    ArgRegistry *registry = new_registry();
    int saved = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(saved >= 0);
    unsigned before = fd_count();
    char absolute[PATH_MAX], relative[PATH_MAX], deleted[PATH_MAX], claude[PATH_MAX];
    path(absolute, first, "codex");
    path(relative, first, "tools/codex");
    path(deleted, root, "deleted");
    path(claude, first, "claude");
    codex_fixture(absolute, 0700);
    codex_fixture(relative, 0700);
    claude_fixture(claude);
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");
    ArgRegistryScan *scan = NULL;
    begin_with_cwd_pin(registry, &scan, 0);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(!strcmp(get(registry, "codex")->path, absolute));

    assert(mkdir(deleted, 0700) == 0 && chdir(deleted) == 0 && rmdir(deleted) == 0);
    begin_with_cwd_pin(registry, &scan, 0);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(!strcmp(get(registry, "codex")->path, absolute));

    assert(fchdir(saved) == 0);

    /* Create a cwd whose absolute spelling exceeds the kernel syscall limit. */
    enum { DEPTH = 44 };
    char component[101];
    memset(component, 'd', sizeof(component) - 1);
    component[sizeof(component) - 1] = '\0';
    int chain[DEPTH + 1];
    chain[0] = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(chain[0] >= 0);
    for (unsigned i = 0; i < DEPTH; ++i) {
        assert(mkdirat(chain[i], component, 0700) == 0);
        chain[i + 1] = openat(chain[i], component, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        assert(chain[i + 1] >= 0);
    }
    assert(fchdir(chain[DEPTH]) == 0);
    char *long_cwd = __real_getcwd(NULL, 0);
    assert(long_cwd && strlen(long_cwd) > PATH_MAX);
    free(long_cwd);
    begin_with_cwd_pin(registry, &scan, 0);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(!strcmp(get(registry, "codex")->path, absolute));

    char search_path[2 * PATH_MAX + 16];
    const char *ready = NULL;
    assert(snprintf(search_path, sizeof(search_path), "%s:tools:", first) > 0);
    env("PATH", search_path);
    begin_with_cwd_pin(registry, &scan, 1);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_OK &&
           !strcmp(ready, absolute));
    assert(mkdirat(chain[DEPTH], "tools", 0700) == 0);
    assert(snprintf(search_path, sizeof(search_path), "tools::%s", first) > 0);
    env("PATH", search_path);
    begin_with_cwd_pin(registry, &scan, 1);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_OK &&
           !strcmp(ready, absolute));
    char wrapper[PATH_MAX], bad_format[PATH_MAX], non_exec[PATH_MAX];
    install_path_chrome(wrapper);
    path(bad_format, root, "bad-format");
    path(non_exec, root, "non-executable");
    content(bad_format, "not an executable format", 0700);
    elf_fixture(non_exec, 0600);
    const char chrome_entry[] = "tools/google-chrome-stable";
    int deep = chain[DEPTH];
    assert(mkdirat(deep, chrome_entry, 0700) == 0);
    /* The tool lookup must be able to skip these relative entries too. */
    assert(mkdirat(deep, "tools/dirname", 0700) == 0);
    refresh(registry, io, ARG_OK);
    assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
    assert(arg_registry_ready_path(registry, "chrome", &ready) == ARG_OK);
    assert(unlinkat(deep, chrome_entry, AT_REMOVEDIR) == 0);
    assert(unlinkat(deep, "tools/dirname", AT_REMOVEDIR) == 0);
    assert(symlinkat("does-not-exist", deep, chrome_entry) == 0);
    assert(symlinkat("does-not-exist", deep, "tools/dirname") == 0);
    refresh(registry, io, ARG_OK);
    assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
    assert(arg_registry_ready_path(registry, "chrome", &ready) == ARG_OK);
    assert(unlinkat(deep, chrome_entry, 0) == 0);
    assert(unlinkat(deep, "tools/dirname", 0) == 0);
    const char *const bad_files[] = {bad_format, non_exec};
    for (size_t i = 0; i < sizeof(bad_files) / sizeof(*bad_files); ++i) {
        assert(linkat(AT_FDCWD, bad_files[i], deep, chrome_entry, 0) == 0);
        refresh(registry, io, ARG_OK);
        assert_chrome_path(registry, wrapper, ARG_REGISTRY_SOURCE_PATH);
        assert(arg_registry_ready_path(registry, "chrome", &ready) == ARG_OK);
        assert(unlinkat(deep, chrome_entry, 0) == 0);
    }
    assert(symlinkat(wrapper, deep, chrome_entry) == 0);
    refresh(registry, io, ARG_OK);
    assert(get(registry, "chrome")->view.executable == ARG_CHECK_UNKNOWN);
    assert(arg_registry_verified_path(registry, "chrome", &ready) == ARG_UNAVAILABLE);
    assert(arg_registry_ready_path(registry, "claude", &ready) == ARG_OK);
    assert(unlinkat(deep, chrome_entry, 0) == 0);
    assert(chmod(non_exec, 0100) == 0);
    assert(linkat(AT_FDCWD, non_exec, deep, chrome_entry, 0) == 0);
    refresh(registry, io, ARG_OK);
    assert(get(registry, "chrome")->view.executable == ARG_CHECK_UNKNOWN);
    assert(arg_registry_verified_path(registry, "chrome", &ready) == ARG_UNAVAILABLE);
    assert(arg_registry_ready_path(registry, "claude", &ready) == ARG_OK);
    assert(unlinkat(deep, chrome_entry, 0) == 0);
    const char *const relative_entries[] = {"tools/codex", "codex"};
    for (size_t i = 0; i < sizeof(relative_entries) / sizeof(*relative_entries); ++i) {
        assert(linkat(AT_FDCWD, absolute, chain[DEPTH], relative_entries[i], 0) == 0);
        begin_with_cwd_pin(registry, &scan, 1);
        assert(arg_registry_collect(scan, io) == ARG_OK);
        publish_without_lookup(registry, &scan, ARG_OK);
        const ArgRegistryProgram *program = get(registry, "codex");
        assert(program->view.presence == ARG_PROGRAM_PRESENCE_UNKNOWN &&
               program->view.executable == ARG_CHECK_UNKNOWN &&
               program->reason == ARG_REGISTRY_INSPECTION_FAILED);
        assert(arg_registry_verified_path(registry, "codex", &ready) == ARG_UNAVAILABLE);
        assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_UNAVAILABLE);
        assert(arg_registry_ready_path(registry, "claude", &ready) == ARG_OK &&
               !strcmp(ready, claude));
        assert(unlinkat(chain[DEPTH], relative_entries[i], 0) == 0);
    }
    assert(unlinkat(chain[DEPTH], "tools", AT_REMOVEDIR) == 0);
    assert(fchdir(saved) == 0);
    for (unsigned i = DEPTH; i > 0; --i) {
        assert(close(chain[i]) == 0 && unlinkat(chain[i - 1], component, AT_REMOVEDIR) == 0);
    }
    assert(close(chain[0]) == 0);

    static const char *const search[] = {"tools::", ":tools"};
    const char *expected[] = {relative, absolute};
    for (size_t i = 0; i < sizeof(search) / sizeof(*search); ++i) {
        assert(chdir(first) == 0);
        env("PATH", search[i]);
        begin_with_cwd_pin(registry, &scan, 1);
        assert(fd_count() == before + 1);
        assert(chdir(second) == 0);
        env("PATH", second);
        Work work = {scan, io, ARG_FAILED};
        pthread_t thread;
        assert(pthread_create(&thread, NULL, collect_worker, &work) == 0);
        assert(pthread_join(thread, NULL) == 0 && work.result == ARG_OK);
        publish_without_lookup(registry, &scan, ARG_OK);
        assert(!strcmp(get(registry, "codex")->path, expected[i]) && fd_count() == before);
    }

    char renamed[PATH_MAX], renamed_codex[PATH_MAX];
    path(renamed, root, "renamed");
    assert(mkdir(deleted, 0700) == 0 && chdir(deleted) == 0);
    path(renamed_codex, deleted, "codex");
    codex_fixture(renamed_codex, 0700);
    env("PATH", ".");
    begin_with_cwd_pin(registry, &scan, 1);
    assert(fchdir(saved) == 0 && rename(deleted, renamed) == 0);
    assert(mkdir(deleted, 0700) == 0);
    codex_fixture(renamed_codex, 0700);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    char metadata[PATH_MAX];
    path(metadata, deleted, "codex-package.json");
    assert(unlink(metadata) == 0);
    assert(unlink(renamed_codex) == 0 && rmdir(deleted) == 0);
    path(renamed_codex, renamed, "codex");
    assert(!strcmp(get(registry, "codex")->path, renamed_codex));
    assert(fd_count() == before);

    assert(snprintf(search_path, sizeof(search_path), ".:%s", first) > 0);
    env("PATH", search_path);
    assert(mkdir(deleted, 0700) == 0 && chdir(deleted) == 0);
    begin_with_cwd_pin(registry, &scan, 1);
    assert(fchdir(saved) == 0 && rmdir(deleted) == 0);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_OK &&
           !strcmp(ready, absolute));
    assert(fd_count() == before);

    deny_cwd_pin = true;
    assert(snprintf(search_path, sizeof(search_path), "%s:.", first) > 0);
    env("PATH", search_path);
    begin_with_cwd_pin(registry, &scan, 1);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_OK &&
           !strcmp(ready, absolute));
    assert(snprintf(search_path, sizeof(search_path), ".:%s", first) > 0);
    env("PATH", search_path);
    begin_with_cwd_pin(registry, &scan, 1);
    deny_cwd_pin = false;
    assert(arg_registry_collect(scan, io) == ARG_OK);
    publish_without_lookup(registry, &scan, ARG_OK);
    assert(get(registry, "codex")->view.executable == ARG_CHECK_UNKNOWN);
    assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_UNAVAILABLE);
    assert(fd_count() == before);

    for (unsigned i = 0; i < 16; ++i) {
        begin_with_cwd_pin(registry, &scan, 1);
        assert(arg_registry_cancel(registry, arg_registry_status(registry).attempt) == ARG_OK);
        assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_UNAVAILABLE);
        if (i % 2)
            assert(arg_registry_collect(scan, io) == ARG_OK);
        publish_without_lookup(registry, &scan, ARG_UNAVAILABLE);
        children_reaped();
        assert(fd_count() == before);
    }
    begin_with_cwd_pin(registry, &scan, 1);
    publish_without_lookup(registry, &scan, ARG_FAILED);
    assert(fd_count() == before);

    struct rlimit fd_limit, saved_limit;
    assert(getrlimit(RLIMIT_NOFILE, &saved_limit) == 0);
    fd_limit = saved_limit;
    fd_limit.rlim_cur = 3;
    assert(setrlimit(RLIMIT_NOFILE, &fd_limit) == 0);
    assert(arg_registry_begin(registry, &scan) == ARG_FAILED && !scan);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_RESOURCES);
    assert(setrlimit(RLIMIT_NOFILE, &saved_limit) == 0 && fd_count() == before);

    uint64_t generation = arg_registry_status(registry).generation;
    for (unsigned i = 0; i < 16; ++i) {
        begin_with_cwd_pin(registry, &scan, 1);
        assert(arg_registry_collect(scan, io) == ARG_OK);
        publish_without_lookup(registry, &scan, ARG_OK);
        ArgRegistryStatus status = arg_registry_status(registry);
        assert(status.generation > generation && status.generation == status.attempt);
        generation = status.generation;
        assert(arg_registry_ready_path(registry, "codex", &ready) == ARG_OK);
        children_reaped();
        assert(fd_count() == before);
    }
    assert(close(saved) == 0);
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    children_reaped();
    end_fixture();
}

static void test_publication(void)
{
    ArgStateIo *io = start_fixture();
    unsigned before = fd_count();
    ArgRegistry *registry = new_registry();
    refresh(registry, io, ARG_OK);
    uint64_t generation = arg_registry_status(registry).generation;
    const char *path_result = "sentinel";
    assert(arg_registry_ready_path(registry, "vscode", &path_result) == ARG_UNAVAILABLE &&
           !path_result);
    char release[PATH_MAX], current[PATH_MAX];
    path(release, apps, "vscode/releases/one");
    path(current, apps, "vscode/current");
    create_vscode(release);
    link_at(current, "releases/one");
    install_dependencies();
    install_probes();
    env("DISPLAY", "pass");

    ArgRegistryScan *scan = NULL, *duplicate = NULL;
    assert(arg_registry_begin(registry, &scan) == ARG_OK);
    assert(arg_registry_begin(registry, &duplicate) == ARG_BUSY && !duplicate);
    ArgRegistry *foreign = new_registry();
    assert(arg_registry_publish(foreign, &scan) == ARG_INVALID && scan);
    arg_registry_destroy(foreign);
    Work work = {scan, io, ARG_FAILED};
    pthread_t worker;
    assert(pthread_create(&worker, NULL, collect_worker, &work) == 0);
    ArgProgramView view;
    assert(arg_registry_current_view(registry, "vscode", &view) == ARG_OK);
    assert(view.presence == ARG_PROGRAM_PRESENCE_UNKNOWN && view.runtime == ARG_CHECK_UNKNOWN);
    assert(pthread_join(worker, NULL) == 0 && work.result == ARG_OK);
    assert(arg_registry_collect(scan, io) == ARG_INVALID);
    assert(arg_registry_publish(registry, &scan) == ARG_OK && !scan);
    assert(arg_registry_publish(registry, &scan) == ARG_INVALID);
    assert(arg_registry_status(registry).generation > generation);
    assert(arg_registry_ready_path(registry, "vscode", &path_result) == ARG_OK);
    assert(path_result[0] == '/');
    char *copy = strdup(path_result);
    assert(copy);
    const ArgRegistryProgram *borrowed = get(registry, "vscode");
    const ArgRegistryDependency *dependencies = borrowed->dependencies;
    uint64_t good = arg_registry_status(registry).generation;

    fail_allocation = true;
    assert(arg_registry_begin(registry, &scan) == ARG_FAILED && !scan);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_RESOURCES);
    assert(get(registry, "vscode") == borrowed);

    assert(arg_registry_begin(registry, &scan) == ARG_OK);
    assert(arg_registry_verified_path(registry, "vscode", &path_result) == ARG_UNAVAILABLE &&
           !path_result);
    assert(arg_registry_ready_path(registry, "vscode", &path_result) == ARG_UNAVAILABLE);
    fail_allocation = true;
    assert(arg_registry_collect(scan, io) == ARG_FAILED);
    assert(arg_registry_publish(registry, &scan) == ARG_FAILED && !scan);
    assert(arg_registry_status(registry).generation == good &&
           arg_registry_status(registry).reason == ARG_REGISTRY_RESOURCES);
    assert(arg_registry_current_view(registry, "vscode", &view) == ARG_OK &&
           view.issue == ARG_PROGRAM_ISSUE_DISCOVERY_FAILED && view.runtime == ARG_CHECK_UNKNOWN);
    assert(get(registry, "vscode") == borrowed && borrowed->dependencies == dependencies &&
           !strcmp(borrowed->path, copy));
    assert(arg_registry_ready_path(registry, "vscode", &path_result) == ARG_UNAVAILABLE);

    struct rlimit saved, limit;
    assert(getrlimit(RLIMIT_NOFILE, &saved) == 0);
    limit = saved;
    limit.rlim_cur = 3;
    assert(arg_registry_begin(registry, &scan) == ARG_OK);
    assert(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    assert(arg_registry_collect(scan, io) == ARG_FAILED);
    assert(setrlimit(RLIMIT_NOFILE, &saved) == 0);
    assert(arg_registry_publish(registry, &scan) == ARG_FAILED);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_RESOURCES);

    manager_error = -ENOMEM; /* Fail after successful path and metadata discovery. */
    refresh(registry, io, ARG_FAILED);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_RESOURCES);
    assert(get(registry, "vscode") == borrowed && fd_count() == before);
    manager_error = 0;

    assert(arg_registry_begin(registry, &scan) == ARG_OK);
    assert(arg_registry_publish(registry, &scan) == ARG_FAILED);
    assert(arg_registry_status(registry).reason == ARG_REGISTRY_CANCELLED);
    assert(arg_registry_begin(registry, &scan) == ARG_OK);
    assert(arg_registry_collect(scan, io) == ARG_OK);
    uint64_t attempt = arg_registry_status(registry).attempt;
    assert(arg_registry_cancel(registry, attempt + 1) == ARG_UNAVAILABLE);
    assert(arg_registry_cancel(registry, attempt) == ARG_OK);
    assert(arg_registry_begin(registry, &duplicate) == ARG_OK);
    assert(arg_registry_publish(registry, &scan) == ARG_UNAVAILABLE && !scan);
    assert(arg_registry_status(registry).state == ARG_REGISTRY_SCANNING);
    assert(arg_registry_collect(duplicate, io) == ARG_OK);
    assert(arg_registry_publish(registry, &duplicate) == ARG_OK);
    assert(arg_registry_status(registry).generation > good);
    assert(arg_registry_ready_path(registry, "vscode", &path_result) == ARG_OK);
    assert(!strcmp(path_result, copy));
    arg_registry_destroy(registry);
    assert(copy[0] == '/');
    free(copy);
    assert(fd_count() == before);
    children_reaped();

    env("DISPLAY", NULL);
    for (unsigned i = 0; i < 24; ++i) {
        ArgRegistry *cycle = new_registry();
        refresh(cycle, io, ARG_OK);
        arg_registry_destroy(cycle);
    }
    assert(fd_count() == before);
    arg_state_io_close(io);
    end_fixture();
}

static const char *check_text(ArgCheckState state)
{
    return state == ARG_CHECK_PASSED ? "Passed" : state == ARG_CHECK_FAILED ? "Failed" : "Unknown";
}

static int scan_host(void)
{
    assert(snprintf(root, sizeof(root), "/tmp/arg-registry-host-XXXXXX") > 0);
    assert(mkdtemp(root));
    char temp[PATH_MAX], data_home[PATH_MAX], existing[PATH_MAX];
    path(temp, root, "state");
    env("XDG_STATE_HOME", temp);
    const char *data = getenv("XDG_DATA_HOME");
    const char *actual_home = getenv("HOME");
    if ((!data || data[0] != '/') && actual_home && actual_home[0] == '/') {
        path(data_home, actual_home, ".local/share");
        data = data_home;
    }
    if (data && data[0] == '/') {
        struct stat info;
        path(existing, data, "arg/apps");
        if (stat(existing, &info) < 0 || !S_ISDIR(info.st_mode))
            data = NULL;
    } else {
        data = NULL;
    }
    if (!data) {
        path(temp, root, "data");
        env("XDG_DATA_HOME", temp);
    }

    ArgStateIo *io = NULL;
    assert(arg_state_io_open(&io) == ARG_OK);
    ArgRegistry *registry = new_registry();
    refresh(registry, io, ARG_OK);
    static const char *const ids[] = {"codex", "claude", "chrome", "vscode"};
    for (size_t i = 0; i < sizeof(ids) / sizeof(*ids); ++i) {
        const ArgRegistryProgram *program = get(registry, ids[i]);
        const ArgProgramView *view = &program->view;
        const char *ready = NULL;
        ArgResult ready_result = arg_registry_ready_path(registry, view->id, &ready);
        printf("%s presence=%s executable=%s runtime=%s ready=%s version=%s reason=%s\n",
               view->id,
               view->presence == ARG_PROGRAM_PRESENT ? "Present" :
               view->presence == ARG_PROGRAM_ABSENT ? "Absent" : "Unknown",
               check_text(view->executable), check_text(view->runtime),
               ready_result == ARG_OK && ready ? "yes" : "no",
               program->version ? program->version : "unconfirmed", view->detail);
        printf("  selected-source=%d path=%s target=%s\n", program->source,
               program->path ? program->path : "(none)",
               program->target ? program->target : "(none)");
        for (size_t j = 0; j < program->candidate_count; ++j) {
            const ArgRegistryCandidate *entry = &program->candidates[j];
            printf("  candidate[%d] %s %s\n", entry->source, entry->path,
                   arg_registry_reason_text(entry->reason));
        }
        for (size_t j = 0; j < program->dependency_count; ++j) {
            const ArgRegistryDependency *dep = &program->dependencies[j];
            printf("  dependency %s %s", dep->detail, check_text(dep->state));
            if (dep->id == ARG_REGISTRY_XTERM)
                printf(" presence=%s", dep->presence == ARG_PROGRAM_PRESENT ? "Present" :
                                       dep->presence == ARG_PROGRAM_ABSENT ? "Absent" : "Unknown");
            putchar('\n');
        }
    }
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    end_fixture();
    return 0;
}

int main(int argc, char **argv)
{
    if (!strcmp(argv[0], "/usr/bin/xdpyinfo"))
        return probe_main(false);
    if (!strcmp(argv[0], "/usr/bin/wayland-info"))
        return probe_main(true);
    if (argc == 2 && !strcmp(argv[1], "--host"))
        return scan_host();

    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    assert(n > 0 && n < (ssize_t)sizeof(self) - 1);
    self[n] = '\0';
    fixture_mode = true;
    test_discovery();
    test_run_diagnostics();
    test_vscode_product_metadata();
    test_bad_candidates();
    test_managed();
    test_chrome_wrapper_tools();
    test_vscode_resource_replacement();
    test_runtime();
    test_relative_path_rejections();
    test_cwd_snapshot();
    test_file_identity_checks();
    test_elf_reads();
    test_required_evidence_reads();
    test_publication();
    puts("Application Registry tests passed");
    return 0;
}
