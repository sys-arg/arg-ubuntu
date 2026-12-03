#define _POSIX_C_SOURCE 200809L

#include "controller.h"
#include "resource_controller.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef enum { WORK_START, WORK_APPLY, WORK_RECHECK, WORK_EXIT } WorkKind;

typedef struct {
    WorkKind kind;
    ArgPolicySelection selection;
} Work;

typedef struct {
    WorkKind kind;
    ArgResult status;
    ArgPolicyResult policy;
    char detail[384];
} Completion;

struct ArgController {
    ArgStateIo *state;
    int lock_fd;
    ArgActivityLog *log;
    ArgMonitor *monitor;
    ArgScopeSnapshot scopes;
    ArgTuiSnapshot view;
    ArgRequestId last_id;
    ArgPolicyResult policy;
    struct timespec retry_at;
    char weight_detail[384];
    char exit_detail[384];
    char fatal_detail[512];
    bool started;
    bool working;
    bool policy_pending;
    bool policy_blocks_exit;
    bool monitor_failed;

    /* Only the exchange is shared. Manager and policy objects live on the
     * worker; the published view, Monitor and log live on the main thread. */
    pthread_t worker;
    pthread_mutex_t mutex;
    pthread_cond_t wake;
    Work work;
    Completion completion;
    bool queued;
    bool completed;
    bool stopping;
};

static const ArgProgramView programs[] = {
    {.id = "codex", .group = ARG_GROUP_AGENT, .label = "Codex CLI",
     .detail = "Registry unavailable"},
    {.id = "claude", .group = ARG_GROUP_AGENT, .label = "Claude Code",
     .detail = "Registry unavailable"},
    {.id = "chrome", .group = ARG_GROUP_APP, .label = "Google Chrome",
     .detail = "Registry unavailable"},
    {.id = "vscode", .group = ARG_GROUP_APP, .label = "Visual Studio Code",
     .detail = "Registry unavailable"},
};

static void log_message(ArgController *controller, ArgLogLevel level, const char *detail)
{
    arg_log_append(controller->log, &(ArgLogEntry){
        .timestamp = time(NULL), .level = level, .message = detail,
    });
}

static ArgResult cgroup_status(ArgCgroupResult result)
{
    switch (result) {
    case ARG_CGROUP_OK: return ARG_OK;
    case ARG_CGROUP_RETRY: return ARG_BUSY;
    case ARG_CGROUP_MISSING:
    case ARG_CGROUP_INACTIVE: return ARG_UNAVAILABLE;
    case ARG_CGROUP_UNSUPPORTED: return ARG_UNSUPPORTED;
    default: return ARG_FAILED;
    }
}

static void format_cgroup_error(char *out, size_t size, const char *action,
                                const ArgCgroupError *error)
{
    if (error->system_errno)
        snprintf(out, size, "%s: %s (errno %d)", action, error->message,
                 error->system_errno);
    else
        snprintf(out, size, "%s: %s", action, error->message);
}

static void check_exit(ArgCgroupManager *manager, Completion *done)
{
    /* The parent cgroup's populated flag includes descendants. The current
     * product owns no lifecycle records, so even an owned populated slice
     * cannot authorize stopping any program. Check without changing Units. */
    ArgCgroupUnit parent;
    ArgCgroupError error;
    ArgCgroupResult status = arg_cgroup_observe(manager, "arg.slice", &parent, &error);
    if (status != ARG_CGROUP_OK) {
        done->status = cgroup_status(status);
        format_cgroup_error(done->detail, sizeof done->detail, "Cannot verify arg.slice",
                            &error);
        return;
    }
    if (!parent.owned || parent.delegate) {
        done->status = ARG_UNAVAILABLE;
        snprintf(done->detail, sizeof done->detail, "Cannot verify arg.slice ownership");
        return;
    }
    ArgCgroupSample sample;
    status = arg_cgroup_sample(manager, &parent, &sample, &error);
    if (status != ARG_CGROUP_OK) {
        done->status = cgroup_status(status);
        format_cgroup_error(done->detail, sizeof done->detail, "Cannot verify ARG occupancy",
                            &error);
        return;
    }
    if (sample.populated || sample.count) {
        done->status = ARG_UNAVAILABLE;
        snprintf(done->detail, sizeof done->detail,
                 "ARG hierarchy contains processes and lifecycle recovery is unavailable");
    }
    free(sample.pids);
}

