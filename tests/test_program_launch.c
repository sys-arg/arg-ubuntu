#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define arg_session_inspect inspect_process
#include "../src/session_manager.c"
#undef arg_session_inspect
ArgResult arg_session_inspect(pid_t pid, ArgSessionPid *out);
long process_syscall(long number, ...);
#define syscall process_syscall
#include "../src/process_manager.c"
#undef syscall

static char scratch[4096], payload[4096], finish[4096], self[4096];
static ArgProcessManager *fixture;
static ArgRegistryStatus registry_status = { .state = ARG_REGISTRY_CURRENT, .generation = 7 };
static ArgResult policy_result = ARG_OK;
static unsigned prepare_calls;
static bool ready = true, fail_fork, fail_exec, fail_setsid, foreign_scope, fail_sample;
static bool wrong_membership, force_missing, empty_scope, fail_observe;
static bool invalidate_registry, change_permission;
static pid_t foreign_pid;
static pid_t unreadable_pid;
static pid_t reentered_pid;
static pid_t outside_pid;
static bool move_during_pin, pin_into_scope;
static bool fail_gate_pidfd;
static const char *outside_group = "/second-escape";
static ArgRegistryProgram registry_program;

ArgResult arg_session_inspect(pid_t pid, ArgSessionPid *out)
{
    ArgResult result = inspect_process(pid, out);
    /* Model only the kernel membership change after #20. All PID/start time,
     * UID, native executable and ancestry observations remain actual procfs. */
    if (result == ARG_OK && pid == reentered_pid) strcpy(out->cgroup, "/another-scope");
    if (result == ARG_OK && pid == outside_pid) strcpy(out->cgroup, outside_group);
    return result;
}

long process_syscall(long number, ...)
{
    va_list args; va_start(args, number);
    if (number == SYS_pidfd_open) {
        pid_t pid = va_arg(args, pid_t); int flags = va_arg(args, int);
        va_end(args);
        if (fail_gate_pidfd) { fail_gate_pidfd = false; errno = EACCES; return -1; }
        long fd = syscall(number, pid, flags);
        if (fd >= 0 && move_during_pin) {
            ArgSessionPid current; struct stat target;
            if (inspect_process(pid, &current) == ARG_OK && stat(payload, &target) == 0 &&
                current.executable_device == target.st_dev && current.executable_inode == target.st_ino) {
                move_during_pin = false;
                if (pin_into_scope) reentered_pid = pid;
                else outside_pid = pid;
            }
        }
        return fd;
    }
    assert(number == SYS_close_range);
    unsigned first = va_arg(args, unsigned), last = va_arg(args, unsigned);
    unsigned flags = va_arg(args, unsigned); va_end(args);
    return syscall(number, first, last, flags);
}

int __real_stat(const char *, struct stat *);
int __wrap_stat(const char *name, struct stat *out)
{
    char blocked[64];
    snprintf(blocked, sizeof blocked, "/proc/%ld/exe", (long)unreadable_pid);
    if (unreadable_pid && !strcmp(name, blocked)) { errno = EACCES; return -1; }
    if (!strcmp(name, "/usr/bin/systemd-run") || !strcmp(name, "/usr/bin/xterm"))
        name = self;
    return __real_stat(name, out);
}

int __real_faccessat(int, const char *, int, int);
int __wrap_faccessat(int fd, const char *name, int mode, int flags)
{
    if (!strcmp(name, "/usr/bin/systemd-run") || !strcmp(name, "/usr/bin/xterm"))
        name = self;
    return __real_faccessat(fd, name, mode, flags);
}

pid_t __real_fork(void);
pid_t __wrap_fork(void)
{
    if (fail_fork) { errno = EAGAIN; return -1; }
    return __real_fork();
}

pid_t __real_setsid(void);
pid_t __wrap_setsid(void)
{
    if (fail_setsid) { errno = EPERM; return -1; }
    return __real_setsid();
}

int __real_execve(const char *, char *const [], char *const []);
int __wrap_execve(const char *name, char *const argv[], char *const environment[])
{
    if (!strcmp(name, "/usr/bin/systemd-run")) {
        if (fail_exec) { errno = ENOENT; return -1; }
        return __real_execve(self, argv, environment);
    }
    return __real_execve(name, argv, environment);
}

ArgRegistryStatus arg_registry_status(const ArgRegistry *registry)
{
    (void)registry;
    return registry_status;
}

