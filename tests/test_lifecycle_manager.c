#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/wait.h>
#include "state_manager.h"

static ArgResult fixture_profile_cleanup(ArgStateProfile *profile);
#define arg_state_profile_cleanup fixture_profile_cleanup
#include "../src/lifecycle_manager.c"
#undef arg_state_profile_cleanup

static struct {
    ArgLifecycleObservation records[2];
    int gates[2];
    bool inactive[2], missing[2], empty[2], denied[2];
    bool cleanup_busy;
    bool source_error, read_error, bus_error, replace, hold_reap, sample_error, fail_after_stop;
    unsigned stops[2], polls;
    int64_t now;
    int64_t confirm_delay, cleanup_delay, observe_delay;
} fixture;
static ArgResult fixture_profile_cleanup(ArgStateProfile *profile)
{
    if (fixture.cleanup_busy) { errno = EBUSY; return ARG_BUSY; }
    fixture.now += fixture.cleanup_delay;
    return arg_state_profile_cleanup(profile);
}

static bool fail_allocation;
static bool deny_pidfd;
long __real_syscall(long, ...);
long __wrap_syscall(long number, ...)
{
    assert(number == SYS_pidfd_open);
    va_list args; va_start(args, number);
    pid_t pid = va_arg(args, pid_t); int flags = va_arg(args, int); va_end(args);
    if (deny_pidfd) { errno = EACCES; return -1; }
    return __real_syscall(number, pid, flags);
}
void *__real_calloc(size_t, size_t);
void *__wrap_calloc(size_t count, size_t size)
{
    if (fail_allocation) { fail_allocation = false; errno = ENOMEM; return NULL; }
    return __real_calloc(count, size);
}

int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t clock, struct timespec *out)
{
    if (clock != CLOCK_MONOTONIC) return __real_clock_gettime(clock, out);
    *out = (struct timespec){fixture.now / 1000, (fixture.now % 1000) * 1000000}; return 0;
}

static uint64_t start_time(pid_t pid)
{
    char name[64], text[4096];
    snprintf(name, sizeof name, "/proc/%ld/stat", (long)pid);
    FILE *f = fopen(name, "re"); assert(f && fgets(text, sizeof text, f)); fclose(f);
    char *cursor = strrchr(text, ')') + 2, *word = NULL;
    for (unsigned i = 3; i <= 22; ++i) word = strsep(&cursor, " ");
    assert(word); return strtoull(word, NULL, 10);
}

static size_t index_for(const char *name)
{
    for (size_t i = 0; i < 2; ++i) if (!strcmp(name, fixture.records[i].scope.name)) return i;
    assert(!"A foreign Unit was requested"); return 0;
}

