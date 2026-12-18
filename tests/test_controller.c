#define _POSIX_C_SOURCE 200809L

#include "controller.h"
#include "application_registry.h"
#include "app_scope.h"
#include "lifecycle_manager.h"
#include "monitor_internal.h"
#include "process_manager.h"
#include "resource_controller.h"
#include "../src/lifecycle_manager_internal.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
typedef enum {
    STARTING, RUNNING, LOST_PID, FOREIGN_SCOPE, ESCAPED, EXITED, FAILED, FAST_EXIT, GATE_FAILURE
} ProcessObservation;

static const char *const scope_paths[] = {"/first.scope", "/second.scope", "/third.scope"};
enum { PROCESS_COUNT = sizeof scope_paths / sizeof *scope_paths, FIRST_INSTANCE = 51 };

struct ArgProcessManager {
    ArgProcessInfo instances[PROCESS_COUNT];
    size_t count;
};

static ArgCgroupManager manager;
static ArgStateIo state;
static ArgResourceController resource;
static pthread_t main_thread, owner_thread;
static sem_t applying, resume_apply;
static sem_t scan_waiting, resume_scan;
static int lock_fd;
static bool lock_busy, occupied, query_fails, monitor_fails;
static atomic_bool foreign_slice;
static bool missing_slice, confirmed_absence;
static bool policy_read_fails;
static unsigned prepares;
static atomic_bool state_open;
static ArgRegistry *live_registry;
static unsigned live_scans, consumed_scans;
static atomic_uint collects;
static ScanGate scan_gate;
static bool worker_parked, release_scan_on_signal;
static bool registry_create_fails, begin_fails, collect_fails, publish_fails;
static bool current_view_fails, ready_path_fails, stale_generation;
static uint64_t previous_generation;
static bool fixture_run, process_create_fails, chrome_ready, process_busy_once;
static bool manager_live, resource_live, process_live;
static bool allocation_armed;
static atomic_bool fail_snapshot, change_generation, gate_poll;
static atomic_uint polls, failed_instance, clock_offset;
static atomic_int observations[PROCESS_COUNT];
static ArgResult launch_result;
static unsigned launches, busy_destroys;
static atomic_uint repairs;
static atomic_bool repair_app, fail_dispatch_snapshot, fail_poll_snapshot, premature_exit;
static atomic_bool fail_batch_completion_snapshot;
static atomic_uint expired_stop, lifecycle_scope_error, final_snapshot_failures;
static bool stop_denied;
static bool verify_exit_cleanup;
static uint64_t launch_generation;
static ArgProcessManager process_manager;
static sem_t poll_waiting, resume_poll;
static int pty_commands = -1;
static const char *monitor_root;
static uint64_t monitor_time;
static uint64_t monitor_tick = 1000000;

void *__real_calloc(size_t count, size_t size);
int __real_clock_gettime(clockid_t clock, struct timespec *time);

int __wrap_clock_gettime(clockid_t clock, struct timespec *time)
{
    int result = __real_clock_gettime(clock, time);
    if (result == 0 && clock == CLOCK_MONOTONIC)
        time->tv_sec += atomic_load(&clock_offset);
    return result;
}

void *__wrap_calloc(size_t count, size_t size)
{
    if (!pthread_equal(main_thread, pthread_self()) && allocation_armed) {
        allocation_armed = false;
        errno = ENOMEM;
        return NULL;
    }
    return __real_calloc(count, size);
}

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
    assert(registry == live_registry && !live_scans && !process_live);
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
        free(registry->detail);
        registry->detail = strdup("fixture GUI unavailable\nDetected executable: /fixture/chrome");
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
    ArgRegistryStatus status = registry->status;
    if (atomic_exchange(&change_generation, false)) {
        ++status.generation;
        ++status.attempt;
    }
    return status;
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
        out->runtime = chrome_ready ? ARG_CHECK_PASSED : ARG_CHECK_FAILED;
        if (!chrome_ready) {
            out->issue = ARG_PROGRAM_ISSUE_GUI_UNAVAILABLE;
            out->detail = registry->detail;
        }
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
    assert(!strcmp(id, "codex") || (chrome_ready && !strcmp(id, "chrome")));
    *out = ready_path_fails ? NULL : !strcmp(id, "codex") ? "/fixture/codex" : "/fixture/chrome";
    return ready_path_fails ? ARG_UNAVAILABLE : ARG_OK;
}

ArgResult __wrap_arg_registry_find(const ArgRegistry *registry, ArgProgramId id,
                                   const ArgRegistryProgram **out)
{
    assert_owner();
    assert(registry == live_registry && !strcmp(id, "chrome"));
    static ArgRegistryProgram chrome;
    chrome = (ArgRegistryProgram){.target = "/proc/self/exe"};
    *out = &chrome;
    return ARG_OK;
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
    if (pthread_equal(main_thread, pthread_self()))
        return __real_pthread_cond_wait(cond, mutex);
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
    assert(!manager_live);
    manager_live = true;
    *out = &manager;
    return ARG_CGROUP_OK;
}

void __wrap_arg_cgroup_close(ArgCgroupManager *value)
{
    assert_owner();
    assert(value == &manager && manager_live && !resource_live && !process_live);
    manager_live = false;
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
    assert(value == &manager && io == &state && manager_live && !resource_live);
    resource_live = true;
    *out = &resource;
    return ARG_OK;
}