static void *backend(void *context)
{
    ArgController *controller = context;
    ArgCgroupManager *manager = NULL;
    ArgResourceController *resource = NULL;

    pthread_mutex_lock(&controller->mutex);
    while (!controller->stopping) {
        if (!controller->queued) {
            pthread_cond_wait(&controller->wake, &controller->mutex);
            continue;
        }
        Work work = controller->work;
        controller->queued = false;
        pthread_mutex_unlock(&controller->mutex);

        Completion done = {.kind = work.kind};
        switch (work.kind) {
        case WORK_START: {
            char owner[32];
            /* State I/O permits one Controller per effective UID. */
            snprintf(owner, sizeof owner, "uid-%ju", (uintmax_t)geteuid());
            ArgCgroupError error;
            ArgCgroupResult status = arg_cgroup_open(owner, &manager, &error);
            if (status != ARG_CGROUP_OK) {
                done.status = cgroup_status(status);
                format_cgroup_error(done.detail, sizeof done.detail,
                                    "Cannot initialize Cgroup Manager", &error);
                break;
            }
            done.status = arg_resource_create(manager, controller->state, &resource);
            if (done.status != ARG_OK) {
                snprintf(done.detail, sizeof done.detail,
                         "Cannot open cgroup v2 or load the stored CPUWeight policy (result %d)",
                         done.status);
                break;
            }
            done.status = arg_resource_prepare(resource);
            break;
        }
        case WORK_APPLY:
            done.status = arg_resource_apply(resource, work.selection);
            break;
        case WORK_RECHECK:
            done.status = arg_resource_prepare(resource);
            break;
        case WORK_EXIT:
            check_exit(manager, &done);
            break;
        }
        if (resource && work.kind != WORK_EXIT)
            arg_resource_get(resource, &done.policy);

        pthread_mutex_lock(&controller->mutex);
        controller->completion = done;
        controller->completed = true;
    }
    pthread_mutex_unlock(&controller->mutex);

    arg_resource_destroy(resource);
    arg_cgroup_close(manager);
    return NULL;
}

static void queue_work(ArgController *controller, Work work)
{
    pthread_mutex_lock(&controller->mutex);
    controller->work = work;
    controller->queued = true;
    pthread_cond_signal(&controller->wake);
    pthread_mutex_unlock(&controller->mutex);
    controller->working = true;
}

static bool receive_completion(ArgController *controller, Completion *done)
{
    pthread_mutex_lock(&controller->mutex);
    bool completed = controller->completed;
    if (completed) {
        *done = controller->completion;
        controller->completed = false;
    }
    pthread_mutex_unlock(&controller->mutex);
    return completed;
}

static ArgStatusError policy_error(const ArgCgroupError *error)
{
    return (ArgStatusError){
        .result = cgroup_status(error->result),
        .detail = error->result != ARG_CGROUP_OK ? error->message : NULL,
    };
}

static ArgWeightSliceView slice_view(const ArgPolicySliceResult *slice, uint64_t desired,
                                     ArgPolicyVerification verification)
{
    ArgWeightSliceView view = {
        .applied_known = slice->known,
        .applied = slice->applied,
        .update_error = policy_error(&slice->update_error),
        .verify_error = policy_error(&slice->read_error),
        .rollback_error = policy_error(&slice->rollback_error),
    };
    if (slice->update_requested) {
        if (view.update_error.result != ARG_OK && view.update_error.result != ARG_BUSY)
            view.update = ARG_WEIGHT_UPDATE_FAILED;
        else if (slice->known && slice->applied == desired &&
                 (!slice->previous_known || slice->previous != slice->applied))
            view.update = ARG_WEIGHT_UPDATE_CHANGED;
        else
            view.update = ARG_WEIGHT_UPDATE_REQUESTED;
    } else if (slice->previous_known && slice->known && slice->previous == slice->applied) {
        view.update = ARG_WEIGHT_UPDATE_UNCHANGED;
    }
    if (slice->rollback_unavailable) {
        view.rollback_error = (ArgStatusError){ARG_UNAVAILABLE, "Previous cpu.weight unknown"};
    } else if (slice->rollback_requested) {
        if (slice->rollback_verified)
            view.rollback = ARG_WEIGHT_ROLLBACK_VERIFIED;
        else if (verification == ARG_POLICY_PENDING &&
                 (view.rollback_error.result == ARG_OK || view.rollback_error.result == ARG_BUSY))
            view.rollback = ARG_WEIGHT_ROLLBACK_PENDING;
        else
            view.rollback = ARG_WEIGHT_ROLLBACK_FAILED;
    }
    return view;
}

