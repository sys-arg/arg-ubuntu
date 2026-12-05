#define _POSIX_C_SOURCE 200809L

#include "controller.h"
#include "application_registry.h"
#include "resource_controller.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct ArgCgroupManager { int marker; };
struct ArgStateIo { int marker; };
struct ArgResourceController { ArgPolicyResult result; };
struct ArgRegistry {
    ArgRegistryStatus status;
    char *detail;
    ArgRegistryDependency xterm;
};
struct ArgRegistryScan { bool collected; ArgResult result; };

typedef enum { NO_GATE, BEFORE_COLLECT, DURING_COLLECT, AFTER_COLLECT } ScanGate;

static ArgCgroupManager manager;
static ArgStateIo state;
static ArgResourceController resource;
static pthread_t main_thread, owner_thread;
static sem_t applying, resume_apply;
static sem_t scan_waiting, resume_scan;
static int lock_fd;
static bool lock_busy, occupied, query_fails, monitor_fails;
static bool foreign_slice;
static bool missing_slice, confirmed_absence;
static bool policy_read_fails;
static unsigned prepares;
static atomic_bool state_open;
static ArgRegistry *live_registry;
static unsigned live_scans, collects, consumed_scans;
static ScanGate scan_gate;
static bool worker_parked, release_scan_on_signal;
static bool registry_create_fails, begin_fails, collect_fails, publish_fails;
static bool current_view_fails, ready_path_fails, stale_generation;
static uint64_t previous_generation;

static void await_gate(sem_t *gate)
{
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 3;
    int result;
    do {
        result = sem_timedwait(gate, &deadline);
    } while (result < 0 && errno == EINTR);
    assert(result == 0);
}

ArgResult __wrap_arg_state_io_open(ArgStateIo **out)
{
    assert(!state_open);
    state_open = true;
    *out = &state;
    return ARG_OK;
}

ArgResult __wrap_arg_state_lock(const ArgStateIo *io, int *out)
{
    assert(io == &state);
    if (lock_busy)
        return ARG_BUSY;
    lock_fd = open("/dev/null", O_RDONLY);
    assert(lock_fd >= 0);
    *out = lock_fd;
    return ARG_OK;
}

void __wrap_arg_state_io_close(ArgStateIo *io)
{
    assert(io == &state && state_open && !live_registry && !live_scans);
    state_open = false;
}

static void assert_owner(void)
{
    assert(pthread_equal(owner_thread, pthread_self()));
    assert(!pthread_equal(main_thread, pthread_self()));
}

ArgResult __wrap_arg_registry_create(ArgRegistry **out)
{
    assert_owner();
    assert(state_open && fcntl(lock_fd, F_GETFD) >= 0 && !live_registry);
    if (registry_create_fails)
        return ARG_FAILED;
    live_registry = calloc(1, sizeof *live_registry);
    assert(live_registry);
    live_registry->status.generation = previous_generation;
    live_registry->status.attempt = previous_generation;
    live_registry->status.state = previous_generation ? ARG_REGISTRY_CURRENT : ARG_REGISTRY_NOT_SCANNED;
    *out = live_registry;
    return ARG_OK;
}

void __wrap_arg_registry_destroy(ArgRegistry *registry)
{
    assert_owner();
    assert(registry == live_registry && !live_scans);
    if (registry) {
        assert(state_open && fcntl(lock_fd, F_GETFD) >= 0);
        free(registry->detail);
        free(registry);
        live_registry = NULL;
    }
}

ArgResult __wrap_arg_registry_begin(ArgRegistry *registry, ArgRegistryScan **out)
{
    assert_owner();
    assert(registry == live_registry);
    assert(registry->status.state != ARG_REGISTRY_SCANNING);
    assert((prepares || foreign_slice) && !live_scans);
    ++registry->status.attempt;
    if (begin_fails) {
        registry->status.state = ARG_REGISTRY_FAILED;
        registry->status.result = ARG_FAILED;
        registry->status.reason = ARG_REGISTRY_RESOURCES;
        *out = NULL;
        return ARG_FAILED;
    }
    registry->status.state = ARG_REGISTRY_SCANNING;
    registry->status.result = ARG_BUSY;
    *out = calloc(1, sizeof **out);
    assert(*out);
    ++live_scans;
    return ARG_OK;
}