ArgCgroupResult arg_cgroup_observe(ArgCgroupManager *m, const char *name,
    ArgCgroupUnit *out, ArgCgroupError *error)
{
    assert(m); *error = (ArgCgroupError){0};
    if (fixture.bus_error) { error->result = ARG_CGROUP_RETRY; error->system_errno = ETIMEDOUT; return ARG_CGROUP_RETRY; }
    size_t i = index_for(name); fixture.now += fixture.observe_delay;
    if (fixture.missing[i]) {
        *error = (ArgCgroupError){.result = ARG_CGROUP_MISSING, .system_errno = ENOENT};
        return ARG_CGROUP_MISSING;
    }
    *out = fixture.records[i].scope;
    if (fixture.inactive[i]) { strcpy(out->active_state, "inactive"); out->owned = false; }
    if (fixture.replace) ++out->invocation_id[0];
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_sample(ArgCgroupManager *m, const ArgCgroupUnit *expected,
    ArgCgroupSample *out, ArgCgroupError *error)
{
    assert(m); *error = (ArgCgroupError){0};
    if (fixture.sample_error) {
        *error = (ArgCgroupError){.result = ARG_CGROUP_DENIED, .system_errno = EACCES};
        return ARG_CGROUP_DENIED;
    }
    size_t i = index_for(expected->name);
    *out = (ArgCgroupSample){.populated = !fixture.empty[i]};
    if (!fixture.empty[i]) {
        out->pids = malloc(sizeof *out->pids); assert(out->pids);
        out->pids[0] = fixture.records[i].main_pid; out->count = 1;
    }
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_confirm_scope_end(ArgCgroupManager *m,
    const ArgCgroupUnit *expected, ArgCgroupError *error)
{
    assert(m); *error = (ArgCgroupError){0};
    size_t i = index_for(expected->name);
    bool ended = !fixture.bus_error && !fixture.replace &&
        (fixture.inactive[i] || fixture.missing[i]) && fixture.empty[i];
    if (ended) fixture.now += fixture.confirm_delay;
    return ended ? ARG_CGROUP_OK : ARG_CGROUP_RETRY;
}

ArgCgroupResult arg_cgroup_stop(ArgCgroupManager *m, const ArgCgroupUnit *expected,
    ArgCgroupError *error)
{
    assert(m); size_t i = index_for(expected->name); ++fixture.stops[i];
    if (fixture.fail_after_stop) fail_allocation = true;
    *error = (ArgCgroupError){.result = fixture.denied[i] ? ARG_CGROUP_DENIED : ARG_CGROUP_OK,
        .system_errno = fixture.denied[i] ? EACCES : 0};
    return error->result;
}

static ArgResult source_poll(void *context)
{
    assert(context == &fixture); ++fixture.polls;
    if (fixture.source_error) return ARG_UNAVAILABLE;
    for (size_t i = 0; i < 2; ++i) {
        ArgLifecycleObservation *s = &fixture.records[i];
        if (s->child_reaped || fixture.hold_reap) continue;
        int status; pid_t got = waitpid(s->child_pid, &status, WNOHANG);
        assert(got >= 0);
        if (got == s->child_pid) {
            s->child_reaped = true; s->child_wait_status = status;
            s->main_pid_confirmed = false; s->state = ARG_INSTANCE_EXITED;
        }
    }
    return ARG_OK;
}
static size_t source_count(const void *context) { assert(context == &fixture); return 2; }
static ArgResult source_read(const void *context, size_t i, ArgLifecycleObservation *out)
{
    assert(context == &fixture && i < 2);
    if (fixture.read_error) return ARG_UNAVAILABLE;
    *out = fixture.records[i]; return ARG_OK;
}

static void setup(void)
{
    memset(&fixture, 0, sizeof fixture); fixture.now = 100000;
    char cgroup[4096]; FILE *f = fopen("/proc/self/cgroup", "re"); assert(f);
    assert(fgets(cgroup, sizeof cgroup, f) && !strncmp(cgroup, "0::", 3)); fclose(f);
    cgroup[strcspn(cgroup, "\n")] = 0;
    for (size_t i = 0; i < 2; ++i) {
        int gate[2]; assert(pipe(gate) == 0);
        pid_t pid = fork(); assert(pid >= 0);
        if (!pid) {
            close(gate[1]);
            for (size_t j = 0; j < i; ++j) close(fixture.gates[j]);
            char byte; ssize_t n = read(gate[0], &byte, 1); (void)n; _exit(0);
        }
        close(gate[0]); fixture.gates[i] = gate[1];
        ArgLifecycleObservation *s = &fixture.records[i];
        *s = (ArgLifecycleObservation){.id = {{21, i + 1}}, .group = ARG_GROUP_AGENT,
            .state = ARG_INSTANCE_RUNNING, .result = ARG_OK, .child_pid = pid,
            .child_start_time = start_time(pid), .main_pid_confirmed = true, .main_pid = pid,
            .main_start_time = start_time(pid), .scope_confirmed = true, .scope_generation = i + 1};
        strcpy(s->program, "codex");
        s->scope = (ArgCgroupUnit){.owned = true, .transient = true, .device = 3, .inode = i + 10};
        snprintf(s->scope.name, sizeof s->scope.name, "arg-codex-%016llx%016llx.scope", 21ULL,
            (unsigned long long)i + 1);
        strcpy(s->scope.description, "ARG trusted test scope");
        strcpy(s->scope.slice, "arg-agent.slice"); strcpy(s->scope.active_state, "active");
        strcpy(s->scope.control_group, cgroup + 3); s->scope.invocation_id[0] = (unsigned char)i + 1;
    }
}

static ArgLifecycleInfo info(ArgLifecycleManager *m, size_t i)
{
    ArgLifecycleInfo out;
    assert(arg_lifecycle_find(m, fixture.records[i].id, &out) == ARG_OK); return out;
}

static ArgScopeSnapshot scopes(ArgLifecycleManager *m)
{
    ArgScopeSnapshot out;
    assert(arg_lifecycle_scopes(m, &out) == ARG_OK); return out;
}

static void finish_child(size_t i)
{
    assert(fixture.gates[i] >= 0); close(fixture.gates[i]); fixture.gates[i] = -1;
    siginfo_t status;
    assert(waitid(P_PID, (id_t)fixture.records[i].child_pid, &status, WEXITED | WNOWAIT) == 0);
}

static ArgLifecycleManager *review_manager(void)
{
    ArgLifecycleManager *m;
    ArgLifecycleSource source = {&fixture, source_poll, source_count, source_read};
    assert(arg_lifecycle_create((ArgCgroupManager *)(uintptr_t)1, source, &m) == ARG_OK);
    return m;
}

static void review_finish(ArgLifecycleManager *m)
{
    for (size_t i = 0; i < 2; ++i) {
        if (fixture.gates[i] >= 0) finish_child(i);
        fixture.inactive[i] = fixture.empty[i] = true;
    }
    assert(arg_lifecycle_poll(m) == ARG_OK && arg_lifecycle_destroy(m) == ARG_OK);
}

static void test_terminal_evidence(void)
{
    setup(); ArgLifecycleManager *m = review_manager();
    assert(arg_lifecycle_poll(m) == ARG_OK);
    finish_child(0); fixture.empty[0] = true; /* Unit still active. */
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(info(m, 0).state == ARG_INSTANCE_UNKNOWN && !info(m, 0).termination_confirmed);
    assert(scopes(m).count == 2);
    fixture.inactive[0] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).termination_confirmed);
    assert(lm_find(m, fixture.records[0].id)->main_fd == -1);
    review_finish(m);

    setup(); deny_pidfd = true; m = review_manager();
    fixture.records[0].state = ARG_INSTANCE_EXITED;
    fixture.records[0].main_pid_confirmed = false;
    fixture.records[0].child_reaped = true; /* Faulty tracker; main is live. */
    fixture.inactive[0] = fixture.empty[0] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && !info(m, 0).termination_confirmed);
    assert(lm_find(m, fixture.records[0].id)->main_fd < 0);
    assert(info(m, 0).state != ARG_INSTANCE_EXITED && arg_lifecycle_destroy(m) == ARG_BUSY);
    assert(kill(fixture.records[0].main_pid, 0) == 0);
    deny_pidfd = false;
    fixture.records[0].child_reaped = false;
    fixture.records[0].state = ARG_INSTANCE_RUNNING; fixture.records[0].main_pid_confirmed = true;
    fixture.inactive[0] = fixture.empty[0] = false;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    review_finish(m);

    setup(); finish_child(0); assert(source_poll(&fixture) == ARG_OK);
    fixture.inactive[0] = fixture.empty[0] = true; m = review_manager();
    assert(arg_lifecycle_poll(m) == ARG_OK && !info(m, 0).termination_confirmed);
    fixture.records[0].main_exited = true; /* Owner's exact reaped main proof. */
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).termination_confirmed);
    review_finish(m);

    setup(); finish_child(0); assert(source_poll(&fixture) == ARG_OK);
    fixture.records[0].main_pid = 0; fixture.records[0].main_start_time = 0;
    fixture.records[0].state = ARG_INSTANCE_FAILED; fixture.records[0].result = ARG_FAILED;
    fixture.records[0].system_errno = ENOENT; fixture.records[0].launch_stage = 7;
    fixture.records[0].payload_not_started = true;
    fixture.inactive[0] = fixture.empty[0] = true; m = review_manager();
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).cleanup_complete);
    assert(info(m, 0).state == ARG_INSTANCE_FAILED && info(m, 0).result == ARG_FAILED);
    assert(info(m, 0).system_errno == ENOENT && info(m, 0).launch_errno == ENOENT && info(m, 0).launch_stage == 7);
    fixture.records[0].system_errno = 0;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).system_errno == ENOENT);
    review_finish(m);
}