void __wrap_arg_resource_destroy(ArgResourceController *value)
{
    assert_owner();
    assert(value == &resource && resource_live && !process_live);
    resource_live = false;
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

ArgResult arg_process_create(ArgCgroupManager *value, ArgResourceController *policy,
                             ArgProcessManager **out)
{
    assert_owner();
    assert(value == &manager && policy == &resource && manager_live && resource_live && !process_live);
    if (process_create_fails) {
        errno = 0;
        return ARG_UNAVAILABLE;
    }
    process_manager.count = 0;
    process_live = true;
    *out = &process_manager;
    return ARG_OK;
}

static void assert_process_owner(const ArgProcessManager *process)
{
    assert_owner();
    assert(process == &process_manager && process_live && resource_live && manager_live);
    assert(state_open && fcntl(lock_fd, F_GETFD) >= 0);
}

ArgResult arg_process_launch(ArgProcessManager *process, const ArgRegistry *registry,
                             ArgProgramId program, uint64_t generation, ArgInstanceId *id,
                             ArgProcessInfo *error)
{
    assert_process_owner(process);
    assert(registry == live_registry && collects >= 2);
    assert(generation == registry->status.generation && generation == registry->status.attempt);
    size_t index = strcmp(program, "codex") == 0 ? 0 : 2;
    assert(!strcmp(program, index == 0 ? "codex" : "chrome"));
    launch_generation = generation;
    ++launches;
    if (launch_result != ARG_OK) {
        *error = (ArgProcessInfo){.stage = ARG_LAUNCH_EXEC, .system_errno = ENOENT,
            .cgroup_error = {ARG_CGROUP_IO, EIO, "fixture launch diagnostic"}};
        return launch_result;
    }
    assert(process->count < PROCESS_COUNT);
    *id = (ArgInstanceId){{22, process->count + FIRST_INSTANCE}};
    ArgProcessInfo *info = &process->instances[process->count++];
    *info = (ArgProcessInfo){.id = *id, .group = index == 0 ? ARG_GROUP_AGENT : ARG_GROUP_APP,
        .state = ARG_INSTANCE_STARTING, .result = ARG_BUSY, .stage = ARG_LAUNCH_IDENTITY,
        .registry_generation = generation};
    strcpy(info->program, program);
    return ARG_OK;
}

ArgResult arg_process_find(const ArgProcessManager *process, ArgInstanceId id, ArgProcessInfo *out)
{
    assert_process_owner(process);
    if (id.words[1] == atomic_load(&failed_instance))
        return ARG_UNAVAILABLE;
    for (size_t i = 0; i < process->count; ++i) {
        const ArgProcessInfo *info = &process->instances[i];
        if (info->id.words[0] == id.words[0] && info->id.words[1] == id.words[1]) {
            *out = *info;
            return ARG_OK;
        }
    }
    return ARG_UNAVAILABLE;
}

static void observe_fixture(ArgProcessInfo *info, size_t index)
{
    ProcessObservation observation = atomic_load(&observations[index]);
    bool early = observation == FAST_EXIT || observation == GATE_FAILURE;
    info->state = ARG_INSTANCE_UNKNOWN;
    info->result = ARG_FAILED;
    info->stage = ARG_LAUNCH_SCOPE;
    info->system_errno = EIO;
    info->scope_escaped = observation == ESCAPED;
    info->scope_confirmed = !early && observation != STARTING && observation != EXITED;
    info->scope.owned = observation != FOREIGN_SCOPE;
    info->owned_and_populated = info->scope_confirmed;
    info->scope_generation = 318 + index;
    info->main_pid_confirmed = observation == RUNNING || observation == ESCAPED;
    info->main_pid = (pid_t)(634 + index);
    info->main_start_time = 236;
    info->child_pid = info->main_pid;
    info->child_start_time = 235;
    info->child_reaped = observation == EXITED || early;
    info->invocation_exited = observation == FAST_EXIT;
    info->payload_not_started = observation == GATE_FAILURE;
    info->cgroup_error = (ArgCgroupError){0};
    if (early) {
        info->main_pid = 0;
        info->main_start_time = 0;
    }
    strcpy(info->scope.control_group, observation == FOREIGN_SCOPE ? "/foreign.scope" : scope_paths[index]);
    if (observation == STARTING) {
        info->state = ARG_INSTANCE_STARTING;
        info->result = ARG_BUSY;
    } else if (observation == RUNNING || observation == ESCAPED) {
        info->state = ARG_INSTANCE_RUNNING;
        info->result = ARG_OK;
    } else if (observation == EXITED || observation == FAST_EXIT) {
        info->state = ARG_INSTANCE_EXITED;
        info->result = ARG_OK;
        info->stage = ARG_LAUNCH_CHILD;
        info->system_errno = 0;
    } else if (observation == FAILED) {
        info->state = ARG_INSTANCE_FAILED;
        info->result = ARG_FAILED;
        info->stage = ARG_LAUNCH_EXEC;
        info->system_errno = ENOENT;
        info->cgroup_error = (ArgCgroupError){ARG_CGROUP_IO, EIO, "fixture later scope query"};
    } else if (observation == GATE_FAILURE) {
        info->state = ARG_INSTANCE_FAILED;
        info->result = ARG_FAILED;
        info->stage = ARG_LAUNCH_IDENTITY;
        info->system_errno = EACCES;
    }
    if (info->scope_escaped) {
        info->escaped_pid = info->main_pid;
        info->escaped_start_time = 236;
        strcpy(info->escaped_cgroup, "/desktop.scope");
    }
}

ArgResult arg_process_poll(ArgProcessManager *process)
{
    assert_process_owner(process);
    if (!process->count)
        return ARG_OK;
    assert(live_registry);
    ++polls;
    if (atomic_exchange(&gate_poll, false)) {
        if (pty_commands < 0) {
            assert(sem_post(&poll_waiting) == 0);
            await_gate(&resume_poll);
        } else {
            /* The test driver releases this gate after checking input and Resize. */
            char command;
            fputs("poll entered\n", stderr);
            assert(read(pty_commands, &command, 1) == 1 && command == 'r');
            observations[0] = RUNNING;
        }
    }
    for (size_t i = 0; i < process->count; ++i)
        observe_fixture(&process->instances[i], i);
    allocation_armed = atomic_exchange(&fail_snapshot, false);
    return ARG_OK;
}

ArgResult arg_process_destroy(ArgProcessManager *process)
{
    assert_process_owner(process);
    if (process_busy_once) {
        process_busy_once = false;
        ++busy_destroys;
        return ARG_BUSY;
    }
    process_live = false;
    return ARG_OK;
}

struct ArgLifecycleManager {
    ArgLifecycleSource source;
    ArgLifecycleInfo entries[PROCESS_COUNT];
    ArgScope scopes[PROCESS_COUNT];
    size_t count;
    size_t scope_count;
    bool pending[PROCESS_COUNT];
    bool batch[PROCESS_COUNT];
    bool batch_stop_attempt[PROCESS_COUNT];
    bool active_batch;
    bool scopes_unavailable;
    ArgLifecycleStopAll all;
};
static ArgLifecycleManager lifecycle;
static bool life_live;

ArgResult arg_process_get(const ArgProcessManager *process, size_t index, ArgProcessInfo *out)
{
    assert_process_owner(process);
    if (index >= process->count)
        return ARG_UNAVAILABLE;
    return arg_process_find(process, process->instances[index].id, out);
}

size_t arg_process_count(const ArgProcessManager *process)
{
    assert_process_owner(process);
    return process->count;
}

ArgResult arg_app_scope_reconcile(ArgCgroupManager *value, const ArgAppScopeTracker *tracker,
                                  ArgInstanceId id, ArgAppScopeReport *report)
{
    assert_owner();
    assert(value == &manager);
    ArgAppScopeTarget target;
    assert(tracker->read(tracker->context, id, &target) == ARG_OK);
    assert(!strcmp(target.program, "chrome") && target.group == ARG_GROUP_APP);
    assert(target.direct_child_unreaped && target.start_time == 236 && target.scope_generation);
    struct stat original;
    assert(stat("/proc/self/exe", &original) == 0);
    assert(target.native_inode == original.st_ino && target.native_device == original.st_dev);
    ++repairs;
    if (!repair_app) {
        *report = (ArgAppScopeReport){.result = ARG_UNAVAILABLE, .stage = ARG_APP_SCOPE_SOURCE,
            .system_errno = EXDEV, .error = {ARG_CGROUP_NOT_OWNED, EXDEV, "fixture desktop scope"}};
        return ARG_UNAVAILABLE;
    }
    *report = (ArgAppScopeReport){.result = ARG_OK, .may_have_sent = true,
        .request_accepted = true, .membership_verified = true};
    observations[id.words[1] - FIRST_INSTANCE] = RUNNING;
    return ARG_OK;
}

ArgResult arg_lifecycle_create(ArgCgroupManager *value, ArgLifecycleSource source,
                               ArgLifecycleManager **out)
{
    assert_owner();
    assert(value == &manager && process_live && !life_live);
    lifecycle = (ArgLifecycleManager){.source = source};
    life_live = true;
    *out = &lifecycle;
    return ARG_OK;
}

static void publish_lifecycle(ArgLifecycleManager *life)
{
    life->scope_count = 0;
    for (size_t i = 0; i < life->count; ++i) {
        ArgLifecycleInfo *info = &life->entries[i];
        if (info->termination_confirmed)
            continue;
        life->scopes[life->scope_count++] = (ArgScope){.instance = info->id, .group = info->group,
            .state = info->state, .owned_and_populated = info->owned_and_populated,
            .main_pid = info->main_pid, .main_pid_confirmed = info->main_pid_confirmed,
            .cgroup_path = info->owned_and_populated ? info->scope.control_group : NULL,
            .scope_generation = info->scope_generation};
    }
    if (!life->active_batch)
        return;
    ArgLifecycleStopAll all = {0};
    for (size_t i = 0; i < life->count; ++i) {
        if (!life->batch[i])
            continue;
        ++all.targets;
        if (life->entries[i].cleanup_complete &&
            (!life->entries[i].stop.requested || life->entries[i].stop.result == ARG_OK))
            ++all.completed;
        else if (life->pending[i])
            all.pending = true;
        else
            ++all.failed;
    }
    all.all_programs_stopped = !all.pending && !all.failed;
    all.result = all.pending ? ARG_BUSY : all.failed ? ARG_FAILED : ARG_OK;
    life->all = all;
    life->active_batch = all.pending;
}

ArgResult arg_lifecycle_poll(ArgLifecycleManager *life)
{
    assert_process_owner(&process_manager);
    assert(life == &lifecycle && life_live);
    assert(life->source.poll(life->source.context) == ARG_OK);
    life->count = life->source.count(life->source.context);
    for (size_t i = 0; i < life->count; ++i) {
        ArgLifecycleObservation data;
        ArgLifecycleInfo *info = &life->entries[i];
        const ArgProcessInfo *process = &process_manager.instances[i];
        ArgLifecycleInfo previous = *info;
        if (life->source.read(life->source.context, i, &data) != ARG_OK) {
            info->id = process->id;
            info->group = process->group;
            info->state = ARG_INSTANCE_UNKNOWN;
            info->result = ARG_UNAVAILABLE;
            info->main_pid_confirmed = info->stop_available = info->owned_and_populated = false;
            continue;
        }
        assert(data.invocation_exited == process->invocation_exited);
        assert(data.payload_not_started == process->payload_not_started);
        bool ended = data.child_reaped &&
                     (data.main_exited || data.invocation_exited || data.payload_not_started);
        if (life->pending[i] && atomic_load(&expired_stop) == data.id.words[1]) {
            previous.stop = (ArgLifecycleStopResult){.requested = true, .result = ARG_FAILED,
                .stage = ARG_LIFECYCLE_STOP, .system_errno = ETIMEDOUT,
                .error = {ARG_CGROUP_RETRY, EIO, "fixture Stop deadline expired"}};
            life->pending[i] = false;
        }
        if (life->pending[i] && ended) {
            previous.stop = (ArgLifecycleStopResult){.requested = true, .result = ARG_OK};
            life->pending[i] = false;
        }
        if (data.state == ARG_INSTANCE_FAILED && previous.launch_result == ARG_OK &&
            !previous.stop_accepted) {
            previous.launch_result = data.result;
            previous.launch_stage = data.launch_stage;
            previous.launch_errno = data.system_errno;
        }
        bool stopping = life->pending[i];
        *info = (ArgLifecycleInfo){.id = data.id, .group = data.group,
            .state = stopping ? ARG_INSTANCE_STOPPING : data.state,
            .result = stopping ? ARG_BUSY : data.result,
            .main_pid = data.main_pid, .main_start_time = data.main_start_time,
            .main_pid_confirmed = data.main_pid_confirmed && !data.scope_escaped,
            .stop_available = data.state == ARG_INSTANCE_RUNNING && !data.scope_escaped && !stopping,
            .stop_pending = stopping, .stop_accepted = previous.stop_accepted, .stop = previous.stop,
            .launch_result = previous.launch_result, .launch_stage = previous.launch_stage,
            .launch_errno = previous.launch_errno,
            .termination_confirmed = ended, .cleanup_complete = ended,
            .owned_and_populated = data.scope.owned && data.scope_confirmed,
            .scope = data.scope, .scope_generation = data.scope_generation};
        if (atomic_load(&premature_exit) && i == 0) {
            info->state = ARG_INSTANCE_EXITED;
            info->termination_confirmed = false;
        }
        if (atomic_load(&lifecycle_scope_error) == data.id.words[1]) {
            info->state = ARG_INSTANCE_UNKNOWN;
            info->result = ARG_UNAVAILABLE;
            info->stage = ARG_LIFECYCLE_SCOPE;
            info->system_errno = EIO;
        }
    }
    bool batching = life->active_batch;
    publish_lifecycle(life);
    life->scopes_unavailable = atomic_exchange(&fail_poll_snapshot, false) ||
        (batching && !life->active_batch && atomic_exchange(&fail_batch_completion_snapshot, false));
    if (life->count == 1 && life->entries[0].cleanup_complete && final_snapshot_failures) {
        --final_snapshot_failures;
        life->scopes_unavailable = true;
    }
    return life->scopes_unavailable ? ARG_FAILED : ARG_OK;
}

ArgResult arg_lifecycle_find(const ArgLifecycleManager *life, ArgInstanceId id, ArgLifecycleInfo *out)
{
    assert_owner();
    if (!life || id.words[0] != 22 || id.words[1] < FIRST_INSTANCE ||
        id.words[1] - FIRST_INSTANCE >= life->count)
        return ARG_UNAVAILABLE;
    *out = life->entries[id.words[1] - FIRST_INSTANCE];
    return ARG_OK;
}

ArgResult arg_lifecycle_scopes(const ArgLifecycleManager *life, ArgScopeSnapshot *out)
{
    assert_owner();
    if (!life || life->scopes_unavailable) {
        *out = (ArgScopeSnapshot){0};
        return ARG_UNAVAILABLE;
    }
    *out = (ArgScopeSnapshot){life->scopes, life->scope_count};
    return ARG_OK;
}

static void begin_stop(ArgLifecycleManager *life, size_t index)
{
    life->pending[index] = true;
    life->entries[index].stop_pending = life->entries[index].stop_accepted = true;
    life->entries[index].stop = (ArgLifecycleStopResult){
        .requested = true, .result = ARG_BUSY, .stage = ARG_LIFECYCLE_STOP};
    life->entries[index].stop_available = false;
    life->entries[index].state = ARG_INSTANCE_STOPPING;
}

ArgResult arg_lifecycle_stop_with_result(ArgLifecycleManager *life, ArgInstanceId id,
                                        ArgLifecycleStopResult *attempt)
{
    *attempt = (ArgLifecycleStopResult){0};
    if (arg_lifecycle_poll(life) == ARG_FAILED)
        return ARG_FAILED;
    size_t index = id.words[1] - FIRST_INSTANCE;
    assert(index < life->count && life->entries[index].stop_available);
    if (stop_denied) {
        life->entries[index].stop = (ArgLifecycleStopResult){
            .requested = true, .result = ARG_FAILED, .stage = ARG_LIFECYCLE_STOP,
            .system_errno = EACCES, .error = {ARG_CGROUP_DENIED, EACCES, "fixture StopUnit denied"},
        };
        *attempt = life->entries[index].stop;
        return ARG_FAILED;
    }
    begin_stop(life, index);
    *attempt = life->entries[index].stop;
    publish_lifecycle(life);
    life->scopes_unavailable = atomic_exchange(&fail_dispatch_snapshot, false);
    return ARG_OK;
}

ArgResult arg_lifecycle_stop_all(ArgLifecycleManager *life)
{
    if (arg_lifecycle_poll(life) == ARG_FAILED)
        return ARG_FAILED;
    life->active_batch = true;
    for (size_t i = 0; i < life->count; ++i) {
        life->batch[i] = !life->entries[i].cleanup_complete;
        life->batch_stop_attempt[i] = life->batch[i] && life->entries[i].stop_available;
        if (life->batch_stop_attempt[i])
            begin_stop(life, i);
    }
    publish_lifecycle(life);
    life->scopes_unavailable = atomic_exchange(&fail_dispatch_snapshot, false);
    return ARG_OK;
}

ArgLifecycleStopAll arg_lifecycle_stop_all_status(const ArgLifecycleManager *life)
{
    assert_owner();
    return life->all;
}

bool arg_lifecycle_stop_all_target(const ArgLifecycleManager *life, ArgInstanceId id,
                                  bool *cleaned_up, ArgLifecycleStopResult *cause)
{
    ArgLifecycleInfo info;
    if (arg_lifecycle_find(life, id, &info) != ARG_OK || life->active_batch)
        return false;
    size_t index = id.words[1] - FIRST_INSTANCE;
    if (!life->batch[index])
        return false;
    *cleaned_up = info.cleanup_complete && (!info.stop.requested || info.stop.result == ARG_OK);
    *cause = !*cleaned_up && life->batch_stop_attempt[index] ?
             info.stop : (ArgLifecycleStopResult){0};
    return true;
}

ArgResult arg_lifecycle_destroy(ArgLifecycleManager *life)
{
    assert_owner();
    assert(life == &lifecycle && life_live);
    if (verify_exit_cleanup) {
        for (size_t i = 0; i < life->count; ++i)
            if (!life->entries[i].cleanup_complete)
                return ARG_BUSY;
    }
    life_live = false;
    return ARG_OK;
}

ArgResult __real_arg_monitor_sample(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot);

ArgResult __wrap_arg_monitor_sample(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot)
{
    assert(pthread_equal(main_thread, pthread_self()));
    if (!fixture_run)
        assert(snapshot->count == 0 && !snapshot->entries);
    for (size_t i = 0; i < snapshot->count; ++i) {
        const ArgScope *scope = &snapshot->entries[i];
        assert(scope->instance.words[0] == 22);
        size_t index = scope->instance.words[1] - FIRST_INSTANCE;
        assert(index < PROCESS_COUNT);
        if (scope->owned_and_populated) {
            assert(!strcmp(scope->cgroup_path, scope_paths[index]));
            assert(scope->scope_generation == 318 + index);
            assert(scope->cgroup_path != lifecycle.entries[index].scope.control_group);
        } else {
            assert(!scope->cgroup_path && !scope->scope_generation);
        }
    }
    if (monitor_root) {
        monitor_time += monitor_tick;
        return arg_monitor_poll_at(monitor, snapshot, monitor_time, monitor_root);
    }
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
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.request.id == id && view->exit.request.state == ARG_REQUEST_FAILED);
    assert(!view->exit.may_close_tui && !view->exit.all_programs_stopped);
    assert(view->weight.verification == ARG_WEIGHT_PENDING);
    assert(!arg_controller_error(controller));
    assert(strstr(view->exit.request.error.detail, "Cannot verify arg.slice ownership"));

    foreign_slice = false;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == 2);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->exit.request.state == ARG_REQUEST_PENDING);
    assert(view->exit.request.state == ARG_REQUEST_SUCCEEDED && view->exit.may_close_tui);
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

