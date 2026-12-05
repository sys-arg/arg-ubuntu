#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <sys/wait.h>
#include "../src/lifecycle_manager.c"

static struct {
    ArgLifecycleObservation records[2];
    int gates[2];
    bool inactive[2], empty[2], denied[2];
    bool source_error, read_error, bus_error, replace, hold_reap;
    unsigned stops[2], polls;
    int64_t now;
} fixture;
static bool fail_allocation;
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
    if (fixture.bus_error) { error->system_errno = ETIMEDOUT; return ARG_CGROUP_RETRY; }
    size_t i = index_for(name); *out = fixture.records[i].scope;
    if (fixture.inactive[i]) { strcpy(out->active_state, "inactive"); out->owned = false; }
    if (fixture.replace) ++out->invocation_id[0];
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_sample(ArgCgroupManager *m, const ArgCgroupUnit *expected,
    ArgCgroupSample *out, ArgCgroupError *error)
{
    assert(m); *error = (ArgCgroupError){0};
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
    return !fixture.bus_error && !fixture.replace && fixture.inactive[i] && fixture.empty[i] ?
        ARG_CGROUP_OK : ARG_CGROUP_RETRY;
}

ArgCgroupResult arg_cgroup_stop(ArgCgroupManager *m, const ArgCgroupUnit *expected,
    ArgCgroupError *error)
{
    assert(m); size_t i = index_for(expected->name); ++fixture.stops[i];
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
    assert(info(m, 0).state == ARG_INSTANCE_UNKNOWN && info(m, 0).stage == ARG_LIFECYCLE_PID);
    assert(info(m, 0).system_errno == ESTALE && info(m, 0).stop_available);
    assert(strstr(info(m, 0).error.message, "identity or membership changed"));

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
    assert(arg_lifecycle_poll(m) == ARG_OK && info(m, 1).state == ARG_INSTANCE_CLEANUP_FAILED);
    assert(info(m, 1).error.result == ARG_CGROUP_DENIED && info(m, 1).error.system_errno == EACCES);
    fixture.denied[1] = false;
    assert(arg_lifecycle_stop_all(m) == ARG_OK && arg_lifecycle_stop_all_status(m).pending);
    assert(arg_lifecycle_stop_all(m) == ARG_BUSY);
    fixture.now += 10001;
    assert(arg_lifecycle_poll(m) == ARG_OK && !arg_lifecycle_stop_all_status(m).all_programs_stopped);
    assert(!info(m, 1).stop_pending && info(m, 1).system_errno == ETIMEDOUT);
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
    assert(kill(outside, 0) == 0); /* Unregistered child was neither signalled nor reaped. */
    close(outside_gate[1]); assert(waitpid(outside, &status, 0) == outside);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("Lifecycle PID/stop/exit/reaping/Monitor/Stop All tests passed");
    return 0;
}
