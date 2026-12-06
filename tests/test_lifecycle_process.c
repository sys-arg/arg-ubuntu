#define _GNU_SOURCE
/* Reuse #17's real fork/exec/procfs peers. No GUI or live systemd mutation. */
#define main program_launch_tests_main
#include "test_program_launch.c"
#undef main
#include "lifecycle_process_adapter.h"

static FILE *lifecycle_fopen(const char *path, const char *mode);
#define fopen lifecycle_fopen
#include "../src/lifecycle_manager.c"
#undef fopen

static FILE *lifecycle_fopen(const char *path, const char *mode)
{
    char expected[64];
    snprintf(expected, sizeof expected, "/proc/%ld/cgroup", (long)reentered_pid);
    if (reentered_pid && !strcmp(path, expected)) {
        static char member[] = "0::/another-scope\n";
        return fmemopen(member, sizeof member - 1, "r");
    }
    return fopen(path, mode);
}

ArgCgroupResult arg_cgroup_confirm_scope_end(ArgCgroupManager *manager,
    const ArgCgroupUnit *scope, ArgCgroupError *error)
{
    assert(manager); *error = (ArgCgroupError){0};
    Process *p = lookup(scope->name); assert(p);
    if (fail_observe) {
        *error = (ArgCgroupError){.result = ARG_CGROUP_RETRY, .system_errno = ETIMEDOUT};
        return ARG_CGROUP_RETRY;
    }
    if (foreign_scope) return ARG_CGROUP_NOT_OWNED;
    if (force_missing) return ARG_CGROUP_OK;
    size_t count; pid_t *pids = members(p, &count); free(pids);
    return p->info.child_reaped && !count ? ARG_CGROUP_OK : ARG_CGROUP_RETRY;
}

ArgCgroupResult arg_cgroup_stop(ArgCgroupManager *manager,
    const ArgCgroupUnit *scope, ArgCgroupError *error)
{
    assert(manager); *error = (ArgCgroupError){0};
    Process *p = lookup(scope->name); assert(p && !foreign_scope && p->info.main_pid_confirmed);
    ArgSessionPid current;
    assert(arg_session_inspect(p->info.main_pid, &current) == ARG_OK);
    assert(current.start_time == p->info.main_start_time && current.uid == geteuid());
    assert(!strcmp(current.cgroup, scope->control_group));
    /* Fixture Stop affects only this test's previously verified payload. */
    assert(kill(current.pid, SIGTERM) == 0);
    return ARG_CGROUP_OK;
}

static ArgLifecycleManager *lifecycle(void)
{
    ArgLifecycleManager *m;
    assert(arg_lifecycle_create(fixture->cgroup, arg_lifecycle_process_source(fixture), &m) == ARG_OK);
    return m;
}

static ArgLifecycleInfo lifecycle_wait(ArgLifecycleManager *m, ArgInstanceId id, bool ended)
{
    ArgLifecycleInfo v;
    for (unsigned i = 0; i < 300; ++i) {
        assert(arg_lifecycle_poll(m) == ARG_OK);
        assert(arg_lifecycle_find(m, id, &v) == ARG_OK);
        if (ended ? v.termination_confirmed && v.cleanup_complete : v.state == ARG_INSTANCE_RUNNING)
            return v;
        delay();
    }
    fprintf(stderr, "lifecycle timeout state=%d stage=%d errno=%d\n", v.state, v.stage, v.system_errno);
    assert(false); return v;
}