static ArgControllerRequest run_request(ArgProgramId program)
{
    return (ArgControllerRequest){.kind = ARG_CTL_COMMAND,
        .data.command = {.type = ARG_COMMAND_RUN, .data.program = program}};
}

static ArgController *start_run_fixture(ArgActivityLog *log)
{
    prepares = collects = launches = 0;
    polls = 0;
    clock_offset = 0;
    failed_instance = 0;
    fixture_run = true;
    for (size_t i = 0; i < PROCESS_COUNT; ++i)
        observations[i] = STARTING;
    ArgController *controller = NULL;
    char error[512];
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    return controller;
}

typedef enum { CHANGED_GENERATION, FAILED_RESCAN, STALE_RESCAN, LAUNCH_REJECTED } RunRejection;

static void test_run_rejection(ArgActivityLog *log, RunRejection reason, const char *detail,
                               ArgResult expected)
{
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    uint64_t expected_generation = previous_generation + 2;
    const ArgTuiSnapshot *view = await_registry(&tui);
    assert(view->programs[0].runtime == ARG_CHECK_PASSED);
    change_generation = reason == CHANGED_GENERATION;
    collect_fails = reason == FAILED_RESCAN;
    stale_generation = reason == STALE_RESCAN;
    launch_result = reason == LAUNCH_REJECTED ? ARG_FAILED : ARG_OK;
    ArgRequestId id;
    assert(tui.submit(tui.context, &(ArgControllerRequest){.kind = ARG_CTL_COMMAND,
           .data.command = {.type = ARG_COMMAND_RUN, .data.program = "codex"}}, &id) == ARG_OK);
    assert(view->run_request.id == id && id == 1 && view->run_request.state == ARG_REQUEST_PENDING);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->run_request.state == ARG_REQUEST_PENDING);
    assert(view->run_request.state == ARG_REQUEST_FAILED && view->run_request.error.result == expected);
    assert(strstr(view->run_request.error.detail, detail) && view->instance_count == 0);
    if (launch_result == ARG_OK) {
        assert(launches == 0 && view->programs[0].runtime == ARG_CHECK_UNKNOWN);
        reject(&tui, run_request("codex"), ARG_UNAVAILABLE);
        unsigned scans = collects;
        for (int i = 0; i < 8; ++i)
            advance(&tui);
        assert(collects == scans);

        collect_fails = false;
        stale_generation = false;
        if (reason == FAILED_RESCAN)
            scan_gate = DURING_COLLECT;
        ++clock_offset;
        view = advance(&tui);
        assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_FAILED);
        assert(view->programs[0].runtime == ARG_CHECK_UNKNOWN);
        if (reason == FAILED_RESCAN) {
            await_gate(&scan_waiting);
            advance(&tui);
            reject(&tui, run_request("codex"), ARG_BUSY);
            assert(sem_post(&resume_scan) == 0);
        }
        view = await_registry(&tui);
        scan_gate = NO_GATE;
        assert(collects == scans + 1 && launches == 0);
        assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_FAILED);
        assert(view->programs[0].runtime == ARG_CHECK_PASSED);
        ArgControllerRequest retry = run_request("codex");
        launch_result = ARG_FAILED;
        assert(tui.submit(tui.context, &retry, &id) == ARG_OK && id == 2);
        do {
            view = advance(&tui);
            pause_poll();
        } while (view->run_request.state == ARG_REQUEST_PENDING);
        assert(launches == 1 && launch_generation == scans + 2);
    } else {
        assert(launches == 1 && launch_generation == expected_generation);
        assert(strstr(view->run_request.error.detail, "fixture launch diagnostic"));
    }
    assert(polls == 0);
    arg_controller_destroy(controller);
    assert(fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
    collect_fails = stale_generation = false;
    launch_result = ARG_OK;
    fixture_run = false;
    clock_offset = 0;
}