static void test_deadline_errors(bool sample)
{
    setup(); ArgLifecycleManager *m = review_manager();
    assert(arg_lifecycle_poll(m) == ARG_OK && arg_lifecycle_stop_all(m) == ARG_OK);
    fixture.sample_error = sample; fixture.replace = !sample; fixture.now += 9999;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).stop_pending);
    ++fixture.now;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(!info(m, 0).stop_pending && info(m, 0).stop.system_errno == ETIMEDOUT);
    assert(info(m, 0).error.system_errno == (sample ? EACCES : ESTALE));
    fixture.now += 1000;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(info(m, 0).stop.requested && info(m, 0).stop.result == ARG_FAILED);
    assert(info(m, 0).stop.stage == ARG_LIFECYCLE_STOP && info(m, 0).stop.system_errno == ETIMEDOUT);
    assert(info(m, 0).stop.error.system_errno == (sample ? EACCES : ESTALE));
    assert(info(m, 0).stage == ARG_LIFECYCLE_SCOPE);
    fixture.source_error = true;
    assert(arg_lifecycle_poll(m) == ARG_UNAVAILABLE);
    assert(info(m, 0).stop.system_errno == ETIMEDOUT && info(m, 0).stop.result == ARG_FAILED);
    fixture.source_error = false; fixture.sample_error = fixture.replace = false;
    fixture.records[0].main_pid_confirmed = false;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).stop.system_errno == ETIMEDOUT);
    fixture.records[0].main_pid_confirmed = true;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    for (size_t i = 0; i < 2; ++i) {
        ArgLifecycleInfo v = info(m, i);
        assert(v.state == ARG_INSTANCE_RUNNING && v.result == ARG_OK && v.stage == ARG_LIFECYCLE_NONE);
        assert(v.main_pid_confirmed && v.stop_available && v.system_errno == 0 && v.error.result == ARG_CGROUP_OK);
        assert(v.stop.result == ARG_FAILED && v.stop.system_errno == ETIMEDOUT);
        assert(v.stop.error.system_errno == (sample ? EACCES : ESTALE));
    }
    assert(!arg_lifecycle_stop_all_status(m).pending && !arg_lifecycle_stop_all_status(m).all_programs_stopped);
    finish_child(1); fixture.inactive[1] = fixture.empty[1] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 1).cleanup_complete);
    assert(info(m, 1).stop.result == ARG_FAILED && info(m, 1).stop.system_errno == ETIMEDOUT);
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).pending);
    assert(info(m, 0).stop.result == ARG_BUSY);
    assert(info(m, 1).stop.system_errno == ETIMEDOUT); /* Completed target has no new attempt. */
    review_finish(m);
}