ArgResult __wrap_arg_registry_collect(ArgRegistryScan *scan, const ArgStateIo *io)
{
    assert_owner();
    assert(io == &state && state_open && !scan->collected);
    ++collects;
    if (scan_gate == DURING_COLLECT) {
        assert(sem_post(&scan_waiting) == 0);
        await_gate(&resume_scan);
    }
    assert(state_open);
    scan->collected = true;
    scan->result = collect_fails ? ARG_FAILED : ARG_OK;
    return scan->result;
}

ArgResult __wrap_arg_registry_publish(ArgRegistry *registry, ArgRegistryScan **scan)
{
    assert_owner();
    assert(registry == live_registry && live_scans == 1 && *scan && state_open);
    assert(registry->status.state == ARG_REGISTRY_SCANNING && (*scan)->collected);
    ArgResult result;
    if ((*scan)->result != ARG_OK || publish_fails) {
        registry->status.state = ARG_REGISTRY_FAILED;
        registry->status.reason = publish_fails ? ARG_REGISTRY_RESOURCES : ARG_REGISTRY_ROOT_FAILED;
        registry->status.result = result = ARG_FAILED;
    } else {
        registry->status.state = ARG_REGISTRY_CURRENT;
        if (!stale_generation)
            registry->status.generation = registry->status.attempt;
        registry->status.result = result = ARG_OK;
        registry->detail = strdup("fixture GUI unavailable");
        assert(registry->detail);
        bool xterm_unusable = current_view_fails || ready_path_fails;
        registry->xterm = (ArgRegistryDependency){
            .id = ARG_REGISTRY_XTERM,
            .state = xterm_unusable ? ARG_CHECK_FAILED : ARG_CHECK_PASSED,
            .reason = xterm_unusable ? ARG_REGISTRY_DEPENDENCY_MISSING : ARG_REGISTRY_REASON_NONE,
            .presence = ARG_PROGRAM_PRESENT,
        };
    }
    free(*scan);
    *scan = NULL;
    --live_scans;
    ++consumed_scans;
    return result;
}

ArgRegistryStatus __wrap_arg_registry_status(const ArgRegistry *registry)
{
    assert_owner();
    assert(registry == live_registry);
    return registry->status;
}

ArgResult __wrap_arg_registry_current_view(const ArgRegistry *registry, ArgProgramId id,
                                          ArgProgramView *out)
{
    assert_owner();
    assert(registry == live_registry && registry->status.state == ARG_REGISTRY_CURRENT);
    assert(registry->status.generation == registry->status.attempt);
    *out = (ArgProgramView){.id = id};
    if (!strcmp(id, "codex")) {
        out->presence = ARG_PROGRAM_PRESENT;
        out->executable = ARG_CHECK_PASSED;
        out->runtime = ARG_CHECK_PASSED;
        return current_view_fails ? ARG_FAILED : ARG_OK;
    }
    if (!strcmp(id, "claude")) {
        out->presence = ARG_PROGRAM_ABSENT;
        out->issue = ARG_PROGRAM_ISSUE_NOT_FOUND;
    } else if (!strcmp(id, "chrome")) {
        out->presence = ARG_PROGRAM_PRESENT;
        out->executable = ARG_CHECK_PASSED;
        out->runtime = ARG_CHECK_FAILED;
        out->issue = ARG_PROGRAM_ISSUE_GUI_UNAVAILABLE;
        out->detail = registry->detail;
    } else {
        assert(!strcmp(id, "vscode"));
        out->issue = ARG_PROGRAM_ISSUE_DISCOVERY_FAILED;
    }
    return ARG_OK;
}

ArgResult __wrap_arg_registry_ready_path(const ArgRegistry *registry, ArgProgramId id,
                                        const char **out)
{
    assert_owner();
    assert(registry == live_registry && registry->status.state == ARG_REGISTRY_CURRENT);
    assert(registry->status.generation == registry->status.attempt);
    assert(!strcmp(id, "codex"));
    *out = ready_path_fails ? NULL : "/fixture/codex";
    return ready_path_fails ? ARG_UNAVAILABLE : ARG_OK;
}