static void escaped_natural_exit(bool missing, bool late)
{
    create_manager(); ArgLifecycleManager *m = lifecycle(); wrong_membership = true;
    ArgInstanceId id; ArgProcessInfo error;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    ArgProcessInfo escaped = wait_state(id, ARG_INSTANCE_UNKNOWN);
    assert(escaped.scope_escaped);
    force_missing = missing;
    ArgLifecycleInfo v;
    if (!late) {
        assert(arg_lifecycle_poll(m) == ARG_OK);
        assert(arg_lifecycle_find(m, id, &v) == ARG_OK && !v.termination_confirmed);
        assert(v.state == ARG_INSTANCE_UNKNOWN && kill(escaped.main_pid, 0) == 0);
        assert(arg_lifecycle_destroy(m) == ARG_BUSY);
    }
    int fd = open(finish, O_CREAT | O_WRONLY | O_CLOEXEC, 0600); assert(fd >= 0); close(fd);
    if (late) {
        ArgProcessInfo ended = wait_state(id, ARG_INSTANCE_FAILED);
        assert(ended.child_reaped && ended.main_pid == escaped.main_pid && arg_lifecycle_count(m) == 0);
    }
    v = lifecycle_wait(m, id, true); /* No re-entry and no Stop request. */
    assert(!v.stop_accepted && v.cleanup_complete && access(escaped.profile, F_OK) < 0);
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).all_programs_stopped);
    assert(arg_lifecycle_destroy(m) == ARG_OK && arg_process_destroy(fixture) == ARG_OK);
    fixture = NULL; assert(unlink(finish) == 0); force_missing = wrong_membership = false;
}

static void failed_launch_proof(void)
{
    create_manager(); ArgLifecycleManager *m = lifecycle(); fail_exec = true;
    ArgInstanceId id; ArgProcessInfo error;
    assert(launch("codex", 7, &id, &error) == ARG_OK);
    ArgLifecycleInfo v = lifecycle_wait(m, id, true);
    assert(v.state == ARG_INSTANCE_FAILED && v.result == ARG_FAILED && v.system_errno == ENOENT);
    assert(v.launch_stage == ARG_LAUNCH_EXEC && v.launch_errno == ENOENT && v.cleanup_complete);
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(arg_lifecycle_find(m, id, &v) == ARG_OK && v.system_errno == ENOENT);
    assert(arg_lifecycle_destroy(m) == ARG_OK && arg_process_destroy(fixture) == ARG_OK);
    fixture = NULL; fail_exec = false;
}

static void failed_gate_diagnostic(void)
{
    create_manager(); ArgLifecycleManager *m = lifecycle(); fail_gate_pidfd = true;
    ArgInstanceId id; ArgProcessInfo error, source;
    assert(launch("chrome", 7, &id, &error) == ARG_OK && !fail_gate_pidfd);
    assert(arg_process_find(fixture, id, &source) == ARG_OK);
    assert(source.state == ARG_INSTANCE_FAILED && source.stage == ARG_LAUNCH_IDENTITY);
    assert(source.system_errno == EACCES && !source.runner_exec_confirmed);
    fail_observe = true; /* First Lifecycle poll must still see the gate cause. */
    assert(arg_lifecycle_poll(m) == ARG_OK);
    ArgLifecycleInfo v;
    assert(arg_lifecycle_find(m, id, &v) == ARG_OK && !v.termination_confirmed);
    assert(v.launch_result == ARG_FAILED && v.launch_stage == ARG_LAUNCH_IDENTITY && v.launch_errno == EACCES);
    assert(arg_process_find(fixture, id, &source) == ARG_OK);
    assert(source.stage == ARG_LAUNCH_IDENTITY && source.system_errno == EACCES);
    assert(source.cgroup_error.result == ARG_CGROUP_RETRY && source.cgroup_error.system_errno == ETIMEDOUT);
    fail_observe = false; v = lifecycle_wait(m, id, true);
    assert(v.state == ARG_INSTANCE_FAILED && v.result == ARG_FAILED && v.system_errno == EACCES);
    assert(v.launch_stage == ARG_LAUNCH_IDENTITY && v.launch_errno == EACCES && v.cleanup_complete);
    assert(arg_process_find(fixture, id, &source) == ARG_OK && source.payload_not_started);
    assert(source.child_reaped && source.stage == ARG_LAUNCH_IDENTITY && source.system_errno == EACCES);
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(arg_lifecycle_find(m, id, &v) == ARG_OK && v.launch_errno == EACCES);
    assert(arg_lifecycle_destroy(m) == ARG_OK && arg_process_destroy(fixture) == ARG_OK);
    fixture = NULL;
}