static void test_pid_deadline_recovery(void)
{
    setup(); ArgLifecycleManager *m = review_manager();
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_OK);
    fixture.records[0].main_pid_confirmed = false; fixture.now += 9999;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).stop_pending);
    ++fixture.now;
    assert(arg_lifecycle_poll(m) == ARG_OK && !info(m, 0).stop_pending);
    assert(info(m, 0).state == ARG_INSTANCE_UNKNOWN && info(m, 0).stop.system_errno == ETIMEDOUT);
    fixture.records[0].main_pid_confirmed = true;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    ArgLifecycleInfo v = info(m, 0), by_index;
    assert(arg_lifecycle_get(m, 1, &by_index) == ARG_OK); /* Also check get, not only find. */
    assert(v.state == ARG_INSTANCE_RUNNING && by_index.state == ARG_INSTANCE_RUNNING);
    assert(v.result == ARG_OK && v.stage == ARG_LIFECYCLE_NONE && v.system_errno == 0);
    assert(v.main_pid_confirmed && v.error.result == ARG_CGROUP_OK && v.stop_available);
    assert(v.stop.result == ARG_FAILED && v.stop.system_errno == ETIMEDOUT);
    assert(scopes(m).count == 2);
    review_finish(m);
}

static void test_inactive_stop_deadline(bool missing, int64_t delay)
{
    setup(); ArgLifecycleManager *m = review_manager();
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_OK);
    fixture.records[0].scope_escaped = true;
    fixture.records[0].main_pid_confirmed = false;
    fixture.empty[0] = true;
    fixture.missing[0] = missing; fixture.inactive[0] = !missing;
    fixture.now += 9999; fixture.observe_delay = delay;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).stop_pending == !delay);
    if (delay) assert(info(m, 0).state == ARG_INSTANCE_UNKNOWN);
    for (unsigned elapsed = 0; elapsed <= 3; ++elapsed) {
        fixture.now += elapsed ? 1000 : 1;
        assert(arg_lifecycle_poll(m) == ARG_OK);
        ArgLifecycleInfo v = info(m, 0), indexed;
        assert(arg_lifecycle_get(m, 1, &indexed) == ARG_OK);
        assert(!v.stop_pending && v.state == ARG_INSTANCE_UNKNOWN);
        assert(indexed.state == ARG_INSTANCE_UNKNOWN && v.result == ARG_UNAVAILABLE);
        assert(!v.termination_confirmed && !v.cleanup_complete && !v.stop_available);
        assert(v.stop.result == ARG_FAILED && v.stop.stage == ARG_LIFECYCLE_STOP);
        assert(v.stop.system_errno == ETIMEDOUT && fixture.stops[0] == 1);
        ArgScopeSnapshot snapshot = scopes(m);
        assert(snapshot.count == 2);
        assert(snapshot.entries[1].state == ARG_INSTANCE_UNKNOWN);
        assert(kill(fixture.records[0].main_pid, 0) == 0);
    }
    fixture.records[0].scope_escaped = false; fixture.records[0].main_pid_confirmed = true;
    fixture.missing[0] = fixture.inactive[0] = fixture.empty[0] = false;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).state == ARG_INSTANCE_RUNNING);
    assert(info(m, 0).stop.system_errno == ETIMEDOUT);
    review_finish(m);
}