static void test_run_unavailable(ArgActivityLog *log)
{
    process_create_fails = true;
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = await_registry(&tui);
    assert(view->programs[0].runtime == ARG_CHECK_PASSED && view->weight.verification == ARG_WEIGHT_APPLIED);
    assert(log_matches(log, "SIGCHLD reaping is unavailable") == 1);
    reject(&tui, run_request("codex"), ARG_UNAVAILABLE);
    assert(launches == 0 && polls == 0);
    arg_controller_destroy(controller);
    fixture_run = false;
    process_create_fails = false;
}

static void test_run_lost_readiness(ArgActivityLog *log)
{
    chrome_ready = true;
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = await_registry(&tui);
    assert(view->programs[2].runtime == ARG_CHECK_PASSED);
    chrome_ready = false;
    ArgControllerRequest run = run_request("chrome");
    ArgRequestId id;
    assert(tui.submit(tui.context, &run, &id) == ARG_OK);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->run_request.state == ARG_REQUEST_PENDING);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_FAILED);
    assert(view->run_request.error.result == ARG_UNAVAILABLE);
    assert(strstr(view->run_request.error.detail, "fixture GUI unavailable"));
    assert(view->programs[2].runtime == ARG_CHECK_FAILED && view->programs[0].runtime == ARG_CHECK_PASSED);
    assert(collects == 2 && launches == 0 && !view->instance_count);
    arg_controller_destroy(controller);
    fixture_run = false;
}

static int fixture_file(int directory, const char *name, const char *value)
{
    int fd = openat(directory, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    return close(fd);
}

static const ArgTuiSnapshot *await_instance(const ArgTuiController *tui, size_t row,
                                           ArgInstanceState state)
{
    const ArgTuiSnapshot *view;
    do {
        view = advance(tui);
        pause_poll();
    } while (view->instance_count <= row || view->instances[row].state != state);
    return view;
}

static const ArgTuiSnapshot *await_run(const ArgTuiController *tui)
{
    const ArgTuiSnapshot *view;
    do {
        view = advance(tui);
        pause_poll();
    } while (view->run_request.state == ARG_REQUEST_PENDING);
    return view;
}

static const ArgTuiSnapshot *await_stop_or_exit(const ArgTuiController *tui, bool exit)
{
    const ArgTuiSnapshot *view;
    do {
        view = advance(tui);
        pause_poll();
    } while ((exit ? view->exit.request.state : view->stop_request.state) == ARG_REQUEST_PENDING);
    return view;
}

static void test_run_completion(ArgActivityLog *log, ProcessObservation outcome)
{
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    await_registry(&tui);
    ArgControllerRequest run = run_request("codex");
    ArgRequestId id;
    assert(tui.submit(tui.context, &run, &id) == ARG_OK);
    await_instance(&tui, 0, ARG_INSTANCE_STARTING);
    observations[0] = outcome;
    const ArgTuiSnapshot *view;
    if (outcome == LOST_PID) {
        view = await_instance(&tui, 0, ARG_INSTANCE_UNKNOWN);
        assert(view->run_request.state == ARG_REQUEST_PENDING);
        gate_poll = true;
        unsigned before = polls;
        while (polls == before) {
            advance(&tui);
            pause_poll();
        }
        await_gate(&poll_waiting);
        clock_offset += 5;
        view = advance(&tui);
        assert(view->run_request.state == ARG_REQUEST_FAILED);
        assert(strstr(view->run_request.error.detail, "confirmation timed out"));
        assert(view->run_request.error.result == ARG_UNAVAILABLE);
        assert(view->instances[0].state == ARG_INSTANCE_UNKNOWN && !view->instances[0].termination_confirmed);
        observations[0] = RUNNING;
        assert(sem_post(&resume_poll) == 0);
        view = await_instance(&tui, 0, ARG_INSTANCE_RUNNING);
        assert(strstr(view->run_request.error.detail, "confirmation timed out"));
    } else {
        view = await_run(&tui);
        const char *detail = outcome == FAILED ? "Process exec" :
                             outcome == GATE_FAILURE ? "Process process identity" :
                             "did not reach verified Running";
        assert(strstr(view->run_request.error.detail, detail));
        if (outcome == FAST_EXIT || outcome == GATE_FAILURE) {
            assert(!view->instances[0].main_pid && !view->instances[0].main_pid_confirmed);
            ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
            ArgRequestId exit_id;
            assert(tui.submit(tui.context, &exit, &exit_id) == ARG_OK);
            view = await_stop_or_exit(&tui, true);
            assert(view->exit.request.id == exit_id && view->exit.may_close_tui);
        } else if (outcome == EXITED) {
            unsigned before = polls;
            ++clock_offset;
            advance(&tui);
            assert(polls == before);
        }
    }
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_FAILED);
    assert(view->instances[0].termination_confirmed ==
           (outcome == EXITED || outcome == FAST_EXIT || outcome == GATE_FAILURE));
    assert(view->instances[0].stop_available == (outcome == LOST_PID));
    arg_controller_destroy(controller);
    fixture_run = false;
    clock_offset = 0;
}