static void unobserved_invocation(bool failed)
{
    create_manager(); ArgLifecycleManager *m = lifecycle();
    assert(setenv(failed ? "ARG_LAUNCH_TEST_RUNNER_FAIL" : "ARG_LAUNCH_TEST_QUICK_EXIT", "1", 1) == 0);
    ArgInstanceId id; ArgProcessInfo error, before;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    assert(arg_process_find(fixture, id, &before) == ARG_OK && !before.main_pid);
    siginfo_t ended;
    assert(waitid(P_PID, (id_t)before.child_pid, &ended, WEXITED | WNOWAIT) == 0);
    /* First Process poll occurs only AFTER the synchronous root is dead. */
    ArgLifecycleInfo v = lifecycle_wait(m, id, true);
    assert(!v.main_pid && v.cleanup_complete && !v.stop.requested);
    assert(v.state == (failed ? ARG_INSTANCE_FAILED : ARG_INSTANCE_EXITED));
    ArgProcessInfo source;
    assert(arg_process_find(fixture, id, &source) == ARG_OK && source.invocation_exited);
    assert(source.child_reaped && WIFEXITED(source.child_wait_status));
    assert(WEXITSTATUS(source.child_wait_status) == (failed ? 42 : 0));
    assert(access(before.profile, F_OK) < 0);
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).all_programs_stopped);
    assert(arg_lifecycle_destroy(m) == ARG_OK && arg_process_destroy(fixture) == ARG_OK);
    fixture = NULL;
    unsetenv(failed ? "ARG_LAUNCH_TEST_RUNNER_FAIL" : "ARG_LAUNCH_TEST_QUICK_EXIT");
}

static void unobserved_live_profile(void)
{
    int previous; assert(prctl(PR_GET_CHILD_SUBREAPER, &previous) == 0);
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    create_manager(); ArgLifecycleManager *m = lifecycle();
    assert(setenv("ARG_LAUNCH_TEST_DETACH", "1", 1) == 0);
    ArgInstanceId id; ArgProcessInfo error, root;
    assert(launch("chrome", 7, &id, &error) == ARG_OK);
    assert(arg_process_find(fixture, id, &root) == ARG_OK);
    siginfo_t ended; assert(waitid(P_PID, (id_t)root.child_pid, &ended, WEXITED | WNOWAIT) == 0);
    pid_t payload_pid = 0; struct stat target; assert(stat(payload, &target) == 0);
    for (unsigned i = 0; i < 300 && !payload_pid; ++i) {
        size_t count; pid_t *pids = members(lookup(root.scope.name), &count);
        for (size_t n = 0; n < count; ++n) {
            ArgSessionPid native;
            if (inspect_process(pids[n], &native) == ARG_OK && native.executable_inode == target.st_ino &&
                native.executable_device == target.st_dev) payload_pid = pids[n];
        }
        free(pids); if (!payload_pid) delay();
    }
    assert(payload_pid > 0); force_missing = true;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    ArgLifecycleInfo v;
    assert(arg_lifecycle_find(m, id, &v) == ARG_OK && !v.termination_confirmed);
    assert(v.state == ARG_INSTANCE_UNKNOWN && !v.main_pid);
    assert(kill(payload_pid, 0) == 0 && access(root.profile, F_OK) == 0);
    assert(arg_lifecycle_destroy(m) == ARG_BUSY);
    int fd = open(finish, O_CREAT | O_WRONLY | O_CLOEXEC, 0600); assert(fd >= 0); close(fd);
    int status; assert(waitpid(payload_pid, &status, 0) == payload_pid);
    (void)lifecycle_wait(m, id, true);
    assert(arg_lifecycle_destroy(m) == ARG_OK && arg_process_destroy(fixture) == ARG_OK);
    fixture = NULL; assert(unlink(finish) == 0); force_missing = false;
    unsetenv("ARG_LAUNCH_TEST_DETACH");
    assert(prctl(PR_SET_CHILD_SUBREAPER, previous) == 0);
}