static bool policy_may_have_unobserved_write(const ArgPolicyResult *policy)
{
    /* The policy's settlement pass reports an outstanding weight write as
     * RETRY/EINPROGRESS, including a repair of the parent slice. A generic
     * preparation failure can also be a lost or malformed start reply. */
    ArgCgroupResult preparation = policy->preparation_error.result;
    return preparation == ARG_CGROUP_RETRY || preparation == ARG_CGROUP_IO ||
           preparation == ARG_CGROUP_BAD_DATA || policy->agent.update_requested ||
           policy->app.update_requested || policy->agent.rollback_requested ||
           policy->app.rollback_requested;
}

static void publish_policy(ArgController *controller, const Completion *done)
{
    static const ArgWeightMode modes[] = {
        [ARG_POLICY_BALANCED] = ARG_WEIGHT_BALANCED,
        [ARG_POLICY_TO_APP] = ARG_WEIGHT_TO_APP,
        [ARG_POLICY_TO_AGENT] = ARG_WEIGHT_TO_AGENT,
        [ARG_POLICY_CUSTOM] = ARG_WEIGHT_CUSTOM,
    };
    static const ArgWeightVerification states[] = {
        [ARG_POLICY_PENDING] = ARG_WEIGHT_PENDING,
        [ARG_POLICY_APPLIED] = ARG_WEIGHT_APPLIED,
        [ARG_POLICY_MISMATCH] = ARG_WEIGHT_MISMATCH,
    };
    ArgPolicyWeightView previous = controller->view.weight;
    controller->policy = done->policy;
    const ArgPolicyResult *policy = &controller->policy;
    controller->view.weight = (ArgPolicyWeightView){
        .desired_known = true,
        .desired_selection = {modes[policy->desired_selection.mode],
                              policy->desired_selection.agent_percent},
        .desired = policy->desired,
        .verification = states[policy->verification],
        .agent = slice_view(&policy->agent, policy->desired.agent, policy->verification),
        .app = slice_view(&policy->app, policy->desired.app, policy->verification),
    };
    arg_resource_log_result(policy, controller->log);
    controller->policy_pending = done->status == ARG_BUSY;
    controller->policy_blocks_exit = controller->policy_pending &&
                                     policy_may_have_unobserved_write(policy);
    if (controller->policy_pending && clock_gettime(CLOCK_MONOTONIC, &controller->retry_at) == 0)
        ++controller->retry_at.tv_sec;

    ArgRequestStatus *request = &controller->view.weight_request;
    if (request->state != ARG_REQUEST_PENDING)
        return;
    request->error = (ArgStatusError){0};
    if (controller->policy_blocks_exit) {
        request->error = policy_error(&policy->preparation_error);
        return;
    }
    if (done->status == ARG_OK && policy->verification == ARG_POLICY_APPLIED) {
        request->state = ARG_REQUEST_SUCCEEDED;
        return;
    }
    const ArgPolicyWeightView *view = &controller->view.weight;
    /* A storage failure returns the previous result. Only report a new
     * partial outcome when there is new evidence of a kernel-side failure. */
    bool new_observation = done->kind == WORK_RECHECK ||
                           previous.verification != view->verification ||
                           previous.desired_selection.mode != view->desired_selection.mode ||
                           previous.desired_selection.custom_agent_percent !=
                               view->desired_selection.custom_agent_percent ||
                           previous.agent.applied != view->agent.applied ||
                           previous.app.applied != view->app.applied ||
                           previous.agent.rollback != view->agent.rollback ||
                           previous.app.rollback != view->app.rollback;
    bool partial = view->agent.rollback == ARG_WEIGHT_ROLLBACK_FAILED ||
                   view->app.rollback == ARG_WEIGHT_ROLLBACK_FAILED ||
                   (policy->verification == ARG_POLICY_MISMATCH &&
                    (view->agent.update == ARG_WEIGHT_UPDATE_CHANGED ||
                     view->app.update == ARG_WEIGHT_UPDATE_CHANGED));
    request->state = new_observation && partial ? ARG_REQUEST_PARTIAL : ARG_REQUEST_FAILED;
    if (policy->preparation_error.result != ARG_CGROUP_OK) {
        format_cgroup_error(controller->weight_detail, sizeof controller->weight_detail,
                            "CPUWeight preparation", &policy->preparation_error);
    } else if (controller->policy_pending) {
        const ArgCgroupError *read_error = policy->agent.read_error.result != ARG_CGROUP_OK ?
                                          &policy->agent.read_error : &policy->app.read_error;
        format_cgroup_error(controller->weight_detail, sizeof controller->weight_detail,
                            "Cannot verify CPUWeight", read_error);
    } else {
        snprintf(controller->weight_detail, sizeof controller->weight_detail,
                 "CPUWeight request failed. See policy diagnostics and Activity Log.");
    }
    request->error = (ArgStatusError){
        done->status == ARG_BUSY || done->status == ARG_OK ? ARG_FAILED : done->status,
        controller->weight_detail,
    };
    log_message(controller, ARG_LOG_WARNING, controller->weight_detail);
}