ArgResult __wrap_arg_registry_dependencies(const ArgRegistry *registry, ArgProgramId id,
                                          const ArgRegistryDependency **out, size_t *count)
{
    assert_owner();
    assert(registry == live_registry && registry->status.state == ARG_REGISTRY_CURRENT);
    assert(registry->status.generation == registry->status.attempt);
    assert(!strcmp(id, "codex"));
    *out = &registry->xterm;
    *count = 1;
    return ARG_OK;
}

int __real_pthread_cond_signal(pthread_cond_t *cond);

int __wrap_pthread_cond_signal(pthread_cond_t *cond)
{
    assert(pthread_equal(main_thread, pthread_self()));
    if (release_scan_on_signal)
        assert(sem_post(&resume_scan) == 0);
    return __real_pthread_cond_signal(cond);
}

int __real_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);

int __wrap_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    if (!worker_parked && ((scan_gate == BEFORE_COLLECT && prepares) ||
                           (scan_gate == AFTER_COLLECT && collects))) {
        assert_owner();
        worker_parked = true;
        if (scan_gate == BEFORE_COLLECT) {
            /* Pause at the idle boundary without holding the exchange mutex. */
            assert(pthread_mutex_unlock(mutex) == 0);
            assert(sem_post(&scan_waiting) == 0);
            await_gate(&resume_scan);
            assert(pthread_mutex_lock(mutex) == 0);
            return 0;
        }
        assert(sem_post(&scan_waiting) == 0);
    }
    return __real_pthread_cond_wait(cond, mutex);
}

ArgCgroupResult __wrap_arg_cgroup_open(const char *owner, ArgCgroupManager **out,
                                     ArgCgroupError *error)
{
    (void)error;
    char expected[32];
    snprintf(expected, sizeof expected, "uid-%lu", (unsigned long)geteuid());
    assert(strcmp(owner, expected) == 0);
    owner_thread = pthread_self();
    assert_owner();
    *out = &manager;
    return ARG_CGROUP_OK;
}

void __wrap_arg_cgroup_close(ArgCgroupManager *value)
{
    assert_owner();
    assert(value == &manager);
}

ArgCgroupResult __wrap_arg_cgroup_observe(ArgCgroupManager *value, const char *name,
                                        ArgCgroupUnit *unit, ArgCgroupError *error)
{
    assert_owner();
    assert(value == &manager && strcmp(name, "arg.slice") == 0);
    if (query_fails) {
        *error = (ArgCgroupError){ARG_CGROUP_RETRY, ETIMEDOUT, "fixture observation timed out"};
        return error->result;
    }
    if (missing_slice) {
        *error = (ArgCgroupError){ARG_CGROUP_MISSING, ENOENT, "fixture observation missing"};
        return error->result;
    }
    *unit = (ArgCgroupUnit){.owned = !foreign_slice};
    return ARG_CGROUP_OK;
}

ArgCgroupResult __wrap_arg_cgroup_confirm_absence(ArgCgroupManager *value, ArgCgroupError *error)
{
    assert_owner();
    assert(value == &manager && missing_slice);
    if (confirmed_absence)
        return ARG_CGROUP_OK;
    *error = (ArgCgroupError){ARG_CGROUP_RETRY, EBUSY, "fixture cgroup still exists"};
    return error->result;
}

ArgCgroupResult __wrap_arg_cgroup_sample(ArgCgroupManager *value, const ArgCgroupUnit *unit,
                                       ArgCgroupSample *sample, ArgCgroupError *error)
{
    (void)error;
    assert_owner();
    assert(value == &manager && unit->owned);
    *sample = (ArgCgroupSample){.populated = occupied};
    return ARG_CGROUP_OK;
}

ArgResult __wrap_arg_resource_create(ArgCgroupManager *value, const ArgStateIo *io,
                                    ArgResourceController **out)
{
    assert_owner();
    assert(value == &manager && io == &state);
    *out = &resource;
    return ARG_OK;
}

void __wrap_arg_resource_destroy(ArgResourceController *value)
{
    assert_owner();
    assert(value == &resource);
}

ArgResult __wrap_arg_resource_get(const ArgResourceController *value, ArgPolicyResult *out)
{
    assert_owner();
    assert(value == &resource);
    *out = value->result;
    return ARG_OK;
}