static void reentry_selected_stop(void)
{
    create_manager(); ArgLifecycleManager *m = lifecycle(); wrong_membership = true;
    ArgInstanceId app, agent; ArgProcessInfo error;
    assert(launch("chrome", 7, &app, &error) == ARG_OK);
    ArgProcessInfo escaped = wait_state(app, ARG_INSTANCE_UNKNOWN);
    assert(arg_lifecycle_poll(m) == ARG_OK && escaped.scope_escaped);
    reentered_pid = escaped.main_pid;
    (void)lifecycle_wait(m, app, false);
    assert(launch("codex", 7, &agent, &error) == ARG_OK);
    ArgProcessInfo a = wait_state(agent, ARG_INSTANCE_RUNNING);
    assert(arg_lifecycle_poll(m) == ARG_OK);
    unsigned before = descriptors();
    assert(arg_lifecycle_stop(m, app) == ARG_OK);
    (void)lifecycle_wait(m, app, true);
    assert(kill(a.main_pid, 0) == 0 && descriptors() == before - 5);
    ArgLifecycleInfo other;
    assert(arg_lifecycle_find(m, agent, &other) == ARG_OK && !other.termination_confirmed);
    assert(other.state == ARG_INSTANCE_RUNNING && other.main_pid_confirmed);
    ArgScopeSnapshot scopes;
    assert(arg_lifecycle_scopes(m, &scopes) == ARG_OK && scopes.count == 1);
    assert(arg_lifecycle_count(m) == 2 && access(escaped.profile, F_OK) < 0);
    wrong_membership = false; reentered_pid = 0;
    int fd = open(finish, O_CREAT | O_WRONLY | O_CLOEXEC, 0600); assert(fd >= 0); close(fd);
    (void)lifecycle_wait(m, agent, true);
    assert(arg_lifecycle_destroy(m) == ARG_OK && arg_process_destroy(fixture) == ARG_OK);
    fixture = NULL; assert(unlink(finish) == 0);
}

int main(int argc, char **argv)
{
    const char *program = getenv("ARG_LAUNCH_TEST_PAYLOAD");
    if (!strcmp(argv[0], "/usr/bin/systemd-run") || (program && !strcmp(argv[0], program)))
        return program_launch_tests_main(argc, argv);
    ssize_t length = readlink("/proc/self/exe", self, sizeof self - 1);
    assert(length > 0); self[length] = 0;
    char directory[] = "/tmp/arg-lifecycle-process-XXXXXX";
    assert(mkdtemp(directory)); strcpy(scratch, directory);
    snprintf(payload, sizeof payload, "%s/payload", directory);
    snprintf(finish, sizeof finish, "%s/finish", directory);
    copy_self(payload);
    assert(setenv("XDG_RUNTIME_DIR", scratch, 1) == 0);
    assert(setenv("ARG_LAUNCH_TEST_PAYLOAD", payload, 1) == 0);
    assert(setenv("ARG_LAUNCH_TEST_FINISH", finish, 1) == 0);
    unsigned before = descriptors();
    escaped_natural_exit(false, false); escaped_natural_exit(true, false);
    escaped_natural_exit(true, true); failed_launch_proof(); reentry_selected_stop();
    unobserved_invocation(false); unobserved_invocation(true);
    unobserved_live_profile();
    failed_gate_diagnostic();
    assert(descriptors() == before);
    errno = 0; assert(waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD);
    assert(nftw(scratch, remove_one, 16, FTW_DEPTH | FTW_PHYS) == 0);
    puts("Process/Lifecycle adapter: escaped live main, natural exit and re-entry Stop passed");
    return 0;
}