static void test_cleanup_batch_history(int64_t completion, int64_t delay)
{
    setup(); ArgLifecycleManager *m = review_manager();
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_OK);
    fixture.cleanup_busy = true;
    finish_child(0); fixture.inactive[0] = fixture.empty[0] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    ArgLifecycleInfo prior = info(m, 0);
    assert(prior.termination_confirmed && !prior.cleanup_complete);
    assert(prior.stop.result == ARG_FAILED && prior.stop.system_errno == EBUSY);

    assert(arg_lifecycle_stop_all(m) == ARG_OK);
    assert(arg_lifecycle_stop_all_status(m).pending);
    assert(fixture.stops[0] == 1 && fixture.stops[1] == 1);
    finish_child(1); fixture.inactive[1] = fixture.empty[1] = true;
    fixture.cleanup_busy = false; fixture.now += completion; fixture.cleanup_delay = delay;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(info(m, 0).cleanup_complete && info(m, 1).cleanup_complete);
    assert(info(m, 0).stop.result == prior.stop.result);
    assert(info(m, 0).stop.stage == prior.stop.stage && info(m, 0).stop.system_errno == EBUSY);
    ArgLifecycleStopAll result = arg_lifecycle_stop_all_status(m);
    bool expired = completion + delay >= 10000;
    assert(!result.pending && result.targets == 2);
    assert(result.result == (expired ? ARG_FAILED : ARG_OK));
    assert(result.completed == (expired ? 0U : 2U) && result.failed == (expired ? 2U : 0U));
    assert(result.all_programs_stopped == !expired && scopes(m).count == 0);
    bool cleaned; ArgLifecycleStopResult cause;
    assert(arg_lifecycle_stop_all_target(m, fixture.records[0].id, &cleaned, &cause));
    assert(cleaned == !expired && cause.result == (expired ? ARG_FAILED : ARG_OK));
    assert(cause.system_errno == (expired ? ETIMEDOUT : 0));
    assert(arg_lifecycle_poll(m) == ARG_OK && arg_lifecycle_stop_all_status(m).result == result.result);
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).targets == 0);
    review_finish(m);
}

static void test_cleanup_only_batch_timeout(void)
{
    setup(); ArgLifecycleManager *m = review_manager();
    assert(arg_lifecycle_poll(m) == ARG_OK);
    finish_child(1); fixture.inactive[1] = fixture.empty[1] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 1).cleanup_complete);
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_OK);
    finish_child(0); fixture.inactive[0] = fixture.empty[0] = true;
    fixture.cleanup_busy = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).termination_confirmed);
    assert(arg_lifecycle_stop_all(m) == ARG_OK);
    assert(arg_lifecycle_stop_all_status(m).targets == 1);
    fixture.now += 9999;
    assert(arg_lifecycle_poll(m) == ARG_OK && arg_lifecycle_stop_all_status(m).pending);
    assert(info(m, 0).stop.system_errno == EBUSY && !info(m, 0).cleanup_complete);
    ++fixture.now;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    ArgLifecycleStopAll result = arg_lifecycle_stop_all_status(m);
    assert(!result.pending && result.result == ARG_FAILED && result.failed == 1);
    bool cleaned; ArgLifecycleStopResult cause;
    assert(arg_lifecycle_stop_all_target(m, fixture.records[0].id, &cleaned, &cause));
    assert(!cleaned && cause.system_errno == ETIMEDOUT && cause.error.system_errno == EBUSY);
    fixture.cleanup_busy = false;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).cleanup_complete);
    assert(arg_lifecycle_stop_all_status(m).result == ARG_FAILED);
    assert(info(m, 0).stop.system_errno == EBUSY && fixture.stops[0] == 1 && !fixture.stops[1]);
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).all_programs_stopped);
    review_finish(m);
}