ArgResult __wrap_arg_resource_prepare(ArgResourceController *value)
{
    assert_owner();
    assert(value == &resource);
    if (foreign_slice) {
        value->result = (ArgPolicyResult){
            .desired = {100, 100}, .verification = ARG_POLICY_PENDING,
            .preparation_error = {ARG_CGROUP_NOT_OWNED, EPERM, "fixture slice ownership"},
        };
        return ARG_BUSY;
    }
    if (prepares++ == 0) {
        value->result = (ArgPolicyResult){
            .desired = {100, 100}, .verification = ARG_POLICY_APPLIED,
            .agent = {.known = true, .applied = 100},
            .app = {.known = true, .applied = 100},
        };
        return ARG_OK;
    }
    value->result.verification = ARG_POLICY_MISMATCH;
    value->result.mutation_pending = false;
    value->result.agent = (ArgPolicySliceResult){
        .known = true, .applied = 100, .previous_known = true, .previous = 100,
        .update_requested = true, .rollback_requested = true, .rollback_verified = true,
    };
    value->result.app = (ArgPolicySliceResult){
        .known = true, .applied = 245,
        .update_requested = true, .rollback_unavailable = true,
    };
    return ARG_FAILED;
}

ArgResult __wrap_arg_resource_apply(ArgResourceController *value, ArgPolicySelection selection)
{
    assert_owner();
    assert(value == &resource);
    if (policy_read_fails) {
        value->result = (ArgPolicyResult){
            .desired_selection = selection,
            .verification = ARG_POLICY_PENDING,
            .preparation_error = {ARG_CGROUP_IO, EIO, "fixture read-only preparation failed"},
        };
        assert(arg_policy_weights(selection, &value->result.desired) == ARG_OK);
        return ARG_BUSY;
    }
    if (selection.mode != ARG_POLICY_CUSTOM)
        return ARG_FAILED;
    assert(selection.agent_percent == 51);
    sem_post(&applying);
    while (sem_wait(&resume_apply) < 0)
        assert(errno == EINTR);
    assert(arg_policy_weights(selection, &value->result.desired) == ARG_OK);
    value->result.desired_selection = selection;
    value->result.verification = ARG_POLICY_PENDING;
    value->result.mutation_pending = true;
    value->result.agent = (ArgPolicySliceResult){
        .known = true, .applied = 255, .update_requested = true,
        .rollback_requested = true,
        .rollback_error = {ARG_CGROUP_RETRY, ETIMEDOUT, "fixture rollback timed out"},
    };
    value->result.app = (ArgPolicySliceResult){.known = true, .applied = 245};
    return ARG_BUSY;
}

ArgResult __real_arg_monitor_sample(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot);

ArgResult __wrap_arg_monitor_sample(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot)
{
    assert(pthread_equal(main_thread, pthread_self()));
    assert(snapshot->count == 0 && !snapshot->entries);
    return monitor_fails ? ARG_FAILED : __real_arg_monitor_sample(monitor, snapshot);
}

static const ArgTuiSnapshot *advance(const ArgTuiController *tui)
{
    assert(tui->pump(tui->context) == ARG_OK);
    return tui->get_snapshot(tui->context);
}

static void pause_poll(void)
{
    nanosleep(&(struct timespec){.tv_nsec = 1000000L}, NULL);
}

static void reject(const ArgTuiController *tui, ArgControllerRequest request, ArgResult expected)
{
    ArgRequestId id = 99;
    uint64_t revision = tui->get_snapshot(tui->context)->revision;
    assert(tui->submit(tui->context, &request, &id) == expected);
    assert(id == 99 && tui->get_snapshot(tui->context)->revision == revision);
}

static const ArgTuiSnapshot *await_policy(const ArgTuiController *tui)
{
    const ArgTuiSnapshot *view;
    do {
        view = advance(tui);
        pause_poll();
    } while (!view->weight.desired_known);
    return view;
}

static const ArgTuiSnapshot *await_registry(const ArgTuiController *tui)
{
    const ArgTuiSnapshot *view = await_policy(tui);
    while (!strcmp(view->programs[1].detail ? view->programs[1].detail : "",
                   "Registry scan in progress")) {
        view = advance(tui);
        pause_poll();
    }
    return view;
}