ArgResult arg_registry_ready_path(const ArgRegistry *registry, ArgProgramId program,
                                  const char **out)
{
    (void)registry; (void)program;
    *out = ready ? payload : NULL;
    return ready ? ARG_OK : ARG_UNAVAILABLE;
}

ArgResult arg_registry_find(const ArgRegistry *registry, ArgProgramId program,
                            const ArgRegistryProgram **out)
{
    (void)registry;
    registry_program.target = payload;
    registry_program.view.group = !strcmp(program, "codex") ? ARG_GROUP_AGENT : ARG_GROUP_APP;
    *out = &registry_program;
    return ARG_OK;
}

ArgResult arg_resource_prepare(ArgResourceController *resource)
{
    (void)resource;
    ++prepare_calls;
    if (invalidate_registry) registry_status.state = ARG_REGISTRY_SCANNING;
    if (change_permission) assert(chmod(payload, 0600) == 0);
    return policy_result;
}

ArgCgroupResult arg_cgroup_description(const ArgCgroupManager *manager, const char *name,
                                       char *out, size_t capacity)
{
    (void)manager;
    int length = snprintf(out, capacity, "ARG uid-%lu %s", (unsigned long)geteuid(), name);
    return length >= 0 && (size_t)length < capacity ? ARG_CGROUP_OK : ARG_CGROUP_INVALID;
}

static Process *lookup(const char *name)
{
    for (Process *p = fixture ? fixture->first : NULL; p; p = p->next)
        if (!strcmp(p->info.scope.name, name)) return p;
    return NULL;
}

static pid_t *members(const Process *process, size_t *count)
{
    *count = 0;
    pid_t *pids = calloc(512, sizeof *pids);
    assert(pids);
    DIR *directory = opendir("/proc");
    assert(directory);
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        char *tail;
        long value = strtol(entry->d_name, &tail, 10);
        if (*tail || value <= 0 || value > INT_MAX) continue;
        pid_t pid = (pid_t)value;
        if (getpgid(pid) != process->info.child_pid && pid != foreign_pid) continue;
        ArgSessionPid identity;
        if (arg_session_inspect(pid, &identity) == ARG_OK) {
            assert(*count < 512);
            pids[(*count)++] = pid;
        }
    }
    closedir(directory);
    return pids;
}