static void publish_exit(ArgController *controller, const Completion *done)
{
    ArgExitView *exit = &controller->view.exit;
    if (done->status == ARG_OK) {
        exit->request.state = ARG_REQUEST_SUCCEEDED;
        exit->all_programs_stopped = true;
        exit->may_close_tui = true;
    } else {
        exit->request.state = ARG_REQUEST_FAILED;
        snprintf(controller->exit_detail, sizeof controller->exit_detail, "%s", done->detail);
        exit->request.error = (ArgStatusError){done->status, controller->exit_detail};
        log_message(controller, ARG_LOG_WARNING, controller->exit_detail);
        /* Exit was accepted between policy attempts with no evidence of a
         * pending mutation. A failed read-only check still permits process
         * cleanup through the TUI's error return. */
        if (controller->policy_pending)
            snprintf(controller->fatal_detail, sizeof controller->fatal_detail,
                     "Stop All verification failed. %s", controller->exit_detail);
    }
}

static void sample_monitor(ArgController *controller)
{
    ArgResult result = arg_monitor_sample(controller->monitor, &controller->scopes);
    if (result == ARG_BUSY)
        return;
    if (result == ARG_OK) {
        arg_monitor_get(controller->monitor, ARG_GROUP_AGENT, &controller->view.agent_metrics);
        arg_monitor_get(controller->monitor, ARG_GROUP_APP, &controller->view.app_metrics);
        controller->monitor_failed = false;
        ++controller->view.revision;
        return;
    }
    if (!controller->monitor_failed) {
        ArgGroupMetrics unavailable = {
            .cpu_percent.state = ARG_METRIC_UNAVAILABLE,
            .cpu_share.state = ARG_METRIC_UNAVAILABLE,
            .memory_mib.state = ARG_METRIC_UNAVAILABLE,
        };
        controller->view.agent_metrics = unavailable;
        controller->view.app_metrics = unavailable;
        controller->monitor_failed = true;
        ++controller->view.revision;
        log_message(controller, ARG_LOG_WARNING, "Monitor sample unavailable");
    }
}

static bool retry_due(const ArgController *controller)
{
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC, &now) == 0 &&
           (now.tv_sec > controller->retry_at.tv_sec ||
            (now.tv_sec == controller->retry_at.tv_sec &&
             now.tv_nsec >= controller->retry_at.tv_nsec));
}

static ArgResult pump(void *context)
{
    ArgController *controller = context;
    if (!controller->started) {
        controller->started = true;
        queue_work(controller, (Work){.kind = WORK_START});
        return ARG_OK;
    }
    if (controller->fatal_detail[0])
        return ARG_FAILED;

    Completion done;
    bool completed = controller->working && receive_completion(controller, &done);
    if (completed) {
        controller->working = false;
        if (done.kind == WORK_START && done.detail[0]) {
            snprintf(controller->fatal_detail, sizeof controller->fatal_detail, "%s", done.detail);
            log_message(controller, ARG_LOG_ERROR, controller->fatal_detail);
            return ARG_FAILED;
        }
        if (done.kind == WORK_EXIT)
            publish_exit(controller, &done);
        else
            publish_policy(controller, &done);
        ++controller->view.revision;
    }
    if (controller->fatal_detail[0])
        return ARG_FAILED;
    if (controller->view.exit.may_close_tui)
        return ARG_OK;
    sample_monitor(controller);
    if (!controller->working && controller->policy_pending && retry_due(controller))
        queue_work(controller, (Work){.kind = WORK_RECHECK});
    return ARG_OK;
}