static unsigned log_matches(const ArgActivityLog *log, const char *message)
{
    unsigned count = 0;
    for (size_t i = 0; i < arg_log_count(log); ++i) {
        ArgLogEntry entry;
        assert(arg_log_read(log, i, &entry) == ARG_OK);
        count += strstr(entry.message, message) != NULL;
    }
    return count;
}

static void test_scan_error(ArgActivityLog *log, const char *detail, const char *message,
                             bool program_only)
{
    prepares = 0;
    ArgController *controller = NULL;
    char error[512];
    unsigned before = log_matches(log, message);
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    ArgTuiController tui = arg_controller_tui(controller);
    uint64_t revision = tui.get_snapshot(tui.context)->revision;
    const ArgTuiSnapshot *view = await_registry(&tui);
    assert(view->revision > revision);
    assert(view->weight.verification == ARG_WEIGHT_APPLIED);
    assert(view->agent_metrics.cpu_share.state == ARG_METRIC_IDLE);
    assert(view->programs[0].issue == ARG_PROGRAM_ISSUE_DISCOVERY_FAILED);
    assert(strstr(view->programs[0].detail, detail));
    if (program_only) {
        assert(view->programs[0].executable == ARG_CHECK_UNKNOWN);
        assert(view->programs[1].presence == ARG_PROGRAM_ABSENT);
        assert(view->setup.targets[0].presence == ARG_PROGRAM_PRESENT);
        assert(strstr(view->setup.targets[0].detail, "Required runtime dependency"));
    } else {
        assert(view->setup.targets[0].presence == ARG_PROGRAM_PRESENCE_UNKNOWN);
        for (size_t i = 0; i < view->program_count; ++i) {
            assert(view->programs[i].presence == ARG_PROGRAM_PRESENCE_UNKNOWN);
            assert(view->programs[i].executable == ARG_CHECK_UNKNOWN);
            assert(view->programs[i].runtime == ARG_CHECK_UNKNOWN);
        }
    }
    for (int i = 0; i < 4; ++i)
        advance(&tui);
    assert(log_matches(log, message) == before + 1);

    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    ArgRequestId id;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 1);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.may_close_tui);
    arg_controller_destroy(controller);
    assert(fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
}

static void test_scan_shutdown(ArgActivityLog *log, ScanGate gate)
{
    scan_gate = gate;
    worker_parked = false;
    prepares = collects = consumed_scans = 0;
    ArgController *controller = NULL;
    char error[512];
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = await_policy(&tui);
    assert(!strcmp(view->programs[0].detail, "Registry scan in progress"));
    await_gate(&scan_waiting);
    release_scan_on_signal = gate != AFTER_COLLECT;
    arg_controller_destroy(controller);
    release_scan_on_signal = false;
    assert(collects == (gate != BEFORE_COLLECT) && consumed_scans == collects);
    assert(fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
    scan_gate = NO_GATE;
}

static void test_exit_with_foreign_slice(ArgActivityLog *log)
{
    foreign_slice = true;
    ArgController *controller = NULL;
    char error[512];
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = await_registry(&tui);
    assert(view->weight.verification == ARG_WEIGHT_PENDING);
    uint64_t log_sequence = arg_log_sequence(log);
    do {
        view = advance(&tui);
        pause_poll();
    } while (arg_log_sequence(log) == log_sequence);
    assert(view->weight.verification == ARG_WEIGHT_PENDING);

    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    ArgRequestId id;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 1);
    ArgResult result;
    do {
        result = tui.pump(tui.context);
        pause_poll();
    } while (result == ARG_OK);
    assert(result == ARG_FAILED);
    view = tui.get_snapshot(tui.context);
    assert(view->exit.request.id == id && view->exit.request.state == ARG_REQUEST_FAILED);
    assert(!view->exit.may_close_tui && !view->exit.all_programs_stopped);
    assert(view->weight.verification == ARG_WEIGHT_PENDING);
    assert(strstr(arg_controller_error(controller), "Cannot verify arg.slice ownership"));
    arg_controller_destroy(controller);
    assert(fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
    foreign_slice = false;
}

static void test_exit_after_policy_read_failure(ArgActivityLog *log)
{
    prepares = 0;
    policy_read_fails = true;
    ArgController *controller = NULL;
    char error[512];
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = await_registry(&tui);
    assert(view->weight.verification == ARG_WEIGHT_APPLIED);

    ArgControllerRequest weight = {.kind = ARG_CTL_APPLY_WEIGHT, .data.weight.mode = ARG_WEIGHT_TO_AGENT};
    ArgRequestId id;
    assert(tui.submit(tui.context, &weight, &id) == ARG_OK && id == 1);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->weight_request.state == ARG_REQUEST_PENDING);
    assert(view->weight_request.state == ARG_REQUEST_FAILED);
    assert(strstr(view->weight_request.error.detail, "read-only preparation failed"));
    assert(view->weight.verification == ARG_WEIGHT_PENDING);
    reject(&tui, weight, ARG_BUSY);

    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 2);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.request.state == ARG_REQUEST_SUCCEEDED && view->exit.may_close_tui);
    assert(view->exit.all_programs_stopped && view->weight.verification == ARG_WEIGHT_PENDING);
    arg_controller_destroy(controller);
    assert(prepares == 1);
    policy_read_fails = false;
}

