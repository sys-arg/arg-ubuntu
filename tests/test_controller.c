#define _POSIX_C_SOURCE 200809L

#include "controller.h"
#include "resource_controller.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct ArgCgroupManager { int marker; };
struct ArgStateIo { int marker; };
struct ArgResourceController { ArgPolicyResult result; };

static ArgCgroupManager manager;
static ArgStateIo state;
static ArgResourceController resource;
static pthread_t main_thread, owner_thread;
static sem_t applying, resume_apply;
static int lock_fd;
static bool lock_busy, occupied, query_fails, monitor_fails;
static bool foreign_slice;
static bool missing_slice, confirmed_absence;
static bool policy_read_fails;
static unsigned prepares;

ArgResult __wrap_arg_state_io_open(ArgStateIo **out)
{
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
    assert(io == &state);
}

static void assert_owner(void)
{
    assert(pthread_equal(owner_thread, pthread_self()));
    assert(!pthread_equal(main_thread, pthread_self()));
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

static void test_exit_with_foreign_slice(ArgActivityLog *log)
{
    foreign_slice = true;
    ArgController *controller = NULL;
    char error[512];
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view;
    do {
        view = advance(&tui);
        pause_poll();
    } while (!view->weight.desired_known);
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
    const ArgTuiSnapshot *view;
    do {
        view = advance(&tui);
        pause_poll();
    } while (!view->weight.desired_known);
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
    ArgActivityLog *log = arg_log_create();
    assert(log);
    ArgController *controller = NULL;
    char error[512];
    lock_busy = true;
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_BUSY);
    assert(!controller && strstr(error, "already held"));
    lock_busy = false;
    assert(arg_controller_create(log, &controller, error, sizeof error) == ARG_OK);
    ArgTuiController tui = arg_controller_tui(controller);
    const ArgTuiSnapshot *view = tui.get_snapshot(tui.context);
    assert(view->setup.phase == ARG_SETUP_INACTIVE && view->program_count == 4);
    for (size_t i = 0; i < view->program_count; ++i) {
        assert(view->programs[i].presence == ARG_PROGRAM_PRESENCE_UNKNOWN);
        assert(view->programs[i].executable == ARG_CHECK_UNKNOWN);
        assert(view->programs[i].runtime == ARG_CHECK_UNKNOWN);
    }
    assert(view->agent_metrics.cpu_percent.state == ARG_METRIC_UNAVAILABLE);
    assert(view->app_metrics.memory_mib.state == ARG_METRIC_UNAVAILABLE);
    assert(!view->weight.desired_known);

    do {
        view = advance(&tui);
        pause_poll();
    } while (!view->weight.desired_known);
    assert(view->weight.verification == ARG_WEIGHT_APPLIED);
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
    test_exit_with_foreign_slice(log);
    test_exit_after_policy_read_failure(log);
    arg_log_destroy(log);
    sem_destroy(&resume_apply);
    sem_destroy(&applying);
    puts("Controller worker and published state tests passed");
}