static const ArgTuiSnapshot *get_snapshot(const void *context)
{
    const ArgController *controller = context;
    return &controller->view;
}

static bool valid_install_target(ArgInstallTarget target)
{
    switch (target.kind) {
    case ARG_INSTALL_TARGET_PROGRAM: return target.data.program && *target.data.program;
    case ARG_INSTALL_TARGET_DEPENDENCY: return target.data.dependency == ARG_DEPENDENCY_XTERM;
    }
    return false;
}

static ArgResult policy_selection(const ArgControllerRequest *request,
                                  ArgPolicySelection *selection)
{
    if (request->kind == ARG_CTL_COMMAND)
        return arg_policy_from_weights(request->data.command.data.weights, selection);
    static const ArgPolicyMode modes[] = {
        [ARG_WEIGHT_BALANCED] = ARG_POLICY_BALANCED,
        [ARG_WEIGHT_TO_APP] = ARG_POLICY_TO_APP,
        [ARG_WEIGHT_TO_AGENT] = ARG_POLICY_TO_AGENT,
        [ARG_WEIGHT_CUSTOM] = ARG_POLICY_CUSTOM,
    };
    ArgWeightSelection weight = request->data.weight;
    if ((unsigned)weight.mode >= sizeof modes / sizeof *modes)
        return ARG_INVALID;
    *selection = (ArgPolicySelection){modes[weight.mode], weight.custom_agent_percent};
    ArgWeights ignored;
    return arg_policy_weights(*selection, &ignored);
}

static ArgResult submit(void *context, const ArgControllerRequest *request, ArgRequestId *out_id)
{
    ArgController *controller = context;
    if (!request || !out_id)
        return ARG_INVALID;
    if (controller->fatal_detail[0])
        return ARG_UNAVAILABLE;

    Work work = {.kind = WORK_APPLY};
    switch (request->kind) {
    case ARG_CTL_COMMAND:
        switch (request->data.command.type) {
        case ARG_COMMAND_RUN:
            return request->data.command.data.program && *request->data.command.data.program ?
                   ARG_UNSUPPORTED : ARG_INVALID;
        case ARG_COMMAND_STOP:
        case ARG_COMMAND_EXIT:
            return ARG_UNSUPPORTED;
        case ARG_COMMAND_APPLY_WEIGHTS:
            break;
        default:
            return ARG_INVALID;
        }
        /* Legacy raw weights share the same policy path as explicit selections. */
        /* fall through */
    case ARG_CTL_APPLY_WEIGHT:
        if (policy_selection(request, &work.selection) != ARG_OK)
            return ARG_INVALID;
        break;
    case ARG_CTL_EXIT:
        if (request->data.exit == ARG_EXIT_KEEP_PROGRAMS)
            return ARG_UNSUPPORTED;
        if (request->data.exit != ARG_EXIT_STOP_ALL)
            return ARG_INVALID;
        if (controller->view.instance_count)
            return ARG_UNAVAILABLE;
        work.kind = WORK_EXIT;
        break;
    case ARG_CTL_INSTALL_ONE:
        return valid_install_target(request->data.install.target) &&
               (!request->data.install.run_after_ready ||
                request->data.install.target.kind == ARG_INSTALL_TARGET_PROGRAM) ?
               ARG_UNSUPPORTED : ARG_INVALID;
    case ARG_CTL_INSTALL_SELECTION:
        return request->data.selection.targets && request->data.selection.count ?
               ARG_UNSUPPORTED : ARG_INVALID;
    case ARG_CTL_RETRY_SETUP:
        return request->data.retry_id ? ARG_UNSUPPORTED : ARG_INVALID;
    case ARG_CTL_INSTALL_ALL:
    case ARG_CTL_CONTINUE_SETUP:
        return ARG_UNSUPPORTED;
    default:
        return ARG_INVALID;
    }

    if (!controller->started || controller->working || controller->policy_blocks_exit ||
        (work.kind == WORK_APPLY && controller->policy_pending) ||
        controller->view.exit.may_close_tui)
        return ARG_BUSY;
    if (controller->last_id == UINT64_MAX)
        return ARG_FAILED;

    ArgRequestStatus accepted = {.id = ++controller->last_id, .state = ARG_REQUEST_PENDING};
    if (work.kind == WORK_EXIT)
        controller->view.exit = (ArgExitView){.mode = ARG_EXIT_STOP_ALL, .request = accepted};
    else
        controller->view.weight_request = accepted;
    ++controller->view.revision;
    *out_id = accepted.id;
    queue_work(controller, work);
    return ARG_OK;
}

