#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

/* Compile the implementation here to exercise private D-Bus and filesystem
 * boundaries with an isolated peer. Product callers use the public header.
 */
#include "../src/cgroup_manager.c"
/* Also exercise the policy caller across the real sd-bus mutation boundary. */
#include "../src/state_io.c"
#include "../src/policy_manager.c"
#include "../src/logger.c"
#include "../src/resource_controller.c"
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <ftw.h>
#include <time.h>

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int attach_write_fault;
static unsigned attach_write_calls;
ssize_t __real_write(int, const void *, size_t);
ssize_t __wrap_write(int fd, const void *data, size_t count)
{
    ++attach_write_calls;
    if (attach_write_fault == 1) return (ssize_t)count - 1;
    if (attach_write_fault == 2) { errno = EINTR; return -1; }
    if (attach_write_fault == 3) { errno = EPERM; return -1; }
    return __real_write(fd, data, count);
}

static void write_fixture(int group, const char *name, const char *contents)
{
    int fd = openat(group, name, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    FILE *file = fdopen(fd, "w");
    assert(file);
    assert(fputs(contents, file) >= 0);
    assert(fclose(file) == 0);
}

static void test_files(void)
{
    char path[] = "/tmp/arg-cgroup-test.XXXXXX";
    assert(mkdtemp(path));
    int root = open(path, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    assert(mkdirat(root, "arg.slice", 0700) == 0);
    int group = openat(root, "arg.slice", O_RDONLY | O_DIRECTORY);
    assert(group >= 0);
    const char *control_group = "/arg.slice";

    bool populated = true;
    write_fixture(group, "cgroup.events", "populated 0\nfrozen 0\n");
    assert(arg_cgroup_read_populated(root, control_group, &populated) ==
           ARG_CGROUP_OK && !populated);
    write_fixture(group, "cgroup.events", "populated 1\npopulated 0\n");
    assert(arg_cgroup_read_populated(root, control_group, &populated) ==
           ARG_CGROUP_BAD_DATA && !populated);

    uint64_t weight = 500;
    write_fixture(group, "cpu.weight", "10000\n");
    assert(arg_cgroup_read_weight(root, control_group, &weight) ==
           ARG_CGROUP_OK && weight == 10000);
    write_fixture(group, "cpu.weight", "0\n");
    assert(arg_cgroup_read_weight(root, control_group, &weight) ==
           ARG_CGROUP_BAD_DATA && weight == 10000);
    assert(arg_cgroup_read_weight(root, "/arg.slice/..", &weight) ==
           ARG_CGROUP_INVALID);
    assert(unlinkat(group, "cpu.weight", 0) == 0);
    assert(arg_cgroup_read_weight(root, control_group, &weight) ==
           ARG_CGROUP_MISSING && weight == 10000);
    assert(symlinkat("cgroup.events", group, "cpu.weight") == 0);
    assert(arg_cgroup_read_weight(root, control_group, &weight) ==
           ARG_CGROUP_INVALID && weight == 10000);

    pid_t *pids = NULL;
    size_t count = 0;
    write_fixture(group, "cgroup.procs", "31\n83\n");
    assert(arg_cgroup_read_pids(root, control_group, &pids, &count) ==
           ARG_CGROUP_OK && count == 2);
    assert(pids[0] == 31 && pids[1] == 83);
    free(pids);
    pids = NULL;
    write_fixture(group, "cgroup.procs", "83");
    assert(arg_cgroup_read_pids(root, control_group, &pids, &count) ==
           ARG_CGROUP_BAD_DATA && !pids && count == 2);
    write_fixture(group, "cgroup.procs", "");
    assert(arg_cgroup_read_pids(root, control_group, &pids, &count) ==
           ARG_CGROUP_OK && !pids && count == 0);

    const char *invalid_weights[] = {
        "10001\n", "-1\n", "+1\n", " 1\n", "1x\n",
        "18446744073709551616\n", "1\n2\n", "1"
    };
    assert(unlinkat(group, "cpu.weight", 0) == 0);
    for (size_t i = 0; i < sizeof invalid_weights / sizeof invalid_weights[0]; ++i) {
        write_fixture(group, "cpu.weight", invalid_weights[i]);
        assert(arg_cgroup_read_weight(root, control_group, &weight) ==
               ARG_CGROUP_BAD_DATA && weight == 10000);
    }
    const char *invalid_paths[] = {
        "arg.slice", "/arg.slice/", "/arg.slice//child", "/./arg.slice"
    };
    for (size_t i = 0; i < sizeof invalid_paths / sizeof invalid_paths[0]; ++i) {
        assert(arg_cgroup_read_weight(root, invalid_paths[i], &weight) ==
               ARG_CGROUP_INVALID);
    }
    assert(symlinkat("arg.slice", root, "alias") == 0);
    assert(arg_cgroup_read_weight(root, "/alias", &weight) == ARG_CGROUP_INVALID);
    assert(unlinkat(root, "alias", 0) == 0);
    if (geteuid() != 0) {
        assert(fchmodat(group, "cpu.weight", 0000, 0) == 0);
        assert(arg_cgroup_read_weight(root, control_group, &weight) ==
               ARG_CGROUP_DENIED && weight == 10000);
        assert(fchmodat(group, "cpu.weight", 0600, 0) == 0);
    }
    write_fixture(group, "cgroup.procs", "2147483648\n");
    assert(arg_cgroup_read_pids(root, control_group, &pids, &count) ==
           ARG_CGROUP_BAD_DATA);
    write_fixture(group, "cgroup.events", "frozen 0\n");
    assert(arg_cgroup_read_populated(root, control_group, &populated) ==
           ARG_CGROUP_BAD_DATA);
    write_fixture(group, "cgroup.events", "populated 2\n");
    assert(arg_cgroup_read_populated(root, control_group, &populated) ==
           ARG_CGROUP_BAD_DATA);
    assert(unlinkat(group, "cgroup.events", 0) == 0);
    assert(unlinkat(group, "cgroup.procs", 0) == 0);
    assert(unlinkat(group, "cpu.weight", 0) == 0);
    assert(close(group) == 0);
    assert(unlinkat(root, "arg.slice", AT_REMOVEDIR) == 0);
    assert(close(root) == 0);
    assert(rmdir(path) == 0);
}

typedef struct {
    const char *text;
    size_t position;
    int first_error;
} ReadFixture;

static ssize_t fixture_read(void *userdata, char *buffer, size_t capacity)
{
    ReadFixture *fixture = userdata;
    if (fixture->first_error) {
        errno = fixture->first_error;
        fixture->first_error = 0;
        return -1;
    }
    if (!fixture->text[fixture->position]) {
        return 0;
    }
    assert(capacity > 0);
    buffer[0] = fixture->text[fixture->position++];
    return 1; /* Force short reads. */
}

static void test_interrupted_reads(void)
{
    ReadFixture fixture = { .text = "populated 1\n", .first_error = EINTR };
    cookie_io_functions_t io = { .read = fixture_read };
    FILE *file = fopencookie(&fixture, "r", io);
    assert(file);
    char line[128];
    bool eof;
    assert(read_line(file, line, sizeof line, &eof) == ARG_CGROUP_OK);
    assert(!eof && strcmp(line, "populated 1") == 0);
    assert(read_line(file, line, sizeof line, &eof) == ARG_CGROUP_OK && eof);
    fclose(file);
    fixture.first_error = EAGAIN;
    file = fopencookie(&fixture, "r", io);
    assert(file);
    assert(read_line(file, line, sizeof line, &eof) == ARG_CGROUP_RETRY);
    fclose(file);
    assert(io_result(ENODEV) == ARG_CGROUP_MISSING);
}

typedef struct {
    const char *name;
    const char *slice;
    char description[256];
    char path[ARG_CGROUP_PATH_MAX];
    char active[32];
    bool exists;
    int transient;
    int delegate;
    unsigned char invocation[16];
} MockUnit;

typedef struct {
    MockUnit units[4];
    unsigned starts;
    unsigned stops;
    unsigned sets;
    uint64_t requested_weight;
    bool omit_get_reply;
    bool omit_property_reply;
    bool omit_start_reply;
    bool omit_stop_reply;
    bool omit_set_reply;
    bool disconnect;
    bool repair_then_remove;
    int fixture_root;
} MockState;

static int mock_property(sd_bus *bus, const char *path, const char *interface,
                          const char *property, sd_bus_message *reply,
                          void *userdata, sd_bus_error *error)
{
    (void)bus;
    (void)path;
    (void)interface;
    (void)error;
    MockUnit *unit = userdata;
    if (strcmp(property, "Transient") == 0) {
        return sd_bus_message_append(reply, "b", unit->transient);
    }
    if (strcmp(property, "Delegate") == 0) {
        return sd_bus_message_append(reply, "b", unit->delegate);
    }
    if (strcmp(property, "InvocationID") == 0) {
        return sd_bus_message_append_array(reply, 'y', unit->invocation, 16);
    }
    const char *value = unit->description;
    if (strcmp(property, "ControlGroup") == 0) {
        value = unit->path;
    } else if (strcmp(property, "Slice") == 0) {
        value = unit->slice;
    } else if (strcmp(property, "ActiveState") == 0) {
        value = unit->active;
    } else if (strcmp(property, "SubState") == 0) {
        value = "running";
    }
    return sd_bus_message_append(reply, "s", value);
}

static MockUnit *mock_find(MockState *state, const char *name)
{
    for (size_t i = 0; i < 4; ++i) {
        if (strcmp(name, state->units[i].name) == 0) {
            return &state->units[i];
        }
    }
    return NULL;
}

static int mock_get(sd_bus_message *message, void *userdata, sd_bus_error *error)
{
    (void)error;
    MockState *state = userdata;
    const char *name;
    assert(sd_bus_message_read(message, "s", &name) > 0);
    if (state->disconnect) {
        sd_bus_close(sd_bus_message_get_bus(message));
        return 1;
    }
    if (state->omit_get_reply) {
        return 1;
    }
    MockUnit *unit = mock_find(state, name);
    if (!unit || !unit->exists) {
        return sd_bus_reply_method_errorf(message,
                     "org.freedesktop.systemd1.NoSuchUnit", "Unit unavailable");
    }
    char path[32];
    snprintf(path, sizeof path, "/unit/%zu", (size_t)(unit - state->units));
    return sd_bus_reply_method_return(message, "o", path);
}

static void mock_properties(sd_bus_message *message, MockState *state,
                             MockUnit *unit)
{
    assert(sd_bus_message_enter_container(message, 'a', "(sv)") > 0);
    while (sd_bus_message_enter_container(message, 'r', "sv") > 0) {
        const char *property;
        assert(sd_bus_message_read(message, "s", &property) > 0);
        if (strcmp(property, "CPUWeight") == 0) {
            assert(sd_bus_message_enter_container(message, 'v', "t") > 0);
            assert(sd_bus_message_read(message, "t", &state->requested_weight) > 0);
        } else {
            assert(strcmp(property, "Description") == 0);
            assert(sd_bus_message_enter_container(message, 'v', "s") > 0);
            const char *description;
            assert(sd_bus_message_read(message, "s", &description) > 0);
            assert(strlen(description) < sizeof unit->description);
            strcpy(unit->description, description);
        }
        assert(sd_bus_message_exit_container(message) > 0);
        assert(sd_bus_message_exit_container(message) > 0);
    }
    assert(sd_bus_message_exit_container(message) > 0);
}

static int mock_start(sd_bus_message *message, void *userdata, sd_bus_error *error)
{
    (void)error;
    MockState *state = userdata;
    const char *name;
    const char *mode;
    assert(sd_bus_message_read(message, "ss", &name, &mode) > 0);
    assert(strcmp(mode, "fail") == 0);
    MockUnit *unit = mock_find(state, name);
    assert(unit && !unit->exists);
    mock_properties(message, state, unit);
    assert(sd_bus_message_enter_container(message, 'a', "(sa(sv))") > 0);
    assert(sd_bus_message_at_end(message, 0) > 0);
    assert(sd_bus_message_exit_container(message) > 0);
    unit->exists = true;
    ++state->starts;
    if (state->omit_start_reply) {
        return 1;
    }
    return sd_bus_reply_method_return(message, "o", "/job/1");
}

static int mock_stop(sd_bus_message *message, void *userdata, sd_bus_error *error)
{
    (void)error;
    MockState *state = userdata;
    ++state->stops;
    if (state->omit_stop_reply) {
        return 1;
    }
    return sd_bus_reply_method_return(message, "o", "/job/2");
}

static int mock_set(sd_bus_message *message, void *userdata, sd_bus_error *error)
{
    (void)error;
    MockState *state = userdata;
    const char *name;
    int runtime;
    assert(sd_bus_message_read(message, "sb", &name, &runtime) > 0 && runtime);
    mock_properties(message, state, mock_find(state, name));
    ++state->sets;
    if (state->repair_then_remove) {
        if (strcmp(name, "arg-agent.slice") == 0) return 1;
        if (strcmp(name, "arg-app.slice") == 0) {
            int fd = openat(state->fixture_root, state->units[2].path + 1,
                            O_RDONLY | O_DIRECTORY);
            assert(fd >= 0);
            write_fixture(fd, "cpu.weight", "175\n");
            close(fd);
            state->units[1].exists = false;
        }
    }
    if (state->omit_set_reply) {
        return 1;
    }
    return sd_bus_reply_method_return(message, "");
}

static int mock_filter(sd_bus_message *message, void *userdata,
                        sd_bus_error *error)
{
    (void)error;
    MockState *state = userdata;
    return state->omit_property_reply &&
        sd_bus_message_is_method_call(message,
                                     "org.freedesktop.DBus.Properties", "Get");
}

static int mock_list(sd_bus_message *message, void *userdata, sd_bus_error *error)
{
    (void)error;
    MockState *state = userdata;
    sd_bus_message *reply = NULL;
    assert(sd_bus_message_new_method_return(message, &reply) >= 0);
    assert(sd_bus_message_open_container(reply, 'a', "(ssssssouso)") >= 0);
    for (size_t i = 0; i < 4; ++i) {
        MockUnit *unit = &state->units[i];
        if (!unit->exists) {
            continue;
        }
        char path[32];
        snprintf(path, sizeof path, "/unit/%zu", i);
        assert(sd_bus_message_append(reply, "(ssssssouso)", unit->name,
            unit->description, "loaded", unit->active, "running", "", path,
            (uint32_t)0, "", "/") >= 0);
    }
    assert(sd_bus_message_close_container(reply) >= 0);
    int r = sd_bus_send(NULL, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static const sd_bus_vtable manager_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("ListUnits", "", "a(ssssssouso)", mock_list, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetUnit", "s", "o", mock_get, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("StartTransientUnit", "ssa(sv)a(sa(sv))", "o",
                  mock_start, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("StopUnit", "ss", "o", mock_stop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetUnitProperties", "sba(sv)", "", mock_set,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static const sd_bus_vtable unit_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Description", "s", mock_property, 0, 0),
    SD_BUS_PROPERTY("ActiveState", "s", mock_property, 0, 0),
    SD_BUS_PROPERTY("SubState", "s", mock_property, 0, 0),
    SD_BUS_PROPERTY("Transient", "b", mock_property, 0, 0),
    SD_BUS_PROPERTY("InvocationID", "ay", mock_property, 0, 0),
    SD_BUS_VTABLE_END
};

static const sd_bus_vtable type_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("ControlGroup", "s", mock_property, 0, 0),
    SD_BUS_PROPERTY("Slice", "s", mock_property, 0, 0),
    SD_BUS_PROPERTY("Delegate", "b", mock_property, 0, 0),
    SD_BUS_VTABLE_END
};

static void mock_serve(int fd, MockState *state)
{
    sd_bus *bus = NULL;
    sd_id128_t id;
    assert(sd_id128_randomize(&id) >= 0);
    assert(sd_bus_new(&bus) >= 0);
    assert(sd_bus_set_fd(bus, fd, fd) >= 0);
    assert(sd_bus_set_server(bus, 1, id) >= 0);
    assert(sd_bus_set_anonymous(bus, 1) >= 0);
    assert(sd_bus_add_filter(bus, NULL, mock_filter, state) >= 0);
    assert(sd_bus_add_object_vtable(bus, NULL, SYSTEMD_PATH, MANAGER_IFACE,
                                    manager_vtable, state) >= 0);
    for (size_t i = 0; i < 4; ++i) {
        char path[32];
        snprintf(path, sizeof path, "/unit/%zu", i);
        MockUnit *unit = &state->units[i];
        assert(sd_bus_add_object_vtable(bus, NULL, path, UNIT_IFACE,
                                        unit_vtable, unit) >= 0);
        assert(sd_bus_add_object_vtable(bus, NULL, path,
                     unit_interface(unit->name), type_vtable, unit) >= 0);
    }
    assert(sd_bus_start(bus) >= 0);
    for (;;) {
        int r = sd_bus_process(bus, NULL);
        if (r < 0) {
            break;
        }
        if (!r && sd_bus_wait(bus, UINT64_MAX) < 0) {
            break;
        }
    }
    sd_bus_unref(bus);
    _exit(0);
}

typedef struct { bool permit; unsigned calls; } AttachGuard;

static bool attach_guard(void *context)
{
    AttachGuard *guard = context;
    ++guard->calls;
    return guard->permit;
}

static void test_attach_transport(ArgCgroupManager *manager, MockState *state,
    const ArgCgroupUnit *scope)
{
    ArgCgroupUnit source;
    ArgCgroupError error;
    assert(arg_cgroup_observe(manager, "arg-app.slice", &source, &error) == ARG_CGROUP_OK);
    AttachGuard guard = {.permit = true};
    bool sent = true;
    assert(arg_cgroup_attach_one(manager, scope, &source, getpid(), attach_guard, &guard,
        &sent, &error) == ARG_CGROUP_OK);
    assert(sent && guard.calls == 1 && attach_write_calls == 1);
    int group = openat(manager->root_fd, scope->control_group + 1, O_RDONLY | O_DIRECTORY);
    assert(group >= 0);
    int file = openat(group, "cgroup.procs", O_RDONLY);
    assert(file >= 0);
    char actual[32] = {0}, expected[32];
    snprintf(expected, sizeof expected, "%ld\n", (long)getpid());
    assert(read(file, actual, sizeof actual - 1) == (ssize_t)strlen(expected));
    assert(!strcmp(actual, expected) && close(file) == 0);
    ++source.inode;
    assert(arg_cgroup_attach_one(manager, scope, &source, getpid(), attach_guard, &guard,
        &sent, &error) == ARG_CGROUP_NOT_OWNED && !sent);
    assert(attach_write_calls == 1 && guard.calls == 1);
    --source.inode;
    guard.permit = false;
    assert(arg_cgroup_attach_one(manager, scope, &source, getpid(), attach_guard, &guard,
        &sent, &error) == ARG_CGROUP_RETRY && !sent);
    assert(attach_write_calls == 1 && guard.calls == 2);
    guard.permit = true;
    state->units[3].delegate = 1;
    assert(arg_cgroup_attach_one(manager, scope, &source, getpid(), attach_guard, &guard,
        &sent, &error) == ARG_CGROUP_NOT_OWNED && !sent);
    state->units[3].delegate = 0;
    assert(fchmodat(group, "cgroup.procs", 0000, 0) == 0);
    assert(arg_cgroup_attach_one(manager, scope, &source, getpid(), attach_guard, &guard,
        &sent, &error) == ARG_CGROUP_DENIED && !sent);
    assert(fchmodat(group, "cgroup.procs", 0600, 0) == 0);
    assert(unlinkat(group, "cgroup.procs", 0) == 0);
    assert(symlinkat("cpu.weight", group, "cgroup.procs") == 0);
    assert(arg_cgroup_attach_one(manager, scope, &source, getpid(), attach_guard, &guard,
        &sent, &error) == ARG_CGROUP_INVALID && !sent);
    assert(unlinkat(group, "cgroup.procs", 0) == 0);
    write_fixture(group, "cgroup.procs", "");
    assert(attach_write_calls == 1 && guard.calls == 2);
    for (int fault = 1; fault <= 3; ++fault) {
        attach_write_fault = fault;
        ArgCgroupResult result = arg_cgroup_attach_one(manager, scope, &source, getpid(),
            attach_guard, &guard, &sent, &error);
        assert(result == (fault == 1 ? ARG_CGROUP_IO : fault == 2 ? ARG_CGROUP_RETRY : ARG_CGROUP_DENIED));
        assert(sent && attach_write_calls == (unsigned)fault + 1); /* Never retry a partial PID. */
    }
    attach_write_fault = 0;
    state->omit_get_reply = true;
    assert(sd_bus_set_method_call_timeout(manager->bus, 80000) >= 0);
    assert(arg_cgroup_attach_one(manager, scope, &source, getpid(), attach_guard, &guard,
        &sent, &error) == ARG_CGROUP_RETRY && !sent);
    assert(attach_write_calls == 4 && guard.calls == 5);
    state->omit_get_reply = false;
    assert(sd_bus_set_method_call_timeout(manager->bus, 3000000) >= 0);
    assert(state->starts == 3 && state->stops == 0 && state->sets == 0);
    int source_group = openat(manager->root_fd, source.control_group + 1, O_RDONLY | O_DIRECTORY);
    assert(source_group >= 0);
    file = openat(source_group, "cgroup.procs", O_RDONLY);
    assert(file >= 0 && read(file, actual, sizeof actual) == 0);
    close(file); close(source_group);
    close(group);
    puts("single-PID kernel write, Unit/guard rejection, permissions and interrupted-write tests passed");
}

static int remove_fixture(const char *path, const struct stat *status,
                           int type, struct FTW *walk)
{
    (void)status;
    (void)type;
    (void)walk;
    return remove(path);
}

static void assert_timeout(ArgCgroupResult result, const ArgCgroupError *error)
{
    assert(result == ARG_CGROUP_RETRY);
    assert(error->result == ARG_CGROUP_RETRY);
    assert(error->system_errno == ETIMEDOUT);
    assert(error->message[0]);
}

static void test_scope_end(ArgCgroupManager *manager, MockState *state,
    const ArgCgroupUnit *scope)
{
    ArgCgroupError error;
    unsigned starts = state->starts, stops = state->stops, sets = state->sets;
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_RETRY);
    int fd = openat(manager->root_fd, scope->control_group + 1, O_RDONLY | O_DIRECTORY);
    assert(fd >= 0);
    strcpy(state->units[3].active, "inactive");
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_OK);
    write_fixture(fd, "cgroup.events", "populated 1\n");
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_RETRY);
    write_fixture(fd, "cgroup.events", "populated 0\n");
    write_fixture(fd, "cgroup.procs", "123\n");
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_RETRY);
    write_fixture(fd, "cgroup.procs", "");
    assert(fchmodat(fd, "cgroup.events", 0000, 0) == 0);
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_DENIED);
    assert(fchmodat(fd, "cgroup.events", 0600, 0) == 0);
    ++state->units[3].invocation[0];
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_NOT_OWNED);
    --state->units[3].invocation[0];
    state->units[3].exists = false;
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_OK);
    assert(renameat(manager->root_fd, scope->control_group + 1, manager->root_fd, "retired-scope") == 0);
    state->units[3].exists = true;
    strcpy(state->units[3].active, "active");
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_RETRY);
    state->units[3].exists = false;
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_OK);
    assert(renameat(manager->root_fd, "retired-scope", manager->root_fd, scope->control_group + 1) == 0);
    state->units[3].exists = true;
    strcpy(state->units[3].active, "inactive");
    state->omit_get_reply = true;
    assert(sd_bus_set_method_call_timeout(manager->bus, 80000) >= 0);
    assert(arg_cgroup_confirm_scope_end(manager, scope, &error) == ARG_CGROUP_RETRY);
    state->omit_get_reply = false;
    assert(sd_bus_set_method_call_timeout(manager->bus, 3000000) >= 0);
    strcpy(state->units[3].active, "active"); close(fd);
    assert(state->starts == starts && state->stops == stops && state->sets == sets);
    puts("Scope termination: Unit state, kernel occupancy, identity, access and timeout tests passed");
}