static void test_run_observations(ArgActivityLog *log)
{
    char root[] = "/tmp/arg-controller-monitor-XXXXXX";
    assert(mkdtemp(root));
    int directory = open(root, O_RDONLY | O_DIRECTORY);
    assert(directory >= 0);
    const char *memory[] = {"4194304\n", "7340032\n", "2097152\n"};
    int scopes[PROCESS_COUNT];
    for (size_t i = 0; i < PROCESS_COUNT; ++i) {
        assert(mkdirat(directory, scope_paths[i] + 1, 0700) == 0);
        scopes[i] = openat(directory, scope_paths[i] + 1, O_RDONLY | O_DIRECTORY);
        assert(scopes[i] >= 0);
        assert(fixture_file(scopes[i], "memory.current", memory[i]) == 0);
        assert(fixture_file(scopes[i], "cpu.stat", "usage_usec 5000\n") == 0);
    }
    monitor_root = root;
    chrome_ready = true;

    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = await_registry(&tui);
    ArgProgramId codex = view->programs[0].id;
    ArgProgramId chrome = view->programs[2].id;
    reject(&tui, run_request(NULL), ARG_INVALID);
    reject(&tui, run_request("other"), ARG_INVALID);
    reject(&tui, run_request("claude"), ARG_UNSUPPORTED);
    char program[] = "codex";
    ArgControllerRequest run = run_request(program);
    ArgControllerRequest weight = {.kind = ARG_CTL_APPLY_WEIGHT, .data.weight.mode = ARG_WEIGHT_TO_APP};
    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    ArgRequestId id;
    assert(tui.submit(tui.context, &run, &id) == ARG_OK && id == 1);
    program[0] = 'X';
    assert(view->run_request.state == ARG_REQUEST_PENDING);
    reject(&tui, run_request("codex"), ARG_BUSY);
    do {
        view = advance(&tui);
        pause_poll();
    } while (!view->instance_count);
    assert(launches == 1 && launch_generation == 2);
    assert(view->instances[0].id.words[1] == 51 && view->instances[0].program == codex);
    assert(view->instances[0].state == ARG_INSTANCE_STARTING && view->run_request.state == ARG_REQUEST_PENDING);
    assert(!view->instances[0].stop_available && !view->instances[0].termination_confirmed);
    reject(&tui, weight, ARG_BUSY);
    reject(&tui, exit, ARG_BUSY);

    fail_snapshot = true;
    do {
        view = advance(&tui);
        pause_poll();
    } while (!view->run_request.error.detail || !strstr(view->run_request.error.detail, "snapshot"));
    assert(view->instance_count == 1 && view->instances[0].id.words[1] == FIRST_INSTANCE);
    assert(view->instances[0].state == ARG_INSTANCE_UNKNOWN && view->run_request.state == ARG_REQUEST_PENDING);
    assert(view->agent_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);

    failed_instance = FIRST_INSTANCE;
    do {
        view = advance(&tui);
        pause_poll();
    } while (!view->run_request.error.detail || !strstr(view->run_request.error.detail, "Cannot read"));
    assert(view->instances[0].state == ARG_INSTANCE_UNKNOWN && !view->instances[0].main_pid_confirmed);
    assert(view->run_request.state == ARG_REQUEST_PENDING);
    assert(strstr(view->run_request.error.detail, "Cannot read"));
    assert(view->instances[0].error.result == ARG_UNAVAILABLE);
    failed_instance = 0;

    observations[0] = LOST_PID;
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->run_request.error.result != ARG_FAILED);
    assert(view->instances[0].state == ARG_INSTANCE_UNKNOWN);
    assert(view->run_request.state == ARG_REQUEST_PENDING);
    assert(strstr(view->run_request.error.detail, "Process scope"));

    gate_poll = true;
    unsigned before = polls;
    while (polls == before) {
        advance(&tui);
        pause_poll();
    }
    await_gate(&poll_waiting);
    for (int i = 0; i < 8; ++i)
        assert(advance(&tui)->run_request.state == ARG_REQUEST_PENDING);
    assert(polls == before + 1);
    observations[0] = RUNNING;
    assert(sem_post(&resume_poll) == 0);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->run_request.state == ARG_REQUEST_PENDING);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_SUCCEEDED);
    assert(view->instances[0].state == ARG_INSTANCE_RUNNING && view->instances[0].main_pid == 634);
    assert(view->agent_metrics.running == 1 && view->agent_metrics.monitored == 1);
    before = polls;
    policy_read_fails = true;
    assert(tui.submit(tui.context, &weight, &id) == ARG_OK && id == 2);
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->weight.verification != ARG_WEIGHT_MISMATCH);
    policy_read_fails = false;
    assert(prepares == 2 && polls > before);
    assert(view->weight_request.id == 2 && view->weight_request.state == ARG_REQUEST_FAILED);

    run = run_request("chrome");
    assert(tui.submit(tui.context, &run, &id) == ARG_OK && id == 3);
    view = await_instance(&tui, 0, ARG_INSTANCE_STARTING);
    assert(launches == 2 && launch_generation == 3 && view->instances[0].program == chrome);
    assert(view->instances[0].id.words[1] == FIRST_INSTANCE + 1 && view->instances[1].id.words[1] == FIRST_INSTANCE);
    assert(view->run_request.state == ARG_REQUEST_PENDING);
    observations[1] = RUNNING;
    view = await_run(&tui);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_SUCCEEDED);
    assert(view->instances[0].state == ARG_INSTANCE_RUNNING && view->instances[0].main_pid == 635);
    assert(view->instances[1].state == ARG_INSTANCE_RUNNING && view->instances[1].main_pid == 634);
    assert(view->instances[0].group == ARG_GROUP_APP && view->instances[1].group == ARG_GROUP_AGENT);
    assert(view->app_metrics.running == 1 && view->app_metrics.monitored == 1);
    assert(view->agent_metrics.running == 1 && view->agent_metrics.monitored == 1);

    ArgInstanceId app_id = view->instances[0].id, agent_id = view->instances[1].id;
    unsigned snapshot_errors = log_matches(log, "Cannot allocate a Process Manager snapshot");
    monitor_tick = 0;
    fail_snapshot = true;
    do {
        view = advance(&tui);
        pause_poll();
    } while (view->app_metrics.memory_mib.state == ARG_METRIC_VALID);
    assert(view->instance_count == 2);
    assert(!memcmp(&view->instances[0].id, &app_id, sizeof app_id));
    assert(!memcmp(&view->instances[1].id, &agent_id, sizeof agent_id));
    for (size_t i = 0; i < view->instance_count; ++i) {
        const ArgInstanceView *instance = &view->instances[i];
        assert(instance->state == ARG_INSTANCE_UNKNOWN && !instance->main_pid_confirmed);
        assert(instance->main_pid == 0 && !instance->termination_confirmed && instance->stop_available);
        assert(instance->error.result == ARG_FAILED && strstr(instance->error.detail, "snapshot"));
    }
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE && view->app_metrics.running == 0);
    assert(view->agent_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE && view->agent_metrics.running == 0);
    assert(!view->app_metrics.monitored && !view->agent_metrics.monitored);
    assert(view->app_metrics.cpu_percent.state == ARG_METRIC_UNAVAILABLE &&
           view->agent_metrics.cpu_share.state == ARG_METRIC_UNAVAILABLE);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_SUCCEEDED);

    ArgControllerRequest stop = {.kind = ARG_CTL_COMMAND,
        .data.command = {.type = ARG_COMMAND_STOP, .data.instance = app_id}};
    ArgRequestId stop_id;
    fail_snapshot = true;
    assert(tui.submit(tui.context, &stop, &stop_id) == ARG_OK);
    uint64_t stop_revision = view->revision;
    while (advance(&tui)->revision == stop_revision)
        pause_poll();
    assert(view->stop_request.id == stop_id && view->stop_request.state == ARG_REQUEST_PENDING);
    assert(view->instances[0].state == ARG_INSTANCE_UNKNOWN && view->instances[0].id.words[1] == app_id.words[1]);
    assert(log_matches(log, "Cannot allocate a Process Manager snapshot") == snapshot_errors + 1);
    monitor_tick = 1000000;
    view = await_instance(&tui, 0, ARG_INSTANCE_STOPPING);
    assert(!memcmp(&view->instances[0].id, &app_id, sizeof app_id));
    assert(view->stop_request.id == stop_id && view->stop_request.state == ARG_REQUEST_PENDING);
    assert(view->instances[1].state == ARG_INSTANCE_RUNNING && view->agent_metrics.monitored == 1);
    expired_stop = app_id.words[1];
    view = await_stop_or_exit(&tui, false);
    assert(view->stop_request.id == stop_id && view->stop_request.state == ARG_REQUEST_FAILED);
    expired_stop = 0;
    ++clock_offset;
    view = await_instance(&tui, 0, ARG_INSTANCE_RUNNING);
    while (view->instances[0].error.detail) {
        view = advance(&tui);
        pause_poll();
    }
    assert(view->app_metrics.running == 1 && view->app_metrics.monitored == 1);
    assert(view->agent_metrics.running == 1 && view->agent_metrics.monitored == 1);

    monitor_tick = 0;
    observations[1] = LOST_PID;
    view = await_instance(&tui, 0, ARG_INSTANCE_UNKNOWN);
    assert(view->app_metrics.running == 0 && view->app_metrics.monitored == 1);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_VALID && view->app_metrics.memory_mib.value == 7);
    assert(view->instances[1].state == ARG_INSTANCE_RUNNING && view->agent_metrics.running == 1);

    failed_instance = FIRST_INSTANCE + 1;
    do {
        view = advance(&tui);
        pause_poll();
    } while (!view->instances[0].error.detail || !strstr(view->instances[0].error.detail, "Cannot read"));
    assert(view->instances[0].state == ARG_INSTANCE_UNKNOWN && !view->instances[0].main_pid_confirmed);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE && view->app_metrics.monitored == 0);
    assert(view->agent_metrics.memory_mib.state == ARG_METRIC_VALID && view->agent_metrics.memory_mib.value == 4);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_SUCCEEDED);
    failed_instance = 0;
    observations[1] = RUNNING;
    monitor_tick = 1000000;
    view = await_instance(&tui, 0, ARG_INSTANCE_RUNNING);

    run = run_request("codex");
    assert(tui.submit(tui.context, &run, &id) == ARG_OK && id == stop_id + 1);
    view = await_instance(&tui, 0, ARG_INSTANCE_STARTING);
    assert(view->instances[0].program == codex && view->instances[2].program == codex);
    assert(view->instances[0].id.words[1] == FIRST_INSTANCE + 2);
    assert(view->instances[2].id.words[1] == FIRST_INSTANCE && view->instances[2].main_pid == 634);
    observations[2] = LOST_PID;
    view = await_instance(&tui, 0, ARG_INSTANCE_UNKNOWN);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_PENDING);
    assert(view->instances[2].state == ARG_INSTANCE_RUNNING);
    observations[2] = RUNNING;
    view = await_run(&tui);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_SUCCEEDED);
    assert(view->instances[0].main_pid == 636 && view->agent_metrics.running == 2);
    assert(view->agent_metrics.monitored == 2 && view->agent_metrics.memory_mib.value == 6);
    assert(view->app_metrics.monitored == 1 && view->app_metrics.memory_mib.value == 7);
    advance(&tui); /* Baseline for all three scopes. */
    for (size_t i = 0; i < PROCESS_COUNT; ++i) {
        static const char sample[] = "usage_usec 105000\n";
        int cpu = openat(scopes[i], "cpu.stat", O_WRONLY | O_TRUNC);
        assert(cpu >= 0 && write(cpu, sample, sizeof sample - 1) == sizeof sample - 1);
        assert(close(cpu) == 0);
    }
    view = advance(&tui);
    assert(view->agent_metrics.cpu_percent.state == ARG_METRIC_VALID && view->agent_metrics.cpu_percent.value == 20);
    assert(view->app_metrics.cpu_percent.state == ARG_METRIC_VALID && view->app_metrics.cpu_percent.value == 10);

    monitor_tick = 0;
    observations[0] = EXITED;
    view = await_instance(&tui, 2, ARG_INSTANCE_EXITED);
    assert(view->instances[0].state == ARG_INSTANCE_RUNNING && view->instances[1].state == ARG_INSTANCE_RUNNING);
    assert(view->agent_metrics.running == 1 && view->agent_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_VALID && view->app_metrics.memory_mib.value == 7);
    monitor_tick = 1000000;
    view = advance(&tui);
    assert(view->agent_metrics.monitored == 1 && view->agent_metrics.memory_mib.value == 2);

    monitor_tick = 0;
    observations[1] = ESCAPED;
    view = await_instance(&tui, 1, ARG_INSTANCE_UNKNOWN);
    assert(strstr(view->instances[1].error.detail, "left its ARG scope"));
    assert(view->instances[0].state == ARG_INSTANCE_RUNNING && view->agent_metrics.running == 1);
    assert(view->app_metrics.running == 0 && view->app_metrics.monitored == 1);
    observations[1] = FOREIGN_SCOPE;
    while (view->app_metrics.monitored) {
        view = advance(&tui);
        pause_poll();
    }
    assert(view->instances[1].state == ARG_INSTANCE_UNKNOWN);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);
    assert(view->agent_metrics.running == 1 && view->agent_metrics.memory_mib.value == 2);
    assert(!view->instances[1].stop_available && !view->instances[1].termination_confirmed);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_SUCCEEDED);

    before = polls;
    process_busy_once = true;
    arg_controller_destroy(controller);
    assert(busy_destroys == 1 && polls == before + 1);
    assert(log_matches(log, "Process Manager cleanup is busy") == 1);
    assert(fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
    fixture_run = chrome_ready = false;
    clock_offset = 0;
    monitor_root = NULL;
    monitor_tick = 1000000;
    for (size_t i = 0; i < PROCESS_COUNT; ++i) {
        assert(unlinkat(scopes[i], "cpu.stat", 0) == 0 && unlinkat(scopes[i], "memory.current", 0) == 0);
        assert(close(scopes[i]) == 0 && unlinkat(directory, scope_paths[i] + 1, AT_REMOVEDIR) == 0);
    }
    assert(close(directory) == 0 && rmdir(root) == 0);
}