int main(void)
{
    alarm(10);
    main_thread = pthread_self();
    assert(sem_init(&applying, 0, 0) == 0);
    assert(sem_init(&resume_apply, 0, 0) == 0);
    assert(sem_init(&scan_waiting, 0, 0) == 0);
    assert(sem_init(&resume_scan, 0, 0) == 0);
    ArgActivityLog *log = arg_log_create();
    assert(log);
    ArgController *controller = NULL;
    char error[512];
    lock_busy = true;
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_BUSY);
    assert(!controller && strstr(error, "already held"));
    lock_busy = false;
    scan_gate = DURING_COLLECT;
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = tui.get_snapshot(tui.context);
    assert(view->setup.phase == ARG_SETUP_INACTIVE && view->program_count == 4);
    assert(view->setup.target_count == 1);
    const ArgSetupTargetView *xterm = view->setup.targets;
    assert(xterm->target.kind == ARG_INSTALL_TARGET_DEPENDENCY &&
           xterm->target.data.dependency == ARG_DEPENDENCY_XTERM);
    assert(xterm->presence == ARG_PROGRAM_PRESENCE_UNKNOWN && !xterm->selectable);
    assert(xterm->required_by_count == 2 && !strcmp(xterm->required_by[0], "codex") &&
           !strcmp(xterm->required_by[1], "claude"));
    const ArgProgramView *programs = view->programs;
    ArgProgramId codex = programs[0].id;
    const char *codex_label = programs[0].label;
    uint64_t initial_revision = view->revision;
    assert(!strcmp(programs[0].detail, "Registry has not scanned yet"));
    for (size_t i = 0; i < view->program_count; ++i) {
        assert(view->programs[i].presence == ARG_PROGRAM_PRESENCE_UNKNOWN);
        assert(view->programs[i].executable == ARG_CHECK_UNKNOWN);
        assert(view->programs[i].runtime == ARG_CHECK_UNKNOWN);
    }
    assert(view->agent_metrics.cpu_percent.state == ARG_METRIC_UNAVAILABLE);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);
    assert(!view->weight.desired_known);

    view = await_policy(&tui);
    await_gate(&scan_waiting);
    assert(view->revision > initial_revision && view->programs == programs);
    assert(log_matches(log, "Registry initial scan started") == 1);
    for (size_t i = 0; i < view->program_count; ++i) {
        assert(programs[i].presence == ARG_PROGRAM_PRESENCE_UNKNOWN);
        assert(!strcmp(programs[i].detail, "Registry scan in progress"));
    }
    assert(!view->run_request.id && !view->setup.request.id);
    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_APPLY_WEIGHT}, ARG_BUSY);
    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL},
           ARG_BUSY);
    monitor_fails = true;
    assert(advance(&tui)->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);
    monitor_fails = false;
    uint64_t scanning_revision = view->revision;
    assert(sem_post(&resume_scan) == 0);
    assert(tui.get_snapshot(tui.context)->revision == scanning_revision);
    assert(!strcmp(programs[0].detail, "Registry scan in progress"));
    view = await_registry(&tui);
    assert(view->revision > scanning_revision && view->programs == programs);
    assert(programs[0].id == codex && programs[0].label == codex_label);
    assert(programs[0].presence == ARG_PROGRAM_PRESENT && programs[0].executable == ARG_CHECK_PASSED &&
           programs[0].runtime == ARG_CHECK_PASSED);
    assert(programs[1].presence == ARG_PROGRAM_ABSENT && programs[1].issue == ARG_PROGRAM_ISSUE_NOT_FOUND);
    assert(programs[2].presence == ARG_PROGRAM_PRESENT && programs[2].runtime == ARG_CHECK_FAILED);
    assert(programs[2].detail != live_registry->detail &&
           !strcmp(programs[2].detail, "fixture GUI unavailable"));
    assert(xterm->presence == ARG_PROGRAM_PRESENT && !xterm->selectable);
    assert(!xterm->detail);
    assert(programs[3].presence == ARG_PROGRAM_PRESENCE_UNKNOWN);
    assert(log_matches(log, "Registry scan completed: 1 of 4 programs Ready") == 1);
    assert(log_matches(log, "Registry Google Chrome: fixture GUI unavailable") == 1);
    assert(view->weight.verification == ARG_WEIGHT_APPLIED);
    while (view->agent_metrics.cpu_percent.state != ARG_METRIC_VALID) {
        view = advance(&tui);
        pause_poll();
    }
    assert(view->agent_metrics.cpu_percent.state == ARG_METRIC_VALID);
    assert(view->agent_metrics.cpu_share.state == ARG_METRIC_IDLE);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_VALID);
    assert(!view->instances && !view->instance_count);

    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_COMMAND,
            .data.command = {.type = ARG_COMMAND_RUN, .data.program = "codex"}}, ARG_UNSUPPORTED);
    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_INSTALL_ONE,
            .data.install.target.data.program = "codex"}, ARG_UNSUPPORTED);
    ArgInstallTarget targets[] = {
        {.kind = ARG_INSTALL_TARGET_PROGRAM, .data.program = "codex"},
        {.kind = ARG_INSTALL_TARGET_DEPENDENCY, .data.dependency = ARG_DEPENDENCY_XTERM},
    };
    ArgControllerRequest install = {.kind = ARG_CTL_INSTALL_SELECTION,
                                    .data.selection = {targets, 2}};
    reject(&tui, install, ARG_UNSUPPORTED);
    targets[1].data.dependency = (ArgDependencyId)42;
    reject(&tui, install, ARG_INVALID);
    targets[1].kind = (ArgInstallTargetKind)42;
    reject(&tui, install, ARG_INVALID);
    targets[1] = (ArgInstallTarget){.kind = ARG_INSTALL_TARGET_PROGRAM, .data.program = "unknown"};
    reject(&tui, install, ARG_INVALID);
    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_INSTALL_ALL}, ARG_UNSUPPORTED);
    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_RETRY_SETUP, .data.retry_id = 7},
           ARG_UNSUPPORTED);
    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_KEEP_PROGRAMS},
           ARG_UNSUPPORTED);
    reject(&tui, (ArgControllerRequest){.kind = ARG_CTL_APPLY_WEIGHT,
           .data.weight = {ARG_WEIGHT_CUSTOM, 100}}, ARG_INVALID);
    assert(!view->run_request.id && !view->setup.request.id);

    ArgControllerRequest weight = {.kind = ARG_CTL_APPLY_WEIGHT, .data.weight = {ARG_WEIGHT_CUSTOM, 51}};
    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    ArgRequestId id;
    assert(tui.submit(tui.context, &weight, &id) == ARG_OK && id == 1);
    weight.data.weight.custom_agent_percent = 60;
    assert(view->weight_request.state == ARG_REQUEST_PENDING);
    assert(view->weight.desired_selection.mode == ARG_WEIGHT_BALANCED);
    while (sem_wait(&applying) < 0)
        assert(errno == EINTR);
    reject(&tui, exit, ARG_BUSY);
    reject(&tui, weight, ARG_BUSY);
    monitor_fails = true;
    view = advance(&tui);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);
    assert(view->weight_request.state == ARG_REQUEST_PENDING);
    monitor_fails = false;
    assert(sem_post(&resume_apply) == 0);

    do {
        view = advance(&tui);
        pause_poll();
    } while (view->weight.verification != ARG_WEIGHT_PENDING);
    assert(view->weight.desired_selection.custom_agent_percent == 51);
    assert(view->weight.agent.applied_known && view->weight.app.applied_known);
    assert(view->weight.agent.rollback == ARG_WEIGHT_ROLLBACK_PENDING);
    assert(view->weight.agent.rollback_error.result == ARG_BUSY);
    assert(view->weight_request.id == 1 && view->weight_request.state == ARG_REQUEST_PENDING);
    reject(&tui, exit, ARG_BUSY);
    reject(&tui, weight, ARG_BUSY);

    do {
        view = advance(&tui);
        pause_poll();
    } while (view->weight_request.state == ARG_REQUEST_PENDING);
    assert(view->weight_request.id == 1 && view->weight_request.state == ARG_REQUEST_PARTIAL);
    assert(view->weight.verification == ARG_WEIGHT_MISMATCH);
    assert(view->weight.agent.rollback == ARG_WEIGHT_ROLLBACK_VERIFIED);
    assert(view->weight.app.rollback == ARG_WEIGHT_ROLLBACK_NONE);
    assert(view->weight.app.rollback_error.result == ARG_UNAVAILABLE);
    assert(view->agent_metrics.cpu_share.state == ARG_METRIC_IDLE);

    weight.data.weight = (ArgWeightSelection){.mode = ARG_WEIGHT_TO_APP};
    assert(tui.submit(tui.context, &weight, &id) == ARG_OK && id == 2);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->weight_request.state == ARG_REQUEST_PENDING);
    assert(view->weight_request.state == ARG_REQUEST_FAILED);
    assert(view->weight.desired_selection.custom_agent_percent == 51);

    query_fails = true;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 3);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.request.state == ARG_REQUEST_FAILED && !view->exit.may_close_tui);
    assert(strstr(view->exit.request.error.detail, "observation timed out"));

    query_fails = false;
    occupied = true;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 4);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.request.state == ARG_REQUEST_FAILED && !view->exit.all_programs_stopped);

    occupied = false;
    missing_slice = true;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 5);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.request.state == ARG_REQUEST_FAILED && !view->exit.may_close_tui);
    assert(strstr(view->exit.request.error.detail, "cgroup still exists"));

    confirmed_absence = true;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 6);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.request.state == ARG_REQUEST_SUCCEEDED && view->exit.may_close_tui);
    assert(view->exit.all_programs_stopped && arg_log_count(log) > 0);

    arg_controller_destroy(controller);
    assert(fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
    missing_slice = false;
    scan_gate = NO_GATE;
    test_exit_with_foreign_slice(log);
    test_exit_after_policy_read_failure(log);
    registry_create_fails = true;
    test_scan_error(log, "required resources", "Registry initialization failed", false);
    registry_create_fails = false;
    previous_generation = 7;
    begin_fails = true;
    test_scan_error(log, "required resources", "Registry scan start failed", false);
    begin_fails = false;
    collect_fails = true;
    test_scan_error(log, "installation root", "Registry scan collection failed", false);
    collect_fails = false;
    publish_fails = true;
    test_scan_error(log, "required resources", "Registry scan publication failed", false);
    publish_fails = false;
    stale_generation = true;
    test_scan_error(log, "could not provide a current result", "Registry scan publication failed", false);
    stale_generation = false;
    previous_generation = 0;
    current_view_fails = true;
    test_scan_error(log, "current program result", "Registry Codex CLI: Registry could not read", true);
    current_view_fails = false;
    ready_path_fails = true;
    test_scan_error(log, "current executable path", "Registry Codex CLI: Registry could not confirm", true);
    ready_path_fails = false;
    test_scan_shutdown(log, BEFORE_COLLECT);
    test_scan_shutdown(log, DURING_COLLECT);
    test_scan_shutdown(log, AFTER_COLLECT);
    arg_log_destroy(log);
    sem_destroy(&resume_scan);
    sem_destroy(&scan_waiting);
    sem_destroy(&resume_apply);
    sem_destroy(&applying);
    puts("Controller worker and published state tests passed");
}