static ArgResult respond_install(void *context, const ArgInstallResponse *response)
{
    (void)context;
    if (!response || !response->install_id || !response->approval_id ||
        (response->decision != ARG_APPROVAL_ACCEPT && response->decision != ARG_APPROVAL_DECLINE))
        return ARG_INVALID;
    return ARG_UNAVAILABLE;
}

static ArgResult ack_terminal(void *context, ArgTerminalHandoffId id, ArgTerminalAck ack)
{
    (void)context;
    return !id || ack < ARG_TTY_RELEASED || ack > ARG_TTY_RESTORE_FAILED ?
           ARG_INVALID : ARG_UNAVAILABLE;
}

static void release(ArgController *controller)
{
    arg_monitor_destroy(controller->monitor);
    arg_state_io_close(controller->state);
    if (controller->lock_fd >= 0)
        close(controller->lock_fd);
    free(controller);
}

ArgResult arg_controller_create(ArgActivityLog *log, ArgController **out,
                                char *error, size_t error_size)
{
    if (!log || !out || !error || !error_size)
        return ARG_INVALID;
    *out = NULL;
    if (geteuid() == 0 || getuid() != geteuid()) {
        snprintf(error, error_size, "ARG requires an ordinary user session");
        return ARG_UNAVAILABLE;
    }
    ArgController *controller = calloc(1, sizeof *controller);
    if (!controller) {
        snprintf(error, error_size, "Cannot allocate Controller");
        return ARG_FAILED;
    }
    controller->lock_fd = -1;
    controller->log = log;
    controller->view = (ArgTuiSnapshot){
        .revision = 1, .programs = programs, .program_count = sizeof programs / sizeof *programs,
    };

    errno = 0;
    ArgResult result = arg_state_io_open(&controller->state);
    if (result != ARG_OK) {
        snprintf(error, error_size, "Cannot initialize State I/O (result %d, errno %d)",
                 result, errno);
        goto fail;
    }
    errno = 0;
    result = arg_state_lock(controller->state, &controller->lock_fd);
    if (result != ARG_OK) {
        if (result == ARG_BUSY)
            snprintf(error, error_size, "Controller lock is already held by another ARG session");
        else
            snprintf(error, error_size, "Cannot acquire Controller lock (result %d, errno %d)",
                     result, errno);
        goto fail;
    }
    result = ARG_FAILED;
    controller->monitor = arg_monitor_create();
    if (!controller->monitor) {
        snprintf(error, error_size, "Cannot initialize Monitor");
        goto fail;
    }
    arg_monitor_get(controller->monitor, ARG_GROUP_AGENT, &controller->view.agent_metrics);
    arg_monitor_get(controller->monitor, ARG_GROUP_APP, &controller->view.app_metrics);
    int status = pthread_mutex_init(&controller->mutex, NULL);
    if (status == 0) {
        status = pthread_cond_init(&controller->wake, NULL);
        if (status == 0) {
            status = pthread_create(&controller->worker, NULL, backend, controller);
            if (status == 0) {
                log_message(controller, ARG_LOG_INFO,
                            "Registry, program execution and automatic installation are unavailable");
                *out = controller;
                return ARG_OK;
            }
            pthread_cond_destroy(&controller->wake);
        }
        pthread_mutex_destroy(&controller->mutex);
    }
    snprintf(error, error_size, "Cannot start Controller worker (%s)", strerror(status));
fail:
    release(controller);
    return result;
}

ArgTuiController arg_controller_tui(ArgController *controller)
{
    return (ArgTuiController){
        .context = controller, .submit = submit, .respond_install = respond_install,
        .ack_terminal = ack_terminal, .pump = pump, .get_snapshot = get_snapshot,
    };
}

const char *arg_controller_error(const ArgController *controller)
{
    return controller->fatal_detail[0] ? controller->fatal_detail : NULL;
}

void arg_controller_destroy(ArgController *controller)
{
    if (!controller)
        return;
    pthread_mutex_lock(&controller->mutex);
    controller->stopping = true;
    pthread_cond_signal(&controller->wake);
    pthread_mutex_unlock(&controller->mutex);
    pthread_join(controller->worker, NULL);
    pthread_cond_destroy(&controller->wake);
    pthread_mutex_destroy(&controller->mutex);
    release(controller);
}