static ArgInstanceId launch_running(const ArgTuiController *tui, const char *program, size_t index)
{
    ArgControllerRequest run = run_request(program);
    ArgRequestId id;
    assert(tui->submit(tui->context, &run, &id) == ARG_OK);
    const ArgTuiSnapshot *view = await_instance(tui, 0, ARG_INSTANCE_STARTING);
    assert(view->run_request.state == ARG_REQUEST_PENDING);
    observations[index] = RUNNING;
    view = await_run(tui);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_SUCCEEDED);
    return view->instances[0].id;
}

static void test_registry_recovery(ArgActivityLog *log)
{
    static const char error[] = "Registry scan collection failed";
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = await_registry(&tui);
    assert(collects == 1 && view->programs[0].runtime == ARG_CHECK_PASSED);

    unsigned errors = log_matches(log, error);
    collect_fails = true;
    ArgControllerRequest run = run_request("codex");
    ArgRequestId failed;
    assert(tui.submit(tui.context, &run, &failed) == ARG_OK);
    view = await_run(&tui);
    assert(collects == 2 && launches == 0);
    assert(view->run_request.state == ARG_REQUEST_FAILED && view->run_request.error.result == ARG_FAILED);
    assert(strstr(view->run_request.error.detail, error));
    reject(&tui, run, ARG_UNAVAILABLE);

    ++clock_offset;
    advance(&tui);
    view = await_registry(&tui);
    assert(collects == 3 && launches == 0 && view->programs[0].runtime == ARG_CHECK_UNKNOWN);
    for (int i = 0; i < 8; ++i) {
        advance(&tui);
        pause_poll();
    }
    assert(collects == 3 && view->programs[0].runtime == ARG_CHECK_UNKNOWN);
    reject(&tui, run, ARG_UNAVAILABLE);

    collect_fails = false;
    clock_offset += 12;
    advance(&tui);
    view = await_registry(&tui);
    assert(collects == 4 && view->programs[0].runtime == ARG_CHECK_PASSED);
    assert(launches == 0 && view->instance_count == 0);
    assert(view->run_request.id == failed && view->run_request.state == ARG_REQUEST_FAILED);
    assert(view->run_request.error.result == ARG_FAILED && strstr(view->run_request.error.detail, error));
    assert(log_matches(log, error) == errors + 1);

    launch_running(&tui, "codex", 0);
    assert(view->run_request.id == failed + 1 && launches == 1 && launch_generation == 5);

    collect_fails = true;
    ArgRequestId id;
    assert(tui.submit(tui.context, &run, &id) == ARG_OK);
    view = await_run(&tui);
    assert(collects == 6 && launches == 1 && view->run_request.state == ARG_REQUEST_FAILED);
    assert(log_matches(log, error) == errors + 2);
    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK);
    view = await_instance(&tui, 0, ARG_INSTANCE_STOPPING);
    clock_offset += 12;
    for (int i = 0; i < 8; ++i)
        assert(advance(&tui)->exit.request.state == ARG_REQUEST_PENDING);
    assert(collects == 6);
    observations[0] = EXITED;
    ++clock_offset;
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.id == id && view->exit.may_close_tui);
    clock_offset += 12;
    advance(&tui);
    arg_controller_destroy(controller);
    assert(collects == 6 && fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
    collect_fails = fixture_run = false;
    clock_offset = 0;
}

static void test_launch_error_precedence(ArgActivityLog *log)
{
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    await_registry(&tui);
    launch_running(&tui, "codex", 0);
    unsigned launches_logged = log_matches(log, "Process exec");
    unsigned scopes_logged = log_matches(log, "Lifecycle scope");
    ArgControllerRequest run = run_request("codex");
    ArgRequestId id;
    assert(tui.submit(tui.context, &run, &id) == ARG_OK);
    const ArgTuiSnapshot *view = await_instance(&tui, 0, ARG_INSTANCE_STARTING);
    ArgInstanceId target = view->instances[0].id;
    lifecycle_scope_error = target.words[1];
    observations[1] = FAILED;
    view = await_run(&tui);
    assert(view->run_request.id == id && view->run_request.state == ARG_REQUEST_FAILED);
    assert(view->run_request.error.result == ARG_FAILED);
    char reason[96];
    snprintf(reason, sizeof reason, "Process exec (result %d, errno %d)", ARG_FAILED, ENOENT);
    assert(!strcmp(view->run_request.error.detail, reason));
    assert(view->instances[0].id.words[1] == target.words[1]);
    assert(view->instances[0].state == ARG_INSTANCE_UNKNOWN);
    assert(view->instances[0].error.result == ARG_UNAVAILABLE);
    assert(strstr(view->instances[0].error.detail, "Lifecycle scope"));
    assert(view->instances[1].state == ARG_INSTANCE_RUNNING && view->instances[1].error.result == ARG_OK);

    for (int i = 0; i < 2; ++i) {
        ++clock_offset;
        advance(&tui);
        /* The poll completion changes the revision after the queueing pump. */
        uint64_t revision = view->revision;
        while (advance(&tui)->revision == revision)
            pause_poll();
    }
    assert(log_matches(log, "Process exec") == launches_logged + 1);
    assert(log_matches(log, "Lifecycle scope") == scopes_logged + 1);
    assert(view->run_request.id == id && !strcmp(view->run_request.error.detail, reason));
    arg_controller_destroy(controller);
    lifecycle_scope_error = 0;
    fixture_run = false;
    clock_offset = 0;
}