ArgCgroupResult arg_cgroup_observe(ArgCgroupManager *manager, const char *name,
                                  ArgCgroupUnit *out, ArgCgroupError *error)
{
    (void)manager;
    *error = (ArgCgroupError){0};
    Process *p = lookup(name);
    if (p && fail_observe) {
        *error = (ArgCgroupError){.result = ARG_CGROUP_RETRY, .system_errno = ETIMEDOUT};
        return ARG_CGROUP_RETRY;
    }
    if (!p || force_missing) return ARG_CGROUP_MISSING;
    size_t count;
    pid_t *pids = members(p, &count); free(pids);
    if (!count && p->info.child_reaped) return ARG_CGROUP_MISSING;
    ArgSessionPid identity;
    assert(arg_session_inspect(getpid(), &identity) == ARG_OK);
    *out = (ArgCgroupUnit){.owned = !foreign_scope, .transient = true, .device = 1, .inode = 2};
    strcpy(out->name, name);
    strcpy(out->description, p->info.scope.description);
    strcpy(out->slice, p->info.group == ARG_GROUP_AGENT ? "arg-agent.slice" : "arg-app.slice");
    strcpy(out->active_state, "active");
    strcpy(out->control_group, wrong_membership && p->info.group == ARG_GROUP_APP ? "/another-scope" : identity.cgroup);
    out->invocation_id[0] = 1;
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_sample(ArgCgroupManager *manager, const ArgCgroupUnit *unit,
                                 ArgCgroupSample *out, ArgCgroupError *error)
{
    (void)manager; (void)error;
    if (fail_sample) return ARG_CGROUP_RETRY;
    Process *p = lookup(unit->name);
    assert(p);
    *out = (ArgCgroupSample){0};
    if (empty_scope) return ARG_CGROUP_OK;
    out->pids = members(p, &out->count);
    out->populated = out->count != 0;
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_read_populated(int root, const char *path, bool *populated)
{
    (void)root; (void)path;
    *populated = false;
    return ARG_CGROUP_MISSING;
}

static void delay(void)
{
    struct timespec wait = {0, 10000000};
    nanosleep(&wait, NULL);
}

static int fake_runner(int argc, char **argv)
{
    assert(fcntl(3, F_GETFD) < 0 && errno == EBADF);
    assert(fcntl(4, F_GETFD) < 0 && errno == EBADF);
    if (getenv("ARG_LAUNCH_TEST_RUNNER_FAIL")) return 42;
    int first = 0;
    for (int i = 1; i < argc; ++i) if (!strcmp(argv[i], "--")) { first = i + 1; break; }
    assert(first && first < argc);
    if (!strcmp(argv[first], "/usr/bin/xterm")) {
        assert(!strcmp(argv[first + 3], "-e"));
        first += 4;
    } else {
        assert(argc - first == 6);
        assert(!strncmp(argv[first + 1], "--user-data-dir=/", sizeof "--user-data-dir=/" - 1));
        assert(!strcmp(argv[first + 2], "--no-first-run"));
        assert(!strcmp(argv[first + 3], "--no-default-browser-check"));
        assert(!strcmp(argv[first + 4], "--new-window"));
        assert(!strcmp(argv[first + 5], "https://www.google.com/"));
    }
    char *arguments[32];
    size_t count = 0;
    for (int i = first; i < argc; ++i) {
        assert(count < 30);
        arguments[count++] = argv[i];
    }
    if (getenv("ARG_LAUNCH_TEST_CHROME_CHILD")) arguments[count++] = "--type=renderer";
    arguments[count] = NULL;
    if (getenv("ARG_LAUNCH_TEST_DIRECT")) {
        __real_execve(argv[first], arguments, environ);
        return 127;
    }
    pid_t pid = __real_fork(); assert(pid >= 0);
    if (!pid) {
        __real_execve(argv[first], arguments, environ);
        _exit(127);
    }
    if (getenv("ARG_LAUNCH_TEST_DETACH")) return 0;
    int status;
    while (waitpid(pid, &status, 0) < 0) assert(errno == EINTR);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void copy_self(const char *name)
{
    int input = open(self, O_RDONLY | O_CLOEXEC);
    int output = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
    assert(input >= 0 && output >= 0);
    char buffer[16384]; ssize_t n;
    while ((n = read(input, buffer, sizeof buffer)) > 0) {
        size_t offset = 0;
        while (offset < (size_t)n) {
            ssize_t written = write(output, buffer + offset, (size_t)n - offset);
            assert(written > 0); offset += (size_t)written;
        }
    }
    assert(n == 0 && close(input) == 0 && close(output) == 0);
}

static void create_manager(void)
{
    assert(arg_process_create((ArgCgroupManager *)(uintptr_t)1,
                              (ArgResourceController *)(uintptr_t)2, &fixture) == ARG_OK);
}

static ArgResult launch(const char *program, uint64_t generation, ArgInstanceId *id,
                         ArgProcessInfo *error)
{
    return arg_process_launch(fixture, (ArgRegistry *)(uintptr_t)3, program, generation, id, error);
}

static ArgProcessInfo wait_state(ArgInstanceId id, ArgInstanceState state)
{
    ArgProcessInfo info;
    for (unsigned i = 0; i < 300; ++i) {
        assert(arg_process_poll(fixture) == ARG_OK);
        assert(arg_process_find(fixture, id, &info) == ARG_OK);
        if (info.state == state) return info;
        delay();
    }
    fprintf(stderr, "state=%d stage=%d error=%d expected=%d\n", info.state, info.stage,
            info.system_errno, state);
    assert(false);
    return info;
}

static void finish_manager(void)
{
    int fd = open(finish, O_WRONLY | O_CREAT | O_CLOEXEC, 0600); assert(fd >= 0); close(fd);
    bool done = false;
    for (unsigned i = 0; i < 300; ++i) {
        arg_process_poll(fixture);
        for (Process *p = fixture->first; p; p = p->next)
            if (p->ever_running && p->info.child_reaped && p->scope_empty && pm_main_ended(p)) {
                bool success = WIFEXITED(p->info.child_wait_status) && WEXITSTATUS(p->info.child_wait_status) == 0;
                assert(p->info.state == (success ? ARG_INSTANCE_EXITED : ARG_INSTANCE_FAILED));
            }
        if (arg_process_destroy(fixture) == ARG_OK) { done = true; fixture = NULL; break; }
        delay();
    }
    assert(done && unlink(finish) == 0);
}

static unsigned descriptors(void)
{
    DIR *directory = opendir("/proc/self/fd"); assert(directory);
    unsigned count = 0;
    while (readdir(directory)) ++count;
    closedir(directory);
    return count;
}

static void test_sessions(void)
{
    ArgSession *a = NULL, *b = NULL;
    ArgInstanceId first = {{1, 2}}, second = {{1, 3}};
    assert(arg_session_create(first, &a) == ARG_OK);
    assert(arg_session_create(first, &b) == ARG_FAILED && !b);
    assert(arg_session_create(second, &b) == ARG_OK);
    assert(strcmp(arg_session_profile(a), arg_session_profile(b)));
    struct stat st;
    assert(stat(arg_session_profile(a), &st) == 0 && (st.st_mode & 0777) == 0700);
    arg_session_release(a); arg_session_release(b);
    assert(chmod(scratch, 0755) == 0);
    assert(arg_session_create(first, &a) == ARG_FAILED && !a);
    assert(chmod(scratch, 0700) == 0);
    struct sigaction saved, ignored = {.sa_handler = SIG_IGN};
    sigemptyset(&ignored.sa_mask);
    assert(sigaction(SIGCHLD, &ignored, &saved) == 0);
    ArgProcessManager *rejected = NULL;
    assert(arg_process_create((ArgCgroupManager *)(uintptr_t)1,
                              (ArgResourceController *)(uintptr_t)2, &rejected) == ARG_UNAVAILABLE);
    assert(!rejected && sigaction(SIGCHLD, &saved, NULL) == 0);
}

static void test_foreign_process(void)
{
    create_manager();
    foreign_pid = __real_fork(); assert(foreign_pid >= 0);
    if (!foreign_pid) {
        char *argv[] = {payload, NULL};
        __real_execve(payload, argv, environ); _exit(127);
    }
    ArgSessionPid identity;
    for (unsigned i = 0; i < 100; ++i) {
        if (arg_session_inspect(foreign_pid, &identity) == ARG_OK &&
            identity.executable_inode != 0) break;
        delay();
    }
    assert(setenv("ARG_LAUNCH_TEST_RUNNER_FAIL", "1", 1) == 0);
    ArgInstanceId id; ArgProcessInfo error, info;
    assert(launch("codex", 7, &id, &error) == ARG_OK);
    unsetenv("ARG_LAUNCH_TEST_RUNNER_FAIL");
    for (unsigned i = 0; i < 30; ++i) {
        arg_process_poll(fixture);
        assert(arg_process_find(fixture, id, &info) == ARG_OK);
        assert(info.state != ARG_INSTANCE_RUNNING && !info.main_pid_confirmed);
        delay();
    }
    assert(kill(foreign_pid, 0) == 0); /* Manager did not signal or reap it. */
    assert(kill(foreign_pid, SIGTERM) == 0);
    int status; assert(waitpid(foreign_pid, &status, 0) == foreign_pid);
    foreign_pid = 0;
    finish_manager();
}

static void test_admission(void)
{
    create_manager();
    ArgInstanceId id;
    ArgProcessInfo error;
    assert(launch("claude", 7, &id, &error) == ARG_UNSUPPORTED);
    ready = false;
    assert(launch("codex", 7, &id, &error) == ARG_UNAVAILABLE);
    assert(error.stage == ARG_LAUNCH_REGISTRY && !id.words[0] && !id.words[1]);
    ready = true;
    assert(launch("codex", 6, &id, &error) == ARG_UNAVAILABLE);
    registry_status.state = ARG_REGISTRY_SCANNING;
    assert(launch("codex", 7, &id, &error) == ARG_UNAVAILABLE);
    registry_status.state = ARG_REGISTRY_FAILED;
    assert(launch("chrome", 7, &id, &error) == ARG_UNAVAILABLE);
    registry_status.state = ARG_REGISTRY_CURRENT;
    assert(prepare_calls == 0 && arg_process_count(fixture) == 0);
    policy_result = ARG_BUSY;
    assert(launch("codex", 7, &id, &error) == ARG_BUSY && error.stage == ARG_LAUNCH_POLICY);
    assert(arg_process_count(fixture) == 0 && prepare_calls == 1);
    policy_result = ARG_OK;
    invalidate_registry = true;
    assert(launch("codex", 7, &id, &error) == ARG_UNAVAILABLE && error.stage == ARG_LAUNCH_REGISTRY);
    invalidate_registry = false; registry_status.state = ARG_REGISTRY_CURRENT;
    change_permission = true;
    assert(launch("codex", 7, &id, &error) == ARG_FAILED && error.stage == ARG_LAUNCH_EXEC &&
           error.system_errno == EACCES);
    change_permission = false; assert(chmod(payload, 0700) == 0);
    assert(arg_process_count(fixture) == 0);
    fail_fork = true;
    assert(launch("chrome", 7, &id, &error) == ARG_FAILED && error.stage == ARG_LAUNCH_FORK);
    fail_fork = false;
    assert(arg_process_count(fixture) == 0);
    assert(arg_process_destroy(fixture) == ARG_OK); fixture = NULL;
}

static void test_running(void)
{
    create_manager();
    ArgInstanceId agent, app;
    ArgProcessInfo error, a, b;
    unsigned previous = prepare_calls;
    assert(launch("codex", 7, &agent, &error) == ARG_OK);
    assert(launch("chrome", 7, &app, &error) == ARG_OK);
    assert(prepare_calls == previous + 2 && !pm_id(agent, app));
    assert(arg_process_count(fixture) == 2);
    assert(arg_process_find(fixture, agent, &a) == ARG_OK && a.state == ARG_INSTANCE_STARTING);
    assert(!a.main_pid_confirmed && arg_process_destroy(fixture) == ARG_BUSY);
    a = wait_state(agent, ARG_INSTANCE_RUNNING); b = wait_state(app, ARG_INSTANCE_RUNNING);
    assert(a.main_pid_confirmed && b.main_pid_confirmed && a.main_pid != b.main_pid);
    assert(a.child_pid != a.main_pid && a.child_start_time && a.main_start_time);
    assert(getsid(a.child_pid) == a.child_pid && a.runner_exec_confirmed);
    assert(a.scope_confirmed && a.owned_and_populated && b.scope_confirmed);
    assert(!a.profile[0] && b.profile[0] == '/' && a.scope_generation != b.scope_generation);
    uint64_t generation = a.scope_generation;
    fail_sample = true;
    a = wait_state(agent, ARG_INSTANCE_UNKNOWN);
    assert(!a.main_pid_confirmed && !a.child_reaped && a.scope_generation == generation);
    fail_sample = false;
    a = wait_state(agent, ARG_INSTANCE_RUNNING);
    assert(a.scope_generation == generation);
    Process *tracked = lookup(a.scope.name);
    assert(tracked);
    uint64_t confirmed_start = tracked->info.main_start_time;
    ++tracked->info.main_start_time; /* An observed PID must retain its identity. */
    a = wait_state(agent, ARG_INSTANCE_UNKNOWN);
    assert(!a.main_pid_confirmed && a.scope_generation == generation);
    tracked->info.main_start_time = confirmed_start;
    a = wait_state(agent, ARG_INSTANCE_RUNNING);
    foreign_scope = true;
    a = wait_state(agent, ARG_INSTANCE_UNKNOWN);
    assert(!a.main_pid_confirmed && !a.scope_confirmed);
    foreign_scope = false;
    finish_manager();
}

static void test_failures(void)
{
    ArgInstanceId id;
    ArgProcessInfo error, info;
    create_manager(); fail_exec = true;
    assert(launch("codex", 7, &id, &error) == ARG_OK);
    info = wait_state(id, ARG_INSTANCE_FAILED);
    assert(info.stage == ARG_LAUNCH_EXEC && info.system_errno == ENOENT && !info.runner_exec_confirmed);
    fail_observe = true;
    for (unsigned i = 0; i < 3; ++i) {
        assert(arg_process_poll(fixture) == ARG_OK);
        assert(arg_process_find(fixture, id, &info) == ARG_OK);
        assert(info.state == ARG_INSTANCE_FAILED && info.stage == ARG_LAUNCH_EXEC && info.system_errno == ENOENT);
        assert(info.cgroup_error.result == ARG_CGROUP_RETRY && info.cgroup_error.system_errno == ETIMEDOUT);
    }
    fail_observe = false;
    fail_exec = false; finish_manager();

    create_manager(); fail_setsid = true;
    assert(launch("codex", 7, &id, &error) == ARG_OK);
    info = wait_state(id, ARG_INSTANCE_FAILED);
    assert(info.stage == ARG_LAUNCH_SETSID && info.system_errno == EPERM);
    fail_observe = true;
    assert(arg_process_poll(fixture) == ARG_OK);
    assert(arg_process_find(fixture, id, &info) == ARG_OK);
    assert(info.state == ARG_INSTANCE_FAILED && info.stage == ARG_LAUNCH_SETSID && info.system_errno == EPERM);
    assert(info.cgroup_error.result == ARG_CGROUP_RETRY && info.cgroup_error.system_errno == ETIMEDOUT);
    fail_observe = false;
    fail_setsid = false; finish_manager();

    create_manager(); assert(setenv("ARG_LAUNCH_TEST_RUNNER_FAIL", "1", 1) == 0);
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    info = wait_state(id, ARG_INSTANCE_FAILED);
    assert(!info.main_pid_confirmed && info.child_reaped &&
           WIFEXITED(info.child_wait_status) && WEXITSTATUS(info.child_wait_status) == 42);
    unsetenv("ARG_LAUNCH_TEST_RUNNER_FAIL"); finish_manager();
}

static void test_identity(void)
{
    create_manager();
    ArgInstanceId id; ArgProcessInfo error, info;
    wrong_membership = true;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    for (unsigned i = 0; i < 10; ++i) { arg_process_poll(fixture); delay(); }
    assert(arg_process_find(fixture, id, &info) == ARG_OK && !info.main_pid_confirmed);
    /* A later matching path must not silently adopt a different scope. */
    wrong_membership = false;
    info = wait_state(id, ARG_INSTANCE_UNKNOWN);
    assert(info.system_errno == ESTALE);
    force_missing = true;
    finish_manager(); force_missing = false;
}

static void test_scope_escape_handoff(bool direct)
{
    create_manager();
    if (direct) assert(setenv("ARG_LAUNCH_TEST_DIRECT", "1", 1) == 0);
    wrong_membership = true;
    ArgInstanceId id; ArgProcessInfo error;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    ArgProcessInfo info = wait_state(id, ARG_INSTANCE_UNKNOWN);
    assert(info.scope_escaped && info.scope_confirmed && !info.main_pid_confirmed);
    if (direct)
        assert(info.escaped_pid == info.child_pid && info.escaped_start_time == info.child_start_time);
    else assert(info.escaped_pid != info.child_pid && info.escaped_start_time >= info.child_start_time);
    assert(info.escaped_cgroup[0] == '/' && strcmp(info.escaped_cgroup, info.scope.control_group));
    assert(info.stage == ARG_LAUNCH_SCOPE && info.system_errno == EXDEV);
    force_missing = true;
    finish_manager();
    force_missing = wrong_membership = false;
    unsetenv("ARG_LAUNCH_TEST_DIRECT");
}

static void test_escape_reentry(void)
{
    create_manager(); wrong_membership = true;
    ArgInstanceId id; ArgProcessInfo error;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    ArgProcessInfo info = wait_state(id, ARG_INSTANCE_UNKNOWN);
    assert(info.scope_escaped);
    pid_t main = info.escaped_pid;
    uint64_t start = info.escaped_start_time, generation = info.scope_generation;
    reentered_pid = main;
    info = wait_state(id, ARG_INSTANCE_RUNNING);
    assert(!info.scope_escaped && info.main_pid_confirmed);
    assert(info.main_pid == main && info.main_start_time == start && info.scope_generation == generation);
    assert(info.escaped_pid == main && info.escaped_start_time == start);
    reentered_pid = 0;
    info = wait_state(id, ARG_INSTANCE_UNKNOWN);
    assert(info.scope_escaped && info.escaped_pid == main && info.escaped_start_time == start);
    force_missing = true; finish_manager();
    force_missing = wrong_membership = false;
}

static void test_escape_after_reap(bool missing, bool reescape, bool direct)
{
    /* Adopt only this test's orphan so it can be explicitly reaped after its
     * launcher exits. The Process Manager still owns only its direct child. */
    int previous;
    assert(prctl(PR_GET_CHILD_SUBREAPER, &previous) == 0);
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    if (direct) assert(setenv("ARG_LAUNCH_TEST_DIRECT", "1", 1) == 0);
    create_manager(); wrong_membership = true;
    ArgInstanceId id; ArgProcessInfo error, info;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    info = wait_state(id, ARG_INSTANCE_UNKNOWN);
    assert(info.scope_escaped && (direct ? info.escaped_pid == info.child_pid : info.escaped_pid != info.child_pid));
    pid_t main = info.escaped_pid;
    uint64_t start = info.escaped_start_time;
    char cgroup[ARG_CGROUP_PATH_MAX]; strcpy(cgroup, info.escaped_cgroup);
    if (reescape) {
        reentered_pid = main;
        info = wait_state(id, ARG_INSTANCE_RUNNING);
        assert(!info.scope_escaped && info.main_pid_confirmed);
    }
    if (!direct) {
        assert(kill(info.child_pid, SIGTERM) == 0); /* Known unreaped test launcher. */
        for (unsigned i = 0; i < 300; ++i) {
            assert(arg_process_poll(fixture) == ARG_OK);
            assert(arg_process_find(fixture, id, &info) == ARG_OK);
            if (info.child_reaped) break;
            delay();
        }
        assert(info.child_reaped);
    }
    empty_scope = !missing; force_missing = missing;
    if (reescape) {
        /* Make the second escape occur only AFTER reaping and losing the
         * original scope's candidates, without an intervening poll. */
        reentered_pid = 0; outside_pid = main;
        strcpy(cgroup, outside_group);
    }
    for (unsigned i = 0; i < 4; ++i) {
        assert(arg_process_poll(fixture) == ARG_OK);
        assert(arg_process_find(fixture, id, &info) == ARG_OK);
        assert(info.state == ARG_INSTANCE_UNKNOWN && info.scope_escaped);
        assert(!info.main_pid_confirmed && info.main_pid == main && info.main_start_time == start);
        assert(info.escaped_pid == main && info.escaped_start_time == start);
        assert(!strcmp(info.escaped_cgroup, cgroup));
        if (direct) assert(!info.child_reaped);
        assert(arg_process_destroy(fixture) == ARG_BUSY);
    }
    ArgSessionPid alive;
    assert(arg_session_inspect(main, &alive) == ARG_OK && alive.start_time == start);
    unreadable_pid = main;
    assert(arg_process_poll(fixture) == ARG_OK);
    assert(arg_process_find(fixture, id, &info) == ARG_OK && info.scope_escaped);
    assert(info.escaped_pid == main && info.escaped_start_time == start && arg_process_destroy(fixture) == ARG_BUSY);
    fail_observe = true;
    assert(arg_process_poll(fixture) == ARG_OK);
    assert(arg_process_find(fixture, id, &info) == ARG_OK && info.scope_escaped);
    assert(info.escaped_pid == main && info.escaped_start_time == start);
    assert(!strcmp(info.escaped_cgroup, cgroup) && arg_process_destroy(fixture) == ARG_BUSY);
    unreadable_pid = 0; fail_observe = false;
    if (direct) {
        finish_manager();
    } else {
        int fd = open(finish, O_WRONLY | O_CREAT | O_CLOEXEC, 0600); assert(fd >= 0); close(fd);
        int status; assert(waitpid(main, &status, 0) == main && WIFEXITED(status));
        /* The exact pidfd exit now permits resolution, never the earlier scope
         * disappearance or the parent's successful waitpid alone. */
        assert(arg_process_poll(fixture) == ARG_OK);
        assert(arg_process_find(fixture, id, &info) == ARG_OK && !info.scope_escaped);
        assert(info.escaped_pid == main && info.escaped_start_time == start);
        assert(info.state == ARG_INSTANCE_FAILED || info.state == ARG_INSTANCE_EXITED);
        assert(arg_process_destroy(fixture) == ARG_OK); fixture = NULL;
        assert(unlink(finish) == 0);
    }
    outside_pid = 0;
    empty_scope = force_missing = wrong_membership = false;
    unsetenv("ARG_LAUNCH_TEST_DIRECT");
    assert(prctl(PR_SET_CHILD_SUBREAPER, previous) == 0);
}

static void test_pin_membership_change(bool into_scope)
{
    create_manager(); wrong_membership = into_scope;
    pin_into_scope = into_scope; move_during_pin = true;
    ArgInstanceId id; ArgProcessInfo error, info;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    info = wait_state(id, into_scope ? ARG_INSTANCE_RUNNING : ARG_INSTANCE_UNKNOWN);
    assert(!move_during_pin && info.main_pid > 0);
    Process *p = lookup(info.scope.name);
    assert(p && p->main_fd >= 0 && !pm_main_ended(p));
    if (!into_scope) {
        assert(info.scope_escaped && !info.main_pid_confirmed);
        assert(info.escaped_pid == info.main_pid && !strcmp(info.escaped_cgroup, outside_group));
    } else assert(info.main_pid_confirmed && !info.scope_escaped);
    /* No further live /proc observation: only the FD acquired across the
     * membership change can provide the eventual termination proof. */
    unreadable_pid = info.main_pid; force_missing = true;
    finish_manager();
    unreadable_pid = outside_pid = reentered_pid = 0;
    wrong_membership = force_missing = pin_into_scope = false;
}

static void test_retired_pidfd(void)
{
    create_manager();
    ArgInstanceId app, agent; ArgProcessInfo error;
    assert(launch("chrome", 7, &app, &error) == ARG_OK);
    assert(launch("codex", 7, &agent, &error) == ARG_OK);
    ArgProcessInfo stopped = wait_state(app, ARG_INSTANCE_RUNNING);
    (void)wait_state(agent, ARG_INSTANCE_RUNNING);
    unsigned before = descriptors();
    assert(kill(stopped.main_pid, SIGTERM) == 0); /* Confirmed owned test payload. */
    stopped = wait_state(app, ARG_INSTANCE_FAILED);
    assert(stopped.child_reaped && descriptors() == before - 2); /* Main and launch-root FDs. */
    for (unsigned i = 0; i < 4; ++i) assert(arg_process_poll(fixture) == ARG_OK);
    assert(descriptors() == before - 2);
    ArgProcessInfo running;
    assert(arg_process_find(fixture, agent, &running) == ARG_OK && running.state == ARG_INSTANCE_RUNNING);
    assert(arg_process_count(fixture) == 2 && arg_process_destroy(fixture) == ARG_BUSY);
    finish_manager();
}

static void test_chrome_title(void)
{
    assert(setenv("ARG_LAUNCH_TEST_FLATTEN", "1", 1) == 0);
    create_manager();
    ArgInstanceId id; ArgProcessInfo error;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    ArgProcessInfo info = wait_state(id, ARG_INSTANCE_RUNNING);
    assert(info.main_pid_confirmed && !info.scope_escaped);
    finish_manager();
    test_scope_escape_handoff(true);
    test_scope_escape_handoff(false);
    assert(setenv("ARG_LAUNCH_TEST_CHROME_CHILD", "1", 1) == 0);
    create_manager();
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    for (unsigned i = 0; i < 30; ++i) {
        arg_process_poll(fixture);
        assert(arg_process_find(fixture, id, &info) == ARG_OK);
        assert(info.state != ARG_INSTANCE_RUNNING && !info.main_pid_confirmed && !info.scope_escaped);
        delay();
    }
    finish_manager();
    unsetenv("ARG_LAUNCH_TEST_CHROME_CHILD");
    unsetenv("ARG_LAUNCH_TEST_FLATTEN");
}

static int remove_one(const char *name, const struct stat *st, int type, struct FTW *walk)
{
    (void)st; (void)type; (void)walk;
    return remove(name);
}

int main(int argc, char **argv)
{
    if (!strcmp(argv[0], "/usr/bin/systemd-run")) return fake_runner(argc, argv);
    if (getenv("ARG_LAUNCH_TEST_PAYLOAD") && !strcmp(argv[0], getenv("ARG_LAUNCH_TEST_PAYLOAD"))) {
        if (getenv("ARG_LAUNCH_TEST_QUICK_EXIT")) return 0;
        if (getenv("ARG_LAUNCH_TEST_FLATTEN")) {
            char *end = argv[argc - 1] + strlen(argv[argc - 1]);
            for (char *at = argv[0]; at < end; ++at) if (!*at) *at = ' ';
        }
        const char *done = getenv("ARG_LAUNCH_TEST_FINISH");
        for (unsigned i = 0; i < 1000 && access(done, F_OK) < 0; ++i) delay();
        return 0;
    }
    ssize_t length = readlink("/proc/self/exe", self, sizeof self - 1);
    assert(length > 0); self[length] = '\0';
    strcpy(scratch, "/tmp/arg-launch-test-XXXXXX"); assert(mkdtemp(scratch));
    assert(snprintf(payload, sizeof payload, "%s/payload", scratch) > 0);
    assert(snprintf(finish, sizeof finish, "%s/finish", scratch) > 0);
    copy_self(payload);
    assert(setenv("XDG_RUNTIME_DIR", scratch, 1) == 0);
    assert(setenv("ARG_LAUNCH_TEST_PAYLOAD", payload, 1) == 0);
    assert(setenv("ARG_LAUNCH_TEST_FINISH", finish, 1) == 0);
    ArgSessionPid identity;
    assert(arg_session_inspect(getpid(), &identity) == ARG_OK && identity.uid == geteuid());
    unsigned before = descriptors();
    test_sessions(); test_admission(); test_running(); test_failures(); test_identity();
    test_foreign_process(); test_scope_escape_handoff(true); test_scope_escape_handoff(false);
    test_escape_after_reap(false, false, false); test_escape_after_reap(true, false, false);
    test_escape_after_reap(false, true, false); test_escape_after_reap(true, true, false);
    test_escape_after_reap(true, true, true);
    test_pin_membership_change(false); test_pin_membership_change(true); test_retired_pidfd();
    test_escape_reentry();
    test_chrome_title();
    assert(descriptors() == before);
    errno = 0; assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(nftw(scratch, remove_one, 16, FTW_DEPTH | FTW_PHYS) == 0);
    puts("program launch tests passed");
    return 0;
}
