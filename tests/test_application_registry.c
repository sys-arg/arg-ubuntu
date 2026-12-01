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
static sd_bus *const fixture_bus = (sd_bus *)(uintptr_t)1;
static sd_bus_message *const fixture_message = (sd_bus_message *)(uintptr_t)1;
static sd_bus_message_handler_t manager_handler;
static void *manager_userdata;

static void path(char buffer[PATH_MAX], const char *directory, const char *relative)
{
    int length = snprintf(buffer, PATH_MAX, "%s/%s", directory, relative);
    assert(length > 0 && length < PATH_MAX);
}

int __real_open(const char *name, int flags, ...);
int __wrap_open(const char *name, int flags, ...)
{
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode_t mode = va_arg(args, mode_t);
        va_end(args);
        return __real_open(name, flags, mode);
    }
    static const char *const redirected[] = {
        "/usr/local/bin/codex", "/usr/bin/codex", "/usr/local/bin/claude",
        "/usr/bin/claude", "/usr/bin/code", "/usr/share/code/bin/code",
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

int __real_openat(int directory, const char *name, int flags, ...);
int __wrap_openat(int directory, const char *name, int flags, ...)
{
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
int __wrap_fstat(int fd, struct stat *info)
{
    int result = __real_fstat(fd, info);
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
    if (swap_during_manager) {
        assert(rename(swap_from, swap_target) == 0);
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
                             const char *markers, mode_t mode)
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
    write_all(out, markers, strlen(markers));
    assert(fchmod(out, mode) == 0 && close(out) == 0 && close(in) == 0);
}

static void elf_fixture(const char *name, const char *markers, mode_t mode)
{
    copy_elf_fixture(name, "/usr/bin/true", markers, mode);
}

/* The test executable supplies a mapped ELF fixture with a valid wire.
 * The Registry never executes a candidate to inspect its identity. */
static const char vscode_wire_fixture[] __attribute__((used)) =
    "dL7pKGdnNz796PbbjQWNKmHXBZaB9tsX\001\010" "10110rr1\0ELECTRON_RUN_AS_NODE";

static void vscode_elf_fixture(const char *name)
{
    copy_elf_fixture(name, self, "", 0700);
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
    vscode_elf_fixture(name);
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
    elf_fixture(name, "Google Chrome google-chrome", 0700);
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
    elf_fixture(name, "CODEX_HOME codex-cli", 0700);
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
    elf_fixture(name, "XTerm xterm", 0700);
    path(name, first, "systemd-run");
    elf_fixture(name, "org.freedesktop.systemd1 systemd-run", 0700);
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
    elf_fixture(name, "", 0700);
    path(other, second, "codex");
    elf_fixture(other, "CODEX_HOME codex-cli", 0700);
    path(name, home, ".local/bin/codex");
    elf_fixture(name, "CODEX_HOME codex_core", 0700);
    path(name, home, ".local/share/claude/versions/2.1.8");
    elf_fixture(name, "Claude Code CLAUDE_CODE", 0700);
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
    elf_fixture(name, "CODEX_HOME codex_core", 0700);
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

    /* An otherwise plausible package wrapper must derive its actual target. */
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
    arg_registry_destroy(registry);
    arg_state_io_close(io);
    end_fixture();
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
    elf_fixture(name, "CODEX_HOME codex-cli", 0600);
    path(name, first, "codex.exe");
    pe_fixture(name);
    path(name, first, "codex.cmd");
    content(name, "@node.exe codex.js", 0700);
    path(name, first, "claude");
    content(name, "not an ELF file", 0700);
    path(name, second, "claude");
    elf_fixture(name, "Claude Code CLAUDE_CODE", 0700);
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
    elf_fixture(other, "", 0700);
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

    elf_fixture(name, "", 0700); /* Branded resources alone cannot identify this ELF. */
    refresh(registry, io, ARG_OK);
    assert(get(registry, "vscode")->source == ARG_REGISTRY_SOURCE_OFFICIAL);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_UNVERIFIED_PRODUCT));
    elf_fixture(name, "dL7pKGdnNz796PbbjQWNKmHXBZaB9tsX\001\010"
                      "10110rr1 ELECTRON_RUN_AS_NODE", 0700);
    int overlay = open(name, O_WRONLY | O_APPEND | O_CLOEXEC);
    assert(overlay >= 0);
    write_all(overlay, "", 1);
    assert(close(overlay) == 0);
    refresh(registry, io, ARG_OK);
    assert(get(registry, "vscode")->source == ARG_REGISTRY_SOURCE_OFFICIAL);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_UNVERIFIED_PRODUCT));
    create_vscode(release);
    assert(chmod(name, 0600) == 0);
    refresh(registry, io, ARG_OK);
    assert(candidate(get(registry, "vscode"), ARG_REGISTRY_PERMISSION));
    assert(chmod(name, 0700) == 0);

    strcpy(swap_target, name);
    path(swap_from, release, "replacement");
    vscode_elf_fixture(swap_from);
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
    elf_fixture(claude, "Claude Code CLAUDE_CODE", 0700);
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
    elf_fixture(name, "libnode.so.109 _ZN4node5Start", 0700);
    env("DISPLAY", "pass");
    env("WAYLAND_DISPLAY", "reject");
    refresh(registry, io, ARG_OK);
    assert(get(registry, "codex")->view.runtime == ARG_CHECK_PASSED);
    assert(get(registry, "claude")->view.runtime == ARG_CHECK_PASSED);
    assert(get(registry, "vscode")->view.runtime == ARG_CHECK_PASSED);
    path(name, first, "node");
    elf_fixture(name, "", 0700);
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
        printf("%s presence=%s executable=%s runtime=%s version=%s reason=%s\n",
               view->id,
               view->presence == ARG_PROGRAM_PRESENT ? "Present" :
               view->presence == ARG_PROGRAM_ABSENT ? "Absent" : "Unknown",
               check_text(view->executable), check_text(view->runtime),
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
    test_vscode_product_metadata();
    test_bad_candidates();
    test_managed();
    test_runtime();
    test_publication();
    puts("Application Registry tests passed");
    return 0;
}