static void test_bus_failures(ArgCgroupManager *manager, MockState *state)
{
    ArgCgroupError error;
    ArgCgroupUnit scope;
    assert(arg_cgroup_observe(manager, "arg-test.scope", &scope, &error) ==
           ARG_CGROUP_OK && scope.owned);
    unsigned starts = state->starts;
    unsigned stops = state->stops;
    unsigned sets = state->sets;
    assert(sd_bus_set_method_call_timeout(manager->bus, 80000) >= 0);

    ArgCgroupUnit unchanged = scope;
    state->omit_get_reply = true;
    struct timespec before, after;
    assert(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    assert_timeout(arg_cgroup_observe(manager, scope.name, &unchanged, &error),
                   &error);
    assert(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    double elapsed = after.tv_sec - before.tv_sec +
                     (after.tv_nsec - before.tv_nsec) / 1000000000.0;
    assert(elapsed >= 0.04 && elapsed < 5.0);
    assert(memcmp(&unchanged, &scope, sizeof scope) == 0);
    assert_timeout(arg_cgroup_stop(manager, &scope, &error), &error);
    bool may_have_sent = true;
    assert_timeout(arg_cgroup_set_weight_tracked(manager, &scope, 555,
                                                &may_have_sent, &error), &error);
    assert(!may_have_sent);
    ArgResourceController policy = { .manager = manager, .root = manager->root_fd,
                                    .recovery = manager->root_fd,
                                    .result.desired = {100, 100} };
    request_weight(&policy, 0, &scope, 555, &error);
    assert(error.result == ARG_CGROUP_RETRY && !policy.unsettled[0].active);
    assert(state->stops == stops && state->sets == sets);
    state->omit_get_reply = false;
    for (int i = 0; i < 3; ++i) assert(arg_resource_prepare(&policy) == ARG_OK);
    assert(state->sets == sets);

    int groups[2];
    for (int i = 0; i < 2; ++i) {
        groups[i] = openat(manager->root_fd, state->units[i + 1].path + 1,
                           O_RDONLY | O_DIRECTORY);
        assert(groups[i] >= 0 && unlinkat(groups[i], "cpu.weight", 0) == 0);
    }
    state->repair_then_remove = true;
    ArgResourceController repair = { .manager = manager, .root = manager->root_fd,
                                    .recovery = manager->root_fd,
                                    .result.desired = {325, 175} };
    assert(arg_resource_prepare(&repair) == ARG_BUSY);
    assert(repair.unsettled[0].active && !state->units[1].exists);
    assert(state->starts == starts && state->sets == sets + 2);
    assert(arg_resource_prepare(&repair) == ARG_BUSY && state->starts == starts);
    assert(state->sets == sets + 2);
    state->repair_then_remove = false;
    state->units[1].exists = true;
    for (int i = 0; i < 2; ++i) {
        write_fixture(groups[i], "cpu.weight", "100\n");
        close(groups[i]);
    }
    sets = state->sets;
    puts("D-Bus unresolved-name recreation blocked; independent App repair completed");

    state->omit_property_reply = true;
    assert_timeout(arg_cgroup_observe(manager, scope.name, &unchanged, &error),
                   &error);
    assert(memcmp(&unchanged, &scope, sizeof scope) == 0);
    state->omit_property_reply = false;

    state->omit_set_reply = true;
    assert_timeout(arg_cgroup_set_weight_tracked(manager, &scope, 555,
                                                &may_have_sent, &error), &error);
    assert(may_have_sent);
    assert(state->sets == sets + 1 && state->requested_weight == 555);
    state->omit_set_reply = false;
    ArgCgroupSample sample;
    assert(arg_cgroup_sample(manager, &scope, &sample, &error) == ARG_CGROUP_OK);
    assert(sample.weight == 100);
    free(sample.pids);

    state->omit_stop_reply = true;
    assert_timeout(arg_cgroup_stop(manager, &scope, &error), &error);
    assert(state->stops == stops + 1);
    state->omit_stop_reply = false;
    assert(arg_cgroup_observe(manager, scope.name, &unchanged, &error) ==
           ARG_CGROUP_OK && strcmp(unchanged.active_state, "active") == 0);

    state->units[2].exists = false;
    state->omit_start_reply = true;
    ArgWeights weights = { .agent = 350, .app = 650 };
    assert_timeout(arg_cgroup_ensure_slices(manager, 100, weights, &error), &error);
    assert(state->starts == starts + 1 && state->units[2].exists);
    assert(arg_cgroup_slice_start_pending(manager));
    state->omit_start_reply = false;
    assert(arg_cgroup_ensure_slices(manager, 100, weights, &error) == ARG_CGROUP_OK);
    assert(state->starts == starts + 1);
    assert(!arg_cgroup_slice_start_pending(manager));

    state->disconnect = true;
    assert(arg_cgroup_observe(manager, scope.name, &unchanged, &error) ==
           ARG_CGROUP_RETRY);
    assert(memcmp(&unchanged, &scope, sizeof scope) == 0);
    assert(state->stops == stops + 1 && state->sets == sets + 1);
    puts("D-Bus timeouts passed: GetUnit, Properties.Get, StartTransientUnit, "
         "StopUnit, SetUnitProperties, disconnect, retry without duplicate start");
}

static void test_manager(void)
{
    char fixture[] = "/tmp/arg-manager-test.XXXXXX";
    assert(mkdtemp(fixture));
    int root = open(fixture, O_DIRECTORY | O_RDONLY);
    assert(root >= 0);
    assert(mkdirat(root, "manager", 0700) == 0);
    int base = openat(root, "manager", O_DIRECTORY | O_RDONLY);
    assert(base >= 0);
    assert(mkdirat(base, "arg.slice", 0700) == 0);
    int arg = openat(base, "arg.slice", O_DIRECTORY | O_RDONLY);
    assert(arg >= 0);
    write_fixture(base, "cgroup.subtree_control", "cpu memory\n");
    write_fixture(arg, "cgroup.subtree_control", "cpu\n");

    MockState *state = mmap(NULL, sizeof *state, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(state != MAP_FAILED);
    state->fixture_root = root;
    const char *names[] = {
        "arg.slice", "arg-agent.slice", "arg-app.slice", "arg-test.scope"
    };
    const char *slices[] = { "-.slice", "arg.slice", "arg.slice", "arg-app.slice" };
    ArgCgroupManager manager = { .root_fd = root };
    strcpy(manager.base, "/manager");
    strcpy(manager.owner, "test-owner");
    for (size_t i = 0; i < 4; ++i) {
        MockUnit *unit = &state->units[i];
        unit->name = names[i];
        unit->slice = slices[i];
        unit->transient = 1;
        unit->invocation[0] = (unsigned char)(i + 1);
        strcpy(unit->active, "active");
        assert(expected_path(&manager, unit->name, unit->slice, unit->path) ==
               ARG_CGROUP_OK);
        assert(arg_cgroup_description(&manager, unit->name, unit->description,
                                       sizeof unit->description) == ARG_CGROUP_OK);
        if (i == 1 || i == 2) {
            assert(mkdirat(arg, unit->name, 0700) == 0);
        } else if (i == 3) {
            int app = openat(arg, "arg-app.slice", O_RDONLY | O_DIRECTORY);
            assert(app >= 0 && mkdirat(app, unit->name, 0700) == 0);
            close(app);
        }
        char absolute[8192];
        snprintf(absolute, sizeof absolute, "%s%s", fixture, unit->path);
        int group = open(absolute, O_RDONLY | O_DIRECTORY);
        assert(group >= 0);
        write_fixture(group, "cpu.weight", "100\n");
        write_fixture(group, "cgroup.events", "populated 0\n");
        write_fixture(group, "cgroup.procs", "");
        close(group);
    }

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    pid_t server = fork();
    assert(server >= 0);
    if (!server) {
        close(sockets[0]);
        mock_serve(sockets[1], state);
    }
    close(sockets[1]);
    assert(sd_bus_new(&manager.bus) >= 0);
    assert(sd_bus_set_fd(manager.bus, sockets[0], sockets[0]) >= 0);
    assert(sd_bus_set_method_call_timeout(manager.bus, 3000000) >= 0);
    assert(sd_bus_start(manager.bus) >= 0);

    ArgCgroupError error;
    assert(arg_cgroup_confirm_absence(&manager, &error) == ARG_CGROUP_RETRY);
    assert(renameat(base, "arg.slice", base, "saved.slice") == 0);
    assert(arg_cgroup_confirm_absence(&manager, &error) == ARG_CGROUP_OK);
    assert(renameat(base, "saved.slice", base, "arg.slice") == 0);
    strcpy(manager.base, "/missing-manager");
    assert(arg_cgroup_confirm_absence(&manager, &error) == ARG_CGROUP_MISSING);
    strcpy(manager.base, "/manager");
    assert(state->starts == 0 && state->stops == 0 && state->sets == 0);
    ArgWeights weights = { .agent = 350, .app = 650 };
    ArgCgroupResult result = arg_cgroup_ensure_slices(&manager, 100, weights, &error);
    if (result != ARG_CGROUP_OK) {
        fprintf(stderr, "ensure failed %d %s\n", result, error.message);
    }
    assert(result == ARG_CGROUP_OK && state->starts == 3 &&
           state->requested_weight == weights.app);
    assert(arg_cgroup_ensure_slices(&manager, 100, weights, &error) == ARG_CGROUP_OK);
    assert(state->starts == 3);
    assert(arg_cgroup_confirm_absence(&manager, &error) == ARG_CGROUP_RETRY);
    state->units[3].exists = true;

    ArgCgroupUnit scope = {0};
    assert(arg_cgroup_observe(&manager, names[3], &scope, &error) == ARG_CGROUP_OK);
    assert(scope.owned && scope.inode && scope.transient && !scope.delegate);
    ArgCgroupSample sample;
    assert(arg_cgroup_sample(&manager, &scope, &sample, &error) == ARG_CGROUP_OK);
    assert(!sample.populated && !sample.count && sample.weight == 100);
    free(sample.pids);
    test_scope_end(&manager, state, &scope);
    test_attach_transport(&manager, state, &scope);
    assert(arg_cgroup_set_weight(&manager, &scope, 777, &error) == ARG_CGROUP_OK);
    assert(state->sets == 1 && state->requested_weight == 777);
    assert(arg_cgroup_sample(&manager, &scope, &sample, &error) == ARG_CGROUP_OK);
    assert(sample.weight == 100); /* Accepted request is not applied state. */
    free(sample.pids);
    assert(arg_cgroup_stop(&manager, &scope, &error) == ARG_CGROUP_OK);
    assert(state->stops == 1 && strcmp(scope.active_state, "active") == 0);

    ArgCgroupUnit app;
    assert(arg_cgroup_observe(&manager, "arg-app.slice", &app, &error) ==
           ARG_CGROUP_OK);
    assert(arg_cgroup_stop(&manager, &app, &error) == ARG_CGROUP_RETRY);
    assert(state->stops == 1);
    ++scope.inode;
    assert(arg_cgroup_stop(&manager, &scope, &error) == ARG_CGROUP_NOT_OWNED);
    --scope.inode;
    state->units[2].delegate = 1;
    assert(arg_cgroup_stop(&manager, &scope, &error) == ARG_CGROUP_NOT_OWNED);
    state->units[2].delegate = 0;
    char scope_path[8192];
    snprintf(scope_path, sizeof scope_path, "%s%s", fixture, scope.control_group);
    int scope_fd = open(scope_path, O_RDONLY | O_DIRECTORY);
    assert(scope_fd >= 0);
    assert(unlinkat(scope_fd, "cgroup.events", 0) == 0);
    ArgCgroupSample unchanged = { .populated = true, .weight = 123, .count = 42 };
    assert(arg_cgroup_sample(&manager, &scope, &unchanged, &error) ==
           ARG_CGROUP_MISSING);
    assert(unchanged.populated && unchanged.weight == 123 && unchanged.count == 42);
    write_fixture(scope_fd, "cgroup.events", "populated 0\n");
    close(scope_fd);
    ++state->units[3].invocation[0];
    assert(arg_cgroup_stop(&manager, &scope, &error) == ARG_CGROUP_NOT_OWNED);
    assert(arg_cgroup_set_weight(&manager, &scope, 100, &error) ==
           ARG_CGROUP_NOT_OWNED);
    assert(state->stops == 1 && state->sets == 1);
    --state->units[3].invocation[0];
    strcpy(state->units[3].description, "another owner");
    assert(arg_cgroup_stop(&manager, &scope, &error) == ARG_CGROUP_NOT_OWNED);
    assert(arg_cgroup_observe(&manager, names[3], &scope, &error) == ARG_CGROUP_OK);
    assert(!scope.owned);
    state->units[3].exists = false;
    assert(arg_cgroup_observe(&manager, names[3], &scope, &error) ==
           ARG_CGROUP_MISSING);
    assert(arg_cgroup_stop(&manager, &scope, &error) == ARG_CGROUP_MISSING);
    state->units[3].exists = true;
    strcpy(state->units[3].active, "inactive");
    state->units[3].path[0] = 0;
    assert(arg_cgroup_observe(&manager, names[3], &scope, &error) == ARG_CGROUP_OK);
    assert(!scope.owned && !scope.control_group[0]);
    assert(arg_cgroup_sample(&manager, &scope, &sample, &error) ==
           ARG_CGROUP_INACTIVE);
    assert(state->stops == 1 && state->sets == 1);

    state->units[3].exists = false;
    assert(arg_cgroup_stop(&manager, &app, &error) == ARG_CGROUP_OK);
    assert(state->stops == 2);
    strcpy(state->units[0].description, "foreign slice");
    assert(arg_cgroup_ensure_slices(&manager, 100, weights, &error) ==
           ARG_CGROUP_NOT_OWNED);
    assert(state->starts == 3);

    assert(arg_cgroup_description(&manager, names[0], state->units[0].description,
                                 sizeof state->units[0].description) ==
           ARG_CGROUP_OK);
    state->units[3].exists = true;
    strcpy(state->units[3].active, "active");
    assert(expected_path(&manager, names[3], slices[3], state->units[3].path) ==
           ARG_CGROUP_OK);
    assert(arg_cgroup_description(&manager, names[3], state->units[3].description,
                                 sizeof state->units[3].description) ==
           ARG_CGROUP_OK);
    test_bus_failures(&manager, state);

    sd_bus_flush_close_unref(manager.bus);
    int status;
    assert(waitpid(server, &status, 0) == server);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(munmap(state, sizeof *state) == 0);
    close(arg);
    close(base);
    close(root);
    assert(nftw(fixture, remove_fixture, 16, FTW_DEPTH | FTW_PHYS) == 0);
}

static void pause_observation(void)
{
    struct timespec delay = { .tv_nsec = 50000000 };
    while (nanosleep(&delay, &delay) < 0) {
        assert(errno == EINTR);
    }
}

static void systemctl_group(const char *name, char *output, size_t capacity)
{
    int descriptors[2];
    assert(pipe(descriptors) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(descriptors[0]);
        assert(dup2(descriptors[1], STDOUT_FILENO) >= 0);
        close(descriptors[1]);
        execlp("systemctl", "systemctl", "--user", "show", name,
               "--property=ControlGroup", "--value", (char *)NULL);
        _exit(127);
    }
    close(descriptors[1]);
    FILE *file = fdopen(descriptors[0], "r");
    assert(file && fgets(output, (int)capacity, file));
    assert(fclose(file) == 0);
    output[strcspn(output, "\n")] = 0;
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_removed_cgroup(ArgCgroupManager *manager,
                                const ArgCgroupUnit *scope, FILE **streams)
{
    struct stat status;
    bool removed = false;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        if (fstatat(manager->root_fd, scope->control_group + 1, &status,
                    AT_SYMLINK_NOFOLLOW) < 0) {
            assert(errno == ENOENT);
            removed = true;
            break;
        }
        pause_observation();
    }
    assert(removed);
    const char *names[] = { "cgroup.events", "cgroup.procs", "cpu.weight" };
    for (size_t i = 0; i < 3; ++i) {
        char line[128];
        bool eof;
        errno = 0;
        ArgCgroupResult result = read_line(streams[i], line, sizeof line, &eof);
        int read_errno = errno;
        fclose(streams[i]);
        assert(result == ARG_CGROUP_MISSING && read_errno == ENODEV);
        printf("removed %s: kernel errno=ENODEV, result=MISSING\n", names[i]);
    }

    bool populated = true;
    uint64_t weight = 123;
    pid_t *pids = NULL;
    size_t count = 99;
    assert(arg_cgroup_read_populated(manager->root_fd, scope->control_group,
                                     &populated) == ARG_CGROUP_MISSING);
    assert(arg_cgroup_read_weight(manager->root_fd, scope->control_group,
                                  &weight) == ARG_CGROUP_MISSING);
    assert(arg_cgroup_read_pids(manager->root_fd, scope->control_group,
                                &pids, &count) == ARG_CGROUP_MISSING);
    assert(populated && weight == 123 && !pids && count == 99);
    ArgCgroupError error;
    ArgCgroupSample sample = { .populated = true, .weight = 123, .count = 99 };
    ArgCgroupResult result = arg_cgroup_sample(manager, scope, &sample, &error);
    assert(result == ARG_CGROUP_MISSING || result == ARG_CGROUP_INACTIVE);
    assert(sample.populated && sample.weight == 123 &&
           !sample.pids && sample.count == 99);
    puts("removed cgroup: path reads rejected, previous outputs preserved");
}

static void test_user_session(void)
{
    assert(geteuid() != 0);
    ArgCgroupManager *manager = NULL;
    ArgCgroupError error;
    ArgCgroupResult result = arg_cgroup_open("issue10-verification", &manager, &error);
    if (result != ARG_CGROUP_OK) {
        fprintf(stderr, "open failed %d errno=%d %s\n", result,
                error.system_errno, error.message);
    }
    assert(result == ARG_CGROUP_OK);
    ArgWeights weights = { .agent = 350, .app = 650 };
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        result = arg_cgroup_ensure_slices(manager, 100, weights, &error);
        if (result != ARG_CGROUP_RETRY) {
            break;
        }
        pause_observation();
    }
    if (result != ARG_CGROUP_OK) {
        fprintf(stderr, "slices failed %d errno=%d %s\n", result,
                error.system_errno, error.message);
    }
    assert(result == ARG_CGROUP_OK);
    const char *names[] = { "arg.slice", "arg-agent.slice", "arg-app.slice" };
    for (size_t i = 0; i < 3; ++i) {
        ArgCgroupUnit unit;
        assert(arg_cgroup_observe(manager, names[i], &unit, &error) == ARG_CGROUP_OK);
        char actual[ARG_CGROUP_PATH_MAX];
        systemctl_group(names[i], actual, sizeof actual);
        assert(unit.owned && strcmp(actual, unit.control_group) == 0);
        ArgCgroupSample sample;
        assert(arg_cgroup_sample(manager, &unit, &sample, &error) == ARG_CGROUP_OK);
        printf("%s ControlGroup=%s cpu.weight=%llu populated=%d\n", names[i],
               actual, (unsigned long long)sample.weight, sample.populated);
        free(sample.pids);
    }

    ArgCgroupUnit foreign;
    assert(arg_cgroup_observe(manager, "init.scope", &foreign, &error) ==
           ARG_CGROUP_OK && !foreign.owned);
    assert(arg_cgroup_stop(manager, &foreign, &error) == ARG_CGROUP_NOT_OWNED);
    assert(arg_cgroup_set_weight(manager, &foreign, 100, &error) ==
           ARG_CGROUP_NOT_OWNED);
    puts("real foreign init.scope: StopUnit and weight mutation rejected");

    char name[128];
    snprintf(name, sizeof name, "arg-issue10-%ld.scope", (long)getpid());
    char description[256];
    assert(arg_cgroup_description(manager, name, description, sizeof description) ==
           ARG_CGROUP_OK);
    char property[300];
    snprintf(property, sizeof property, "Description=%s", description);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        execlp("systemd-run", "systemd-run", "--user", "--scope",
               "--slice=arg-app.slice", "--unit", name,
               "--property", property, "--property=CPUWeight=100",
               "/usr/bin/sleep", "300", (char *)NULL);
        _exit(127);
    }
    ArgCgroupUnit scope = {0};
    ArgCgroupSample sample = {0};
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        result = arg_cgroup_observe(manager, name, &scope, &error);
        if (result == ARG_CGROUP_OK && scope.owned) {
            result = arg_cgroup_sample(manager, &scope, &sample, &error);
            if (result == ARG_CGROUP_OK && sample.populated && sample.count) {
                break;
            }
            if (result == ARG_CGROUP_OK) {
                free(sample.pids);
                sample.pids = NULL;
            }
        }
        pause_observation();
    }
    if (result != ARG_CGROUP_OK || !sample.populated || !sample.count) {
        fprintf(stderr, "scope sample failed %d errno=%d %s owned=%d\n",
                result, error.system_errno, error.message, scope.owned);
    }
    assert(result == ARG_CGROUP_OK && sample.populated && sample.count);
    char actual[ARG_CGROUP_PATH_MAX];
    systemctl_group(name, actual, sizeof actual);
    assert(strcmp(actual, scope.control_group) == 0);
    for (size_t i = 0; i < sample.count; ++i) {
        char proc_path[128];
        snprintf(proc_path, sizeof proc_path, "/proc/%ld/cgroup", (long)sample.pids[i]);
        FILE *file = fopen(proc_path, "r");
        char membership[ARG_CGROUP_PATH_MAX + 8];
        assert(file && fgets(membership, sizeof membership, file));
        fclose(file);
        membership[strcspn(membership, "\n")] = 0;
        assert(strncmp(membership, "0::", 3) == 0 &&
               strcmp(membership + 3, scope.control_group) == 0);
    }
    printf("%s ControlGroup=%s populated=1 PIDs=%zu proc-membership=matched\n",
           name, actual, sample.count);
    free(sample.pids);
    assert(arg_cgroup_set_weight(manager, &scope, 777, &error) == ARG_CGROUP_OK);
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        assert(arg_cgroup_sample(manager, &scope, &sample, &error) == ARG_CGROUP_OK);
        free(sample.pids);
        if (sample.weight == 777) {
            break;
        }
        pause_observation();
    }
    assert(sample.weight == 777);
    FILE *streams[3];
    const char *files[] = { "cgroup.events", "cgroup.procs", "cpu.weight" };
    for (size_t i = 0; i < 3; ++i) {
        assert(open_file(manager->root_fd, scope.control_group, files[i],
                          &streams[i]) == ARG_CGROUP_OK);
        assert(setvbuf(streams[i], NULL, _IONBF, 0) == 0);
    }
    assert(arg_cgroup_stop(manager, &scope, &error) == ARG_CGROUP_OK);
    int status;
    assert(waitpid(child, &status, 0) == child);
    printf("scope CPUWeight=777 observed; StopUnit accepted; child reaped\n");
    test_removed_cgroup(manager, &scope, streams);
    const char *cleanup[] = { "arg-app.slice", "arg-agent.slice", "arg.slice" };
    for (size_t i = 0; i < 3; ++i) {
        ArgCgroupUnit unit;
        assert(arg_cgroup_observe(manager, cleanup[i], &unit, &error) == ARG_CGROUP_OK);
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            result = arg_cgroup_stop(manager, &unit, &error);
            if (result != ARG_CGROUP_RETRY) {
                break;
            }
            pause_observation();
        }
        if (result != ARG_CGROUP_OK) {
            fprintf(stderr, "cleanup %s failed %d %s\n", cleanup[i],
                    result, error.message);
        }
        assert(result == ARG_CGROUP_OK);
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            ArgCgroupUnit current;
            result = arg_cgroup_observe(manager, cleanup[i], &current, &error);
            if (result == ARG_CGROUP_MISSING ||
                (result == ARG_CGROUP_OK &&
                 strcmp(current.active_state, "inactive") == 0)) {
                break;
            }
            pause_observation();
        }
    }
    puts("owned verification slices stopped");
    arg_cgroup_close(manager);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--integration") == 0) {
        test_user_session();
        return 0;
    }
    assert(argc == 1);
    test_files();
    test_interrupted_reads();
    test_manager();
    puts("cgroup files and D-Bus ownership tests passed");
}