static void test_completion_deadline(bool all, int64_t observed, int64_t delay)
{
    setup(); ArgLifecycleManager *m = review_manager(); int64_t requested = fixture.now;
    assert((all ? arg_lifecycle_stop_all(m) : arg_lifecycle_stop(m, fixture.records[0].id)) == ARG_OK);
    fixture.now = requested + 9999;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).stop_pending);
    /* For the late case, the exact real child is still alive past 10 seconds. */
    fixture.now = requested + (observed > 10000 ? 10100 : 9999);
    for (size_t i = 0; i < (all ? 2U : 1U); ++i) {
        assert(kill(fixture.records[i].main_pid, 0) == 0);
        finish_child(i); fixture.inactive[i] = fixture.empty[i] = true;
    }
    fixture.now = requested + observed; fixture.confirm_delay = delay;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    bool expired = observed + delay >= 10000;
    for (size_t i = 0; i < (all ? 2U : 1U); ++i) {
        ArgLifecycleInfo v = info(m, i);
        assert(v.state == ARG_INSTANCE_EXITED && v.result == ARG_OK && v.stage == ARG_LIFECYCLE_NONE);
        assert(v.termination_confirmed && v.cleanup_complete && !v.stop_pending && v.system_errno == 0);
        assert(v.stop.result == (expired ? ARG_FAILED : ARG_OK));
        assert(v.stop.stage == (expired ? ARG_LIFECYCLE_STOP : ARG_LIFECYCLE_NONE));
        assert(v.stop.system_errno == (expired ? ETIMEDOUT : 0));
    }
    if (all) {
        ArgLifecycleStopAll result = arg_lifecycle_stop_all_status(m);
        assert(!result.pending && result.targets == 2);
        assert(result.result == (expired ? ARG_FAILED : ARG_OK));
        assert(result.completed == (expired ? 0U : 2U) && result.failed == (expired ? 2U : 0U));
        assert(result.all_programs_stopped == !expired && scopes(m).count == 0);
        assert(arg_lifecycle_poll(m) == ARG_OK); /* Physical completion cannot rewrite this request. */
        assert(arg_lifecycle_stop_all_status(m).result == result.result);
        assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).all_programs_stopped);
        assert(arg_lifecycle_stop_all_status(m).targets == 0);
        assert(info(m, 0).stop.result == result.result);
    } else assert(info(m, 1).state == ARG_INSTANCE_RUNNING && scopes(m).count == 1);
    review_finish(m);
}

static void test_mixed_completion_deadline(void)
{
    setup(); ArgLifecycleManager *m = review_manager(); int64_t requested = fixture.now;
    assert(arg_lifecycle_stop_all(m) == ARG_OK);
    fixture.now = requested + 9999; finish_child(0); fixture.inactive[0] = fixture.empty[0] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).stop.result == ARG_OK);
    assert(arg_lifecycle_stop_all_status(m).completed == 1 && arg_lifecycle_stop_all_status(m).pending);
    fixture.now = requested + 10100; assert(kill(fixture.records[1].main_pid, 0) == 0);
    finish_child(1); fixture.inactive[1] = fixture.empty[1] = true; fixture.now = requested + 11000;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 1).cleanup_complete && !scopes(m).count);
    ArgLifecycleStopAll result = arg_lifecycle_stop_all_status(m);
    assert(!result.pending && !result.all_programs_stopped && result.result == ARG_FAILED);
    assert(result.targets == 2 && result.completed == 1 && result.failed == 1);
    bool cleaned;
    ArgLifecycleStopResult cause;
    assert(arg_lifecycle_stop_all_target(m, fixture.records[0].id, &cleaned, &cause));
    assert(cleaned && cause.result == ARG_OK);
    assert(arg_lifecycle_stop_all_target(m, fixture.records[1].id, &cleaned, &cause));
    assert(!cleaned && cause.result == ARG_FAILED && cause.system_errno == ETIMEDOUT);
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).targets == 0);
    assert(!arg_lifecycle_stop_all_target(m, fixture.records[1].id, &cleaned, &cause));
    review_finish(m);
}

static void test_stop_diagnostic_provenance(void)
{
    setup();
    ArgLifecycleManager *m = review_manager();
    ArgInstanceId selected = fixture.records[0].id;
    ArgLifecycleStopResult attempt;
    fixture.denied[0] = true;
    assert(arg_lifecycle_stop_with_result(m, selected, &attempt) == ARG_FAILED);
    assert(attempt.requested && attempt.system_errno == EACCES);
    fail_allocation = true;
    assert(arg_lifecycle_stop_with_result(m, selected, &attempt) == ARG_FAILED);
    assert(!attempt.requested && info(m, 0).stop.system_errno == EACCES);

    fixture.denied[0] = false;
    assert(arg_lifecycle_stop(m, selected) == ARG_OK);
    fixture.now += 10;
    assert(arg_lifecycle_stop_all(m) == ARG_OK);
    fixture.now += 9991; /* The selected Stop expires before the new batch's Stop. */
    finish_child(1);
    fixture.inactive[1] = fixture.empty[1] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(info(m, 0).stop.system_errno == ETIMEDOUT);
    bool cleaned;
    assert(arg_lifecycle_stop_all_target(m, selected, &cleaned, &attempt));
    assert(!cleaned && !attempt.requested && !attempt.system_errno && attempt.result == ARG_OK);
    review_finish(m);
}