static void test_lifecycle_integration(ArgActivityLog *log)
{
    chrome_ready = true;
    verify_exit_cleanup = true;
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    await_registry(&tui);
    ArgInstanceId first = launch_running(&tui, "codex", 0);
    ArgInstanceId chrome = launch_running(&tui, "chrome", 1);
    ArgInstanceId last = launch_running(&tui, "codex", 2);

    premature_exit = true;
    const ArgTuiSnapshot *view = await_instance(&tui, 2, ARG_INSTANCE_UNKNOWN);
    assert(!view->instances[2].termination_confirmed);
    assert(strstr(view->instances[2].error.detail, "termination is unconfirmed"));
    premature_exit = false;
    await_instance(&tui, 2, ARG_INSTANCE_RUNNING);

    ArgControllerRequest stop = {.kind = ARG_CTL_COMMAND,
        .data.command = {.type = ARG_COMMAND_STOP, .data.instance = last}};
    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    ArgControllerRequest run = run_request("codex");
    ArgRequestId id, retry;

    fail_dispatch_snapshot = true;
    assert(tui.submit(tui.context, &stop, &id) == ARG_OK);
    view = await_instance(&tui, 0, ARG_INSTANCE_STOPPING);
    assert(view->stop_request.id == id && view->stop_request.state == ARG_REQUEST_PENDING);
    assert(!view->stop_request.error.detail);
    assert(view->agent_metrics.running == 1 && view->app_metrics.running == 1);
    assert(!view->agent_metrics.monitored && !view->app_metrics.monitored);
    assert(view->agent_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);
    assert(!view->instances[0].termination_confirmed && !view->instances[0].stop_available);
    reject(&tui, stop, ARG_BUSY);
    reject(&tui, exit, ARG_BUSY);
    expired_stop = last.words[1];
    view = await_stop_or_exit(&tui, false);
    assert(view->stop_request.id == id && view->stop_request.state == ARG_REQUEST_FAILED);
    assert(strstr(view->stop_request.error.detail, "fixture Stop deadline expired"));
    assert(view->instances[0].state == ARG_INSTANCE_RUNNING && view->instances[0].stop_available);
    assert(view->instances[0].error.result == ARG_OK && !view->instances[0].error.detail);
    expired_stop = 0;
    assert(tui.submit(tui.context, &stop, &retry) == ARG_OK && retry == id + 1);
    await_instance(&tui, 0, ARG_INSTANCE_STOPPING);
    observations[2] = EXITED;
    view = await_stop_or_exit(&tui, false);
    assert(view->stop_request.id == retry && view->stop_request.state == ARG_REQUEST_SUCCEEDED);
    assert(view->instances[0].termination_confirmed && !view->instances[0].stop_available);
    assert(view->instances[1].state == ARG_INSTANCE_RUNNING && view->instances[2].state == ARG_INSTANCE_RUNNING);

    unsigned before = repairs;
    observations[1] = ESCAPED;
    view = await_instance(&tui, 1, ARG_INSTANCE_UNKNOWN);
    assert(repairs > before && strstr(view->instances[1].error.detail, "fixture desktop scope"));
    unsigned errors = log_matches(log, "fixture desktop scope");
    before = repairs;
    while (repairs < before + 2) {
        advance(&tui);
        pause_poll();
    }
    uint64_t revision = view->revision;
    while (advance(&tui)->revision == revision)
        pause_poll();
    assert(log_matches(log, "fixture desktop scope") == errors);
    assert(view->instances[2].state == ARG_INSTANCE_RUNNING);

    fail_dispatch_snapshot = true;
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK);
    view = await_instance(&tui, 2, ARG_INSTANCE_STOPPING);
    assert(view->exit.request.id == id && view->exit.request.state == ARG_REQUEST_PENDING);
    assert(!view->exit.request.error.detail);
    assert(!view->exit.may_close_tui && !view->exit.all_programs_stopped);
    reject(&tui, run, ARG_BUSY);
    reject(&tui, exit, ARG_BUSY);
    observations[first.words[1] - FIRST_INSTANCE] = EXITED;
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.id == id && view->exit.request.state == ARG_REQUEST_PARTIAL);
    assert(strstr(view->exit.request.error.detail, "1/2 cleaned up, 1 failed"));
    assert(!view->exit.may_close_tui && !view->exit.all_programs_stopped);
    assert(view->instances[1].id.words[1] == chrome.words[1] && !view->instances[1].termination_confirmed);

    repair_app = true;
    view = await_instance(&tui, 1, ARG_INSTANCE_RUNNING);
    assert(view->instances[1].stop_available && view->instances[1].main_pid_confirmed);
    fail_poll_snapshot = true;
    assert(tui.submit(tui.context, &exit, &retry) == ARG_OK && retry == id + 1);
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.id == retry && view->exit.request.state == ARG_REQUEST_FAILED);
    assert(strstr(view->exit.request.error.detail, "Lifecycle Stop All request failed"));
    assert(!view->exit.may_close_tui && view->instances[1].state == ARG_INSTANCE_RUNNING);

    id = retry;
    process_busy_once = true;
    fail_batch_completion_snapshot = true;
    assert(tui.submit(tui.context, &exit, &retry) == ARG_OK && retry == id + 1);
    await_instance(&tui, 1, ARG_INSTANCE_STOPPING);
    observations[1] = EXITED;
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.id == retry && view->exit.request.state == ARG_REQUEST_FAILED);
    assert(!fail_batch_completion_snapshot);
    assert(strstr(view->exit.request.error.detail, "Process Manager cleanup is incomplete"));
    assert(!view->exit.may_close_tui && !view->exit.all_programs_stopped);
    reject(&tui, run, ARG_BUSY);
    assert(tui.submit(tui.context, &exit, &id) == ARG_OK && id == retry + 1);
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.id == id && view->exit.request.state == ARG_REQUEST_SUCCEEDED);
    assert(view->exit.may_close_tui && view->exit.all_programs_stopped);
    assert(!life_live && !process_live && fcntl(lock_fd, F_GETFD) >= 0);
    arg_controller_destroy(controller);
    assert(fcntl(lock_fd, F_GETFD) == -1 && errno == EBADF);
    repair_app = verify_exit_cleanup = fixture_run = chrome_ready = false;
}

static void test_late_selected_stop(ArgActivityLog *log)
{
    verify_exit_cleanup = true;
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    await_registry(&tui);
    ArgInstanceId target = launch_running(&tui, "codex", 0);
    ArgControllerRequest stop = {.kind = ARG_CTL_COMMAND,
        .data.command = {.type = ARG_COMMAND_STOP, .data.instance = target}};
    ArgRequestId id;
    assert(tui.submit(tui.context, &stop, &id) == ARG_OK);
    await_instance(&tui, 0, ARG_INSTANCE_STOPPING);
    expired_stop = target.words[1];
    observations[0] = EXITED;
    const ArgTuiSnapshot *view = await_stop_or_exit(&tui, false);
    assert(view->stop_request.id == id && view->stop_request.state == ARG_REQUEST_FAILED);
    char reason[64];
    snprintf(reason, sizeof reason, "errno %d", ETIMEDOUT);
    assert(strstr(view->stop_request.error.detail, reason));
    assert(view->instances[0].state == ARG_INSTANCE_EXITED && view->instances[0].termination_confirmed);
    assert(view->instances[0].error.result == ARG_OK && !view->instances[0].stop_available);

    ArgControllerRequest exit = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    ArgRequestId exit_id;
    assert(tui.submit(tui.context, &exit, &exit_id) == ARG_OK);
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.id == exit_id && view->exit.may_close_tui);
    assert(view->stop_request.id == id && view->stop_request.state == ARG_REQUEST_FAILED);
    arg_controller_destroy(controller);
    expired_stop = 0;
    verify_exit_cleanup = fixture_run = false;
}

static void test_stop_all_target_failure(ArgActivityLog *log)
{
    chrome_ready = true;
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    await_registry(&tui);
    ArgInstanceId codex = launch_running(&tui, "codex", 0);
    launch_running(&tui, "chrome", 1);

    ArgControllerRequest request = {.kind = ARG_CTL_EXIT, .data.exit = ARG_EXIT_STOP_ALL};
    ArgRequestId batch;
    assert(tui.submit(tui.context, &request, &batch) == ARG_OK);
    await_instance(&tui, 1, ARG_INSTANCE_STOPPING);
    observations[1] = EXITED;
    await_instance(&tui, 0, ARG_INSTANCE_EXITED);
    expired_stop = codex.words[1];
    const ArgTuiSnapshot *view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.id == batch && view->exit.request.state == ARG_REQUEST_PARTIAL);
    assert(!view->exit.may_close_tui && !view->exit.all_programs_stopped);
    assert(view->instances[0].termination_confirmed && view->instances[1].state == ARG_INSTANCE_RUNNING);
    assert(view->instances[1].error.result == ARG_OK && !view->instances[1].error.detail);
    const char *detail = view->exit.request.error.detail;
    assert(strstr(detail, "1/2 cleaned up, 1 failed"));
    char reason[40];
    snprintf(reason, sizeof reason, "errno %d", ETIMEDOUT);
    assert(strstr(detail, "Codex CLI") && strstr(detail, reason));
    assert(strstr(detail, "fixture Stop deadline expired"));
    assert(strstr(detail, "Google Chrome: Termination and cleanup confirmed"));
    char log_line[160];
    snprintf(log_line, sizeof log_line, "Stop All #%ju Codex CLI: Lifecycle Stop (result %d, %s): "
             "fixture Stop deadline expired", (uintmax_t)batch, ARG_FAILED, reason);
    assert(log_matches(log, log_line) == 1);
    char saved[768];
    snprintf(saved, sizeof saved, "%s", detail);

    observations[0] = EXITED;
    view = await_instance(&tui, 1, ARG_INSTANCE_EXITED);
    assert(view->exit.request.id == batch && view->exit.request.state == ARG_REQUEST_PARTIAL);
    assert(!strcmp(view->exit.request.error.detail, saved) && !view->exit.may_close_tui);

    ArgRequestId retry;
    fail_poll_snapshot = true;
    assert(tui.submit(tui.context, &request, &retry) == ARG_OK && retry > batch);
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.state == ARG_REQUEST_FAILED && view->exit.request.id == retry);
    assert(!strstr(view->exit.request.error.detail, "fixture Stop deadline expired"));
    assert(tui.submit(tui.context, &request, &retry) == ARG_OK);
    view = await_stop_or_exit(&tui, true);
    assert(view->exit.request.state == ARG_REQUEST_SUCCEEDED && view->exit.may_close_tui);
    assert(!view->exit.request.error.detail);
    arg_controller_destroy(controller);
    expired_stop = 0;
    chrome_ready = fixture_run = false;
}