static void test_publication_after_stop(bool all)
{
    setup(); ArgLifecycleManager *m = review_manager();
    assert(arg_lifecycle_poll(m) == ARG_OK); fixture.fail_after_stop = true;
    assert((all ? arg_lifecycle_stop_all(m) : arg_lifecycle_stop(m, fixture.records[0].id)) == ARG_OK);
    assert(info(m, 0).stop_pending && info(m, 0).stop_accepted);
    ArgScopeSnapshot out;
    assert(arg_lifecycle_scopes(m, &out) == ARG_UNAVAILABLE);
    if (all) assert(arg_lifecycle_stop_all_status(m).pending);
    fixture.fail_after_stop = false;
    finish_child(0); fixture.inactive[0] = fixture.empty[0] = true;
    if (all) { finish_child(1); fixture.inactive[1] = fixture.empty[1] = true; }
    fail_allocation = true;
    assert(arg_lifecycle_poll(m) == ARG_FAILED && info(m, 0).termination_confirmed);
    assert(info(m, 0).stop.requested && info(m, 0).stop.result == ARG_OK);
    if (all) assert(arg_lifecycle_stop_all_status(m).all_programs_stopped && arg_lifecycle_stop_all_status(m).completed == 2);
    assert(arg_lifecycle_scopes(m, &out) == ARG_UNAVAILABLE);
    review_finish(m);
}