static void test_empty_monitor_recovery(ArgActivityLog *log, unsigned failures)
{
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    await_registry(&tui);
    ArgInstanceId id = launch_running(&tui, "codex", 0);
    ArgControllerRequest stop = {.kind = ARG_CTL_COMMAND,
        .data.command = {.type = ARG_COMMAND_STOP, .data.instance = id}};
    ArgRequestId accepted;
    assert(tui.submit(tui.context, &stop, &accepted) == ARG_OK);
    await_instance(&tui, 0, ARG_INSTANCE_STOPPING);
    final_snapshot_failures = failures;
    observations[0] = EXITED;
    const ArgTuiSnapshot *view = await_stop_or_exit(&tui, false);
    assert(view->stop_request.state == ARG_REQUEST_SUCCEEDED && view->instances[0].termination_confirmed);
    assert(!view->agent_metrics.running && !view->agent_metrics.monitored);
    assert(view->agent_metrics.cpu_share.state == ARG_METRIC_UNAVAILABLE);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);

    unsigned stopped_at = polls;
    for (unsigned i = 0; i < failures + 4; ++i) {
        clock_offset += 50;
        for (unsigned j = 0; j < 10; ++j) {
            view = advance(&tui);
            pause_poll();
        }
    }
    assert(polls == stopped_at + failures && !final_snapshot_failures);
    const ArgGroupMetrics *groups[] = {&view->agent_metrics, &view->app_metrics};
    for (size_t i = 0; i < sizeof groups / sizeof *groups; ++i) {
        const ArgGroupMetrics *group = groups[i];
        assert(!group->running && !group->monitored);
        assert(group->cpu_percent.state == ARG_METRIC_VALID && group->cpu_percent.value == 0);
        assert(group->cpu_share.state == ARG_METRIC_IDLE);
        assert(group->memory_mib.state == ARG_METRIC_VALID && group->memory_mib.value == 0);
    }
    arg_controller_destroy(controller);
    fixture_run = false;
    clock_offset = 0;
}

static void test_immediate_stop_rejection(ArgActivityLog *log)
{
    ArgController *controller = start_run_fixture(log);
    ArgTuiController tui = arg_controller_tui(controller);
    await_registry(&tui);
    ArgInstanceId id = launch_running(&tui, "codex", 0);
    ArgControllerRequest stop = {.kind = ARG_CTL_COMMAND,
        .data.command = {.type = ARG_COMMAND_STOP, .data.instance = id}};
    stop_denied = true;
    ArgRequestId accepted;
    assert(tui.submit(tui.context, &stop, &accepted) == ARG_OK);
    const ArgTuiSnapshot *view = await_stop_or_exit(&tui, false);
    assert(view->stop_request.id == accepted && view->stop_request.state == ARG_REQUEST_FAILED);
    char number[40];
    snprintf(number, sizeof number, "errno %d", EACCES);
    assert(strstr(view->stop_request.error.detail, number));
    assert(strstr(view->stop_request.error.detail, "fixture StopUnit denied"));
    assert(view->instances[0].state == ARG_INSTANCE_RUNNING && view->instances[0].error.result == ARG_OK);

    stop_denied = false;
    fail_poll_snapshot = true;
    assert(tui.submit(tui.context, &stop, &accepted) == ARG_OK);
    view = await_stop_or_exit(&tui, false);
    assert(view->stop_request.id == accepted && view->stop_request.state == ARG_REQUEST_FAILED);
    assert(strstr(view->stop_request.error.detail, "Lifecycle Stop request failed"));
    assert(!strstr(view->stop_request.error.detail, "fixture StopUnit denied"));
    arg_controller_destroy(controller);
    fixture_run = false;
}

static ArgTuiController pty_tui;

static ArgResult pump_pty(void *context)
{
    ArgResult status = pty_tui.pump(context);
    const ArgTuiSnapshot *view = pty_tui.get_snapshot(context);
    if (view->run_request.state == ARG_REQUEST_SUCCEEDED) {
        struct pollfd control = {.fd = pty_commands, .events = POLLIN};
        if (poll(&control, 1, 0) == 1) {
            char command;
            assert(read(pty_commands, &command, 1) == 1 && command == 'e');
            assert(view->exit.request.state == ARG_REQUEST_PENDING);
            observations[0] = EXITED;
        }
    }
    return status;
}

static ArgResult pump_exit_pty(void *context)
{
    struct pollfd control = {.fd = pty_commands, .events = POLLIN};
    if (poll(&control, 1, 0) == 1) {
        char command;
        assert(read(pty_commands, &command, 1) == 1 && command == 'o');
        foreign_slice = false;
        fputs("ownership restored\n", stderr);
    }
    return pty_tui.pump(context);
}

static int run_exit_pty_fixture(ArgActivityLog *log, int control)
{
    foreign_slice = true;
    pty_commands = control;
    ArgController *controller = NULL;
    char error[512];
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    pty_tui = arg_controller_tui(controller);
    await_registry(&pty_tui);
    ArgTuiController tui = pty_tui;
    tui.pump = pump_exit_pty;
    assert(arg_tui_run_with_controller(log, &tui) == ARG_OK);
    const ArgTuiSnapshot *view = tui.get_snapshot(tui.context);
    assert(view->exit.request.id == 2 && view->exit.may_close_tui);
    arg_controller_destroy(controller);
    arg_log_destroy(log);
    return 0;
}

static int run_pty_fixture(ArgActivityLog *log, int control)
{
    pty_commands = control;
    gate_poll = true;
    ArgController *controller = start_run_fixture(log);
    pty_tui = arg_controller_tui(controller);
    ArgTuiController tui = pty_tui;
    tui.pump = pump_pty;
    verify_exit_cleanup = true;
    assert(arg_tui_run_with_controller(log, &tui) == ARG_OK);
    const ArgTuiSnapshot *view = tui.get_snapshot(tui.context);
    assert(view->run_request.state == ARG_REQUEST_SUCCEEDED);
    assert(view->exit.request.state == ARG_REQUEST_SUCCEEDED && view->exit.may_close_tui);
    arg_controller_destroy(controller);
    arg_log_destroy(log);
    return 0;
}

int main(int argc, char **argv)
{
    alarm(30);
    main_thread = pthread_self();
    ArgActivityLog *log = arg_log_create();
    assert(log);
    if (argc == 3 && strcmp(argv[2], "process-poll") == 0)
        return run_pty_fixture(log, atoi(argv[1]));
    if (argc == 3 && strcmp(argv[2], "exit-verification") == 0)
        return run_exit_pty_fixture(log, atoi(argv[1]));
    assert(sem_init(&applying, 0, 0) == 0);
    assert(sem_init(&resume_apply, 0, 0) == 0);
    assert(sem_init(&scan_waiting, 0, 0) == 0);
    assert(sem_init(&resume_scan, 0, 0) == 0);
    assert(sem_init(&poll_waiting, 0, 0) == 0);
    assert(sem_init(&resume_poll, 0, 0) == 0);
    if (argc == 2) {
        if (!strcmp(argv[1], "registry-recovery"))
            test_registry_recovery(log);
        else if (!strcmp(argv[1], "snapshot-allocation"))
            test_run_observations(log);
        else if (!strcmp(argv[1], "review-exit"))
            test_exit_with_foreign_slice(log);
        else if (!strcmp(argv[1], "review-batch"))
            test_stop_all_target_failure(log);
        else if (!strcmp(argv[1], "review-monitor")) {
            test_empty_monitor_recovery(log, 1);
            test_empty_monitor_recovery(log, 3);
        } else if (!strcmp(argv[1], "review-stop"))
            test_immediate_stop_rejection(log);
        else if (!strcmp(argv[1], "lifecycle")) {
            test_run_completion(log, FAST_EXIT);
            test_run_completion(log, GATE_FAILURE);
            test_lifecycle_integration(log);
            test_late_selected_stop(log);
        }
        else {
            assert(!strcmp(argv[1], "launch-error"));
            test_launch_error_precedence(log);
        }
        goto cleanup;
    }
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
           !strcmp(programs[2].detail, live_registry->detail));
    assert(strstr(programs[2].detail, "Detected executable: /fixture/chrome"));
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
            .data.command = {.type = ARG_COMMAND_RUN, .data.program = "claude"}}, ARG_UNSUPPORTED);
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
    test_run_unavailable(log);
    test_run_rejection(log, CHANGED_GENERATION, "generation changed", ARG_UNAVAILABLE);
    test_run_rejection(log, FAILED_RESCAN, "scan collection failed", ARG_FAILED);
    test_run_rejection(log, STALE_RESCAN, "scan publication failed", ARG_FAILED);
    test_run_rejection(log, LAUNCH_REJECTED, "Process exec", ARG_FAILED);
    test_registry_recovery(log);
    test_run_lost_readiness(log);
    test_run_completion(log, LOST_PID);
    test_run_completion(log, FAILED);
    test_run_completion(log, EXITED);
    test_run_completion(log, FAST_EXIT);
    test_run_completion(log, GATE_FAILURE);
    test_launch_error_precedence(log);
    test_run_observations(log);
    test_lifecycle_integration(log);
    test_late_selected_stop(log);
    test_stop_all_target_failure(log);
    test_empty_monitor_recovery(log, 1);
    test_empty_monitor_recovery(log, 3);
    test_immediate_stop_rejection(log);
cleanup:
    arg_log_destroy(log);
    sem_destroy(&resume_poll);
    sem_destroy(&poll_waiting);
    sem_destroy(&resume_scan);
    sem_destroy(&scan_waiting);
    sem_destroy(&resume_apply);
    sem_destroy(&applying);
    puts("Controller worker and published state tests passed");
}