int main(void)
{
    assert(geteuid() != 0);
    int outside_gate[2]; assert(pipe(outside_gate) == 0);
    pid_t outside = fork(); assert(outside >= 0);
    if (!outside) {
        close(outside_gate[1]); char byte;
        ssize_t n = read(outside_gate[0], &byte, 1); (void)n; _exit(0);
    }
    close(outside_gate[0]); setup();
    ArgLifecycleManager *m = NULL;
    ArgLifecycleSource source = {&fixture, source_poll, source_count, source_read};
    assert(arg_lifecycle_create((ArgCgroupManager *)(uintptr_t)1, source, &m) == ARG_OK);
    assert(arg_lifecycle_poll(m) == ARG_OK && arg_lifecycle_count(m) == 2);
    assert(info(m, 0).state == ARG_INSTANCE_RUNNING && info(m, 0).stop_available);
    assert(scopes(m).count == 2 && arg_lifecycle_destroy(m) == ARG_BUSY);
    fail_allocation = true;
    assert(arg_lifecycle_poll(m) == ARG_FAILED);
    ArgScopeSnapshot unavailable;
    assert(arg_lifecycle_scopes(m, &unavailable) == ARG_UNAVAILABLE);
    assert(!unavailable.entries && !unavailable.count);
    assert(arg_lifecycle_poll(m) == ARG_OK);

    fixture.source_error = true;
    assert(arg_lifecycle_poll(m) == ARG_UNAVAILABLE && info(m, 0).state == ARG_INSTANCE_UNKNOWN);
    assert(!info(m, 0).termination_confirmed && !info(m, 0).owned_and_populated);
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_UNAVAILABLE && !fixture.stops[0]);
    fixture.source_error = false; fixture.bus_error = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).state == ARG_INSTANCE_UNKNOWN);
    assert(!info(m, 0).termination_confirmed); fixture.bus_error = false;
    fixture.records[0].main_pid_confirmed = false;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).state == ARG_INSTANCE_UNKNOWN);
    assert(info(m, 0).owned_and_populated && info(m, 0).scope_generation == 1);
    fixture.records[0].main_pid_confirmed = true; fixture.records[0].scope_escaped = true;
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_UNAVAILABLE && !fixture.stops[0]);
    fixture.records[0].scope_escaped = false;
    fixture.replace = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && !scopes(m).count);
    assert(!info(m, 0).stop_available); fixture.replace = false;
    ++fixture.records[0].main_start_time;
    assert(arg_lifecycle_poll(m) == ARG_UNAVAILABLE && !info(m, 0).stop_available);
    assert(info(m, 0).state == ARG_INSTANCE_UNKNOWN && !fixture.stops[0]);
    --fixture.records[0].main_start_time;

    assert(arg_lifecycle_poll(m) == ARG_OK);
    LifecycleEntry *changed = lm_find(m, fixture.records[0].id);
    ++changed->last.main_start_time;
    assert(lm_stop_one(m, changed) == ARG_UNAVAILABLE && !fixture.stops[0]);
    assert(arg_lifecycle_poll(m) == ARG_OK);
    assert(info(m, 0).state == ARG_INSTANCE_RUNNING && info(m, 0).stage == ARG_LIFECYCLE_NONE);
    assert(info(m, 0).system_errno == 0 && info(m, 0).stop_available);
    assert(info(m, 0).stop.system_errno == ESTALE);
    assert(strstr(info(m, 0).stop.error.message, "identity or membership changed"));

    assert(arg_lifecycle_stop(m, (ArgInstanceId){{999, 1}}) == ARG_UNAVAILABLE);
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_OK);
    assert(fixture.stops[0] == 1 && !fixture.stops[1]);
    assert(info(m, 0).stop_pending && info(m, 0).stop_accepted && !info(m, 0).termination_confirmed);
    assert(arg_lifecycle_stop(m, fixture.records[0].id) == ARG_BUSY && fixture.stops[0] == 1);
    assert(info(m, 0).result == ARG_BUSY && info(m, 0).stage == ARG_LIFECYCLE_STOP);
    fixture.inactive[0] = fixture.empty[0] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && !info(m, 0).termination_confirmed); /* Main still live. */
    fixture.hold_reap = true; finish_child(0);
    assert(arg_lifecycle_poll(m) == ARG_OK && !info(m, 0).termination_confirmed); /* Zombie not reaped. */
    fixture.hold_reap = false;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).termination_confirmed && info(m, 0).cleanup_complete);
    assert(info(m, 0).system_errno == 0 && info(m, 0).stage == ARG_LIFECYCLE_NONE);
    assert(scopes(m).count == 1 && fixture.records[0].child_reaped);

    fixture.denied[1] = true;
    assert(arg_lifecycle_stop_all(m) == ARG_OK);
    ArgLifecycleStopAll all = arg_lifecycle_stop_all_status(m);
    assert(!all.pending && !all.all_programs_stopped && all.failed == 1);
    assert(info(m, 1).state == ARG_INSTANCE_CLEANUP_FAILED);
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 1).state == ARG_INSTANCE_RUNNING);
    assert(info(m, 1).stop.error.result == ARG_CGROUP_DENIED && info(m, 1).stop.error.system_errno == EACCES);
    assert(info(m, 1).error.result == ARG_CGROUP_OK);
    fixture.denied[1] = false;
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).pending);
    assert(arg_lifecycle_stop_all(m) == ARG_BUSY);
    fixture.now += 10001;
    assert(arg_lifecycle_poll(m) == ARG_OK && !arg_lifecycle_stop_all_status(m).all_programs_stopped);
    assert(!info(m, 1).stop_pending && info(m, 1).stop.system_errno == ETIMEDOUT);
    assert(arg_lifecycle_stop_all(m) == ARG_OK);
    finish_child(1); fixture.inactive[1] = fixture.empty[1] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK);
    all = arg_lifecycle_stop_all_status(m);
    assert(!all.pending && all.all_programs_stopped && all.result == ARG_OK && all.completed == 1);
    assert(!scopes(m).count && fixture.records[1].child_reaped);
    assert(arg_lifecycle_destroy(m) == ARG_OK);
    int status; assert(waitpid(fixture.records[0].child_pid, &status, WNOHANG) < 0 && errno == ECHILD);

    /* Natural exit needs no Stop request and still goes through the sole reaper. */
    setup();
    assert(arg_lifecycle_create((ArgCgroupManager *)(uintptr_t)1, source, &m) == ARG_OK);
    assert(arg_lifecycle_poll(m) == ARG_OK);
    finish_child(0); fixture.inactive[0] = fixture.empty[0] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 0).state == ARG_INSTANCE_EXITED);
    assert(info(m, 0).termination_confirmed && !fixture.stops[0] && scopes(m).count == 1);
    finish_child(1); fixture.inactive[1] = fixture.empty[1] = true;
    assert(arg_lifecycle_poll(m) == ARG_OK && arg_lifecycle_destroy(m) == ARG_OK);
    test_inactive_stop_deadline(false, 0); test_inactive_stop_deadline(true, 0);
    test_inactive_stop_deadline(false, 2); test_inactive_stop_deadline(true, 2);
    test_cleanup_batch_history(100, 0); test_cleanup_batch_history(9999, 0);
    test_cleanup_batch_history(10000, 0); test_cleanup_batch_history(9999, 2);
    test_cleanup_only_batch_timeout();
    test_terminal_evidence(); test_deadline_errors(false); test_deadline_errors(true);
    test_publication_after_stop(false); test_publication_after_stop(true);
    test_pid_deadline_recovery(); test_mixed_completion_deadline(); test_stop_diagnostic_provenance();
    for (unsigned all = 0; all < 2; ++all) {
        test_completion_deadline(all, 9999, 0);
        test_completion_deadline(all, 10000, 0);
        test_completion_deadline(all, 11000, 0);
        test_completion_deadline(all, 9999, 2); /* Cross deadline inside the backend. */
    }
    assert(kill(outside, 0) == 0); /* Unregistered child was neither signalled nor reaped. */
    close(outside_gate[1]); assert(waitpid(outside, &status, 0) == outside);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("Lifecycle PID/stop/exit/reaping/Monitor/Stop All tests passed");
    return 0;
}
