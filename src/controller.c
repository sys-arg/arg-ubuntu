#define _POSIX_C_SOURCE 200809L

#include "controller.h"
#include "app_scope.h"
#include "application_registry.h"
#include "lifecycle_manager_internal.h"
#include "lifecycle_process_adapter.h"
#include "resource_controller.h"
#include "cgroup_manager_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum {
    WORK_START, WORK_SCAN, WORK_RUN, WORK_POLL, WORK_APPLY, WORK_RECHECK, WORK_STOP, WORK_EXIT
} WorkKind;

enum {
    PROCESS_POLL_MS = 200, BACKGROUND_GAP_MS = 100, REGISTRY_RETRY_MS = 1000,
    /* #17 uses five seconds of monotonic time after starting the launch. */
    RUN_CONFIRM_MS = 5000
};

static const ArgProgramView program_catalog[] = {
    {.id = "codex", .group = ARG_GROUP_AGENT, .label = "Codex CLI"},
    {.id = "claude", .group = ARG_GROUP_AGENT, .label = "Claude Code"},
    {.id = "chrome", .group = ARG_GROUP_APP, .label = "Google Chrome"},
    {.id = "vscode", .group = ARG_GROUP_APP, .label = "Visual Studio Code"},
};
enum { PROGRAM_COUNT = sizeof program_catalog / sizeof *program_catalog };

static const ArgProgramId xterm_users[] = {"codex", "claude"};

typedef struct {
    ArgProgramPresence presence;
    ArgCheckState executable;
    ArgCheckState runtime;
    ArgProgramIssue issue;
    char detail[PATH_MAX + 1024];
} RegistryProgram;

/* Value-only data. The worker owns the Registry and everything it lends. */
typedef struct {
    ArgRegistryStatus status;
    RegistryProgram programs[PROGRAM_COUNT];
    ArgProgramPresence xterm_presence;
    char xterm_detail[384];
    char error[384];
} RegistrySnapshot;

typedef struct {
    WorkKind kind;
    ArgPolicySelection selection;
    size_t program;
    uint64_t generation;
    ArgRequestId request_id;
    ArgInstanceId instance;
} Work;

typedef struct ProcessRecord {
    struct ProcessRecord *next;
    ArgInstanceId id;
    size_t program;
    uint64_t registry_generation;
    dev_t native_device;
    ino_t native_inode;
    char app_error[192];
} ProcessRecord;

typedef struct {
    ArgCgroupManager *cgroup;
    ArgProcessManager *process;
    ArgLifecycleManager *life;
    ProcessRecord *records;
    ArgRequestId stop_id, exit_id;
    ArgInstanceId stop_target;
    bool exit_cleanup_started;
} Programs;

typedef struct {
    char detail[384];
    char cgroup[ARG_CGROUP_PATH_MAX];
    char launch_detail[384];
    ArgResult launch_result;
    bool observed;
    bool escaped;
} ProcessText;

/* Ownership moves from the worker to the main thread with the completion. */
typedef struct {
    ArgInstanceView *instances;
    ArgScope *scopes;
    ProcessText *text;
    size_t count;
} ProcessSnapshot;

typedef struct {
    ArgRequestId id;
    ArgRequestState state;
    ArgResult result;
    bool sent;
    char detail[384];
} StopOutcome;

typedef struct {
    WorkKind kind;
    ArgResult status;
    ArgPolicyResult policy;
    RegistrySnapshot registry;
    ProcessSnapshot processes;
    ArgRequestId request_id;
    ArgInstanceId instance_id;
    struct timespec process_at;
    ArgResult run_status;
    ArgResult observation_status;
    ArgResult process_startup;
    bool registry_updated;
    bool policy_updated;
    bool poll_needed;
    bool exit_cleanup_started;
    StopOutcome stop, exit;
    char *exit_report; /* Owned by this completion until publication. */
    char detail[384];
    char process_startup_detail[192];
} Completion;

struct ArgController {
    ArgStateIo *state;
    int lock_fd;
    ArgActivityLog *log;
    ArgMonitor *monitor;
    RegistrySnapshot registry;
    ArgProgramView programs[PROGRAM_COUNT];
    ArgSetupTargetView xterm;
    ProcessSnapshot processes;
    ArgScopeSnapshot scopes;
    ArgTuiSnapshot view;
    ArgRequestId last_id;
    ArgInstanceId run_instance;
    ArgPolicyResult policy;
    struct timespec retry_at;
    struct timespec poll_at;
    struct timespec background_at;
    struct timespec run_deadline;
    struct timespec registry_retry_at;
    uint64_t last_registry_generation;
    char weight_detail[384];
    char run_detail[384];
    char stop_detail[384];
    char exit_detail[384];
    char *exit_report;
    char fatal_detail[512];
    bool started;
    bool working;
    bool policy_pending;
    bool policy_blocks_exit;
    bool monitor_failed;
    bool process_available;
    bool exit_cleanup_started;
    bool poll_needed;
    bool process_snapshot_failed;

    /* The backend owns its managers and Registry. The main thread owns the
     * published view, Monitor and log. Only the exchange is shared. */
    pthread_t worker;
    pthread_mutex_t mutex;
    pthread_cond_t wake;
    Work work;
    Completion completion;
    bool queued;
    bool completed;
    bool stopping;
    bool shutdown_busy;
    bool shutdown_done;
};

static void log_message(ArgController *controller, ArgLogLevel level, const char *detail)
{
    arg_log_append(controller->log, &(ArgLogEntry){
        .timestamp = time(NULL), .level = level, .message = detail,
    });
}

static struct timespec monotonic_now(void)
{
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC, &now) == 0 ? now : (struct timespec){0};
}

static bool clock_known(struct timespec time)
{
    return time.tv_sec != 0 || time.tv_nsec != 0;
}

static struct timespec add_ms(struct timespec time, long milliseconds)
{
    if (!clock_known(time))
        return time;
    time.tv_sec += milliseconds / 1000;
    time.tv_nsec += (milliseconds % 1000) * 1000000L;
    if (time.tv_nsec >= 1000000000L) {
        ++time.tv_sec;
        time.tv_nsec -= 1000000000L;
    }
    return time;
}

static bool deadline_due(struct timespec now, struct timespec deadline)
{
    return now.tv_sec > deadline.tv_sec ||
           (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec);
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
    /* The parent flag includes descendants, including scopes from an earlier
     * Controller session. Leave any such processes untouched. */
    ArgCgroupUnit parent;
    ArgCgroupError error;
    ArgCgroupResult status = arg_cgroup_observe(manager, "arg.slice", &parent, &error);
    if (status == ARG_CGROUP_MISSING) {
        status = arg_cgroup_confirm_absence(manager, &error);
        if (status == ARG_CGROUP_OK)
            return;
    }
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

static void copy_registry_program(const ArgRegistry *registry, ArgProgramId id,
                                  RegistryProgram *program)
{
    ArgProgramView current;
    const char *detail;
    if (arg_registry_current_view(registry, id, &current) != ARG_OK) {
        program->issue = ARG_PROGRAM_ISSUE_DISCOVERY_FAILED;
        detail = "Registry could not read the current program result";
    } else {
        program->presence = current.presence;
        program->executable = current.executable;
        program->runtime = current.runtime;
        program->issue = current.issue;
        detail = current.detail;
        if (program->presence == ARG_PROGRAM_PRESENT && program->executable == ARG_CHECK_PASSED &&
            program->runtime == ARG_CHECK_PASSED) {
            const char *path = NULL;
            if (arg_registry_ready_path(registry, id, &path) != ARG_OK || !path || path[0] != '/') {
                program->executable = ARG_CHECK_UNKNOWN;
                program->issue = ARG_PROGRAM_ISSUE_DISCOVERY_FAILED;
                detail = "Registry could not confirm the current executable path";
            }
        }
    }
    if (detail)
        snprintf(program->detail, sizeof program->detail, "%s", detail);
}

static void copy_registry_xterm(const ArgRegistry *registry, RegistrySnapshot *snapshot)
{
    /* Both Agent entries report the same xterm observation. */
    const ArgRegistryDependency *dependencies;
    size_t count;
    if (arg_registry_dependencies(registry, xterm_users[0], &dependencies, &count) == ARG_OK) {
        for (size_t i = 0; i < count; ++i) {
            const ArgRegistryDependency *dependency = &dependencies[i];
            if (dependency->id != ARG_REGISTRY_XTERM)
                continue;
            snapshot->xterm_presence = dependency->presence;
            const char *detail = arg_registry_reason_text(dependency->reason);
            snprintf(snapshot->xterm_detail, sizeof snapshot->xterm_detail, "%s", detail);
            return;
        }
    }
    snprintf(snapshot->xterm_detail, sizeof snapshot->xterm_detail,
             "Registry could not read the current xterm result");
}

static bool registry_is_current(ArgRegistryStatus status)
{
    return status.state == ARG_REGISTRY_CURRENT && status.result == ARG_OK &&
           status.generation != 0 && status.generation == status.attempt;
}

static void scan_registry(ArgRegistry **owner, const ArgStateIo *state,
                          uint64_t after_generation, RegistrySnapshot *snapshot)
{
    const char *stage = "initialization";
    ArgResult result = *owner ? ARG_OK : arg_registry_create(owner);
    if (result == ARG_OK) {
        ArgRegistryScan *scan = NULL;
        stage = "scan start";
        result = arg_registry_begin(*owner, &scan);
        if (result == ARG_OK) {
            result = arg_registry_collect(scan, state);
            /* Always return a begun scan to its owner, even if collect failed. */
            ArgResult published = arg_registry_publish(*owner, &scan);
            stage = result == ARG_OK ? "scan publication" : "scan collection";
            if (result == ARG_OK)
                result = published;
        }
        snapshot->status = arg_registry_status(*owner);
        if (result == ARG_OK && registry_is_current(snapshot->status)) {
            if (snapshot->status.generation <= after_generation) {
                snapshot->status.state = ARG_REGISTRY_FAILED;
                snapshot->status.result = ARG_UNAVAILABLE;
                snprintf(snapshot->error, sizeof snapshot->error,
                         "Registry did not publish a new generation");
                return;
            }
            for (size_t i = 0; i < PROGRAM_COUNT; ++i)
                copy_registry_program(*owner, program_catalog[i].id, &snapshot->programs[i]);
            copy_registry_xterm(*owner, snapshot);
            return;
        }
    } else {
        snapshot->status.reason = ARG_REGISTRY_RESOURCES;
    }
    snapshot->status.state = ARG_REGISTRY_FAILED;
    snapshot->status.result = result == ARG_OK ? ARG_FAILED : result;
    const char *reason = arg_registry_reason_text(snapshot->status.reason);
    snprintf(snapshot->error, sizeof snapshot->error, "Registry %s failed (result %d): %s",
             stage, snapshot->status.result,
             *reason ? reason : "Registry could not provide a current result");
}

static bool ready_program(const RegistryProgram *program)
{
    return program->presence == ARG_PROGRAM_PRESENT && program->executable == ARG_CHECK_PASSED &&
           program->runtime == ARG_CHECK_PASSED;
}

static void process_error(char *detail, size_t size, ArgResult result, unsigned launch_stage,
                          int system_errno, const ArgCgroupError *error)
{
    static const char *const stages[] = {
        [ARG_LAUNCH_NONE] = "status", [ARG_LAUNCH_REGISTRY] = "Registry",
        [ARG_LAUNCH_POLICY] = "CPUWeight", [ARG_LAUNCH_SESSION] = "session",
        [ARG_LAUNCH_FORK] = "fork", [ARG_LAUNCH_SETSID] = "setsid",
        [ARG_LAUNCH_IO] = "launch I/O", [ARG_LAUNCH_EXEC] = "exec",
        [ARG_LAUNCH_SCOPE] = "scope", [ARG_LAUNCH_IDENTITY] = "process identity",
        [ARG_LAUNCH_CHILD] = "direct child",
    };
    const char *stage = launch_stage < sizeof stages / sizeof *stages ?
                        stages[launch_stage] : "status";
    const char *message = error && error->result != ARG_CGROUP_OK ? error->message : "";
    if (!system_errno && error)
        system_errno = error->system_errno;
    if (system_errno)
        snprintf(detail, size, "Process %s (result %d, errno %d)%s%s", stage,
                 result, system_errno, *message ? ": " : "", message);
    else
        snprintf(detail, size, "Process %s (result %d)%s%s", stage,
                 result, *message ? ": " : "", message);
}

static void free_process_snapshot(ProcessSnapshot *snapshot)
{
    free(snapshot->instances);
    free(snapshot->scopes);
    free(snapshot->text);
    *snapshot = (ProcessSnapshot){0};
}

static bool same_instance(ArgInstanceId a, ArgInstanceId b)
{
    return a.words[0] == b.words[0] && a.words[1] == b.words[1];
}

static ArgResult read_app_target(void *context, ArgInstanceId id, ArgAppScopeTarget *out)
{
    Programs *programs = context;
    ArgProcessInfo info;
    ArgResult status = arg_process_find(programs->process, id, &info);
    if (status != ARG_OK)
        return status;
    const ProcessRecord *record = programs->records;
    while (record && !same_instance(record->id, id))
        record = record->next;
    if (!record || !record->native_inode || record->registry_generation != info.registry_generation ||
        !info.scope_confirmed || (!info.scope_escaped && !info.main_pid_confirmed))
        return ARG_UNAVAILABLE;
    *out = (ArgAppScopeTarget){
        .id = info.id, .group = info.group, .state = info.state,
        .pid = info.scope_escaped ? info.escaped_pid : info.main_pid,
        .start_time = info.scope_escaped ? info.escaped_start_time : info.main_start_time,
        .native_device = record->native_device, .native_inode = record->native_inode,
        .scope_generation = info.scope_generation, .scope = info.scope,
    };
    memcpy(out->program, info.program, sizeof out->program);
    out->direct_child_unreaped = !info.child_reaped && out->pid == info.child_pid;
    return ARG_OK;
}

static ArgResult poll_launches(void *context)
{
    Programs *programs = context;
    ArgResult status = arg_process_poll(programs->process);
    if (status != ARG_OK)
        return status;
    const ArgAppScopeTracker tracker = {programs, read_app_target};
    bool reobserve = false;
    for (ProcessRecord *record = programs->records; record; record = record->next) {
        ArgProcessInfo info;
        if (arg_process_find(programs->process, record->id, &info) != ARG_OK)
            continue;
        record->app_error[0] = '\0';
        if (info.group != ARG_GROUP_APP || !info.scope_escaped)
            continue;
        ArgAppScopeReport report = {0};
        ArgResult repaired = arg_app_scope_reconcile(programs->cgroup, &tracker, record->id, &report);
        /* Observe through #17 after every possible write or verified re-entry.
         * A failed repair for one record never changes the source poll result. */
        reobserve |= report.may_have_sent || report.membership_verified;
        if (repaired != ARG_OK || !report.membership_verified) {
            const ArgCgroupError *error = report.error.result != ARG_CGROUP_OK ?
                                          &report.error : &report.mutation_error;
            int number = report.system_errno ? report.system_errno : error->system_errno;
            snprintf(record->app_error, sizeof record->app_error,
                     "App Scope reentry (result %d, stage %d, errno %d)%s%.110s",
                     repaired, report.stage, number, error->message[0] ? ": " : "", error->message);
        }
    }
    return reobserve ? arg_process_poll(programs->process) : ARG_OK;
}

static size_t count_launches(const void *context)
{
    return arg_process_count(((const Programs *)context)->process);
}

static ArgResult read_launch(const void *context, size_t index, ArgLifecycleObservation *out)
{
    return arg_lifecycle_process_read(((const Programs *)context)->process, index, out);
}

static void lifecycle_error(char *detail, size_t size, ArgResult result,
                            ArgLifecycleStage observation_stage, int system_errno,
                            const ArgCgroupError *error)
{
    static const char *const stages[] = {
        [ARG_LIFECYCLE_NONE] = "status", [ARG_LIFECYCLE_TRACKER] = "tracker",
        [ARG_LIFECYCLE_PID] = "PID", [ARG_LIFECYCLE_SCOPE] = "scope",
        [ARG_LIFECYCLE_STOP] = "Stop", [ARG_LIFECYCLE_CLEANUP] = "cleanup",
    };
    const char *stage = (unsigned)observation_stage < sizeof stages / sizeof *stages ?
                        stages[observation_stage] : "status";
    int number = system_errno ? system_errno : error->system_errno;
    snprintf(detail, size, "Lifecycle %s (result %d, errno %d)%s%s", stage, result,
             number, error->message[0] ? ": " : "", error->message);
}

static void launch_failure(ProcessText *text, const ArgProcessInfo *process,
                           const ArgLifecycleInfo *life)
{
    /* Lifecycle preserves the first launch failure across later observations.
     * A fresh Process failure can be visible before the first Lifecycle poll. */
    if (life && life->launch_result != ARG_OK) {
        text->launch_result = life->launch_result;
        process_error(text->launch_detail, sizeof text->launch_detail,
                      life->launch_result, life->launch_stage, life->launch_errno, NULL);
    } else if (process->state == ARG_INSTANCE_FAILED) {
        text->launch_result = process->result == ARG_OK ? ARG_UNAVAILABLE : process->result;
        process_error(text->launch_detail, sizeof text->launch_detail,
                      text->launch_result, process->stage, process->system_errno, NULL);
    }
}

static void observe_process(const Programs *programs, const ProcessRecord *record,
                            ArgInstanceView *view, ProcessText *text, bool *poll_needed)
{
    const ArgProgramView *program = &program_catalog[record->program];
    *view = (ArgInstanceView){.id = record->id, .program = program->id, .group = program->group};
    ArgProcessInfo process;
    ArgLifecycleInfo life;
    ArgResult status = arg_process_find(programs->process, record->id, &process);
    if (status == ARG_OK && (process.group != program->group ||
        strncmp(process.program, program->id, sizeof process.program) != 0 ||
        process.registry_generation != record->registry_generation))
        status = ARG_FAILED;
    if (status != ARG_OK) {
        view->error.result = status;
        snprintf(text->detail, sizeof text->detail, "Cannot read Process Manager state (result %d)", status);
    } else if (arg_lifecycle_find(programs->life, record->id, &life) != ARG_OK) {
        /* An accepted launch may be visible before its first lifecycle poll. */
        launch_failure(text, &process, NULL);
        view->state = process.state == ARG_INSTANCE_STARTING ? ARG_INSTANCE_STARTING : ARG_INSTANCE_UNKNOWN;
        view->error.result = process.result == ARG_OK ? ARG_UNAVAILABLE : process.result;
        if (text->launch_result != ARG_OK)
            snprintf(text->detail, sizeof text->detail, "%s", text->launch_detail);
        else if (view->state != ARG_INSTANCE_STARTING)
            snprintf(text->detail, sizeof text->detail, "Lifecycle observation unavailable (result %d)",
                     view->error.result);
    } else {
        launch_failure(text, &process, &life);
        text->observed = true;
        text->escaped = process.scope_escaped;
        /* The adapter supplies Process Manager's explicit lifetime evidence.
         * Lifecycle validates it with the original Unit, scope and profile. */
        view->termination_confirmed = life.termination_confirmed;
        view->stop_available = life.stop_available && !life.stop_pending &&
                               !life.termination_confirmed && !text->escaped;
        view->main_pid_confirmed = life.main_pid_confirmed && process.main_pid_confirmed &&
                                   life.owned_and_populated && process.owned_and_populated &&
                                   life.scope_generation && life.scope_generation == process.scope_generation &&
                                   life.main_pid > 0 && life.main_pid == process.main_pid &&
                                   life.main_start_time && life.main_start_time == process.main_start_time &&
                                   !text->escaped && !view->termination_confirmed;
        view->main_pid = view->main_pid_confirmed ? life.main_pid : 0;
        view->state = life.state;
        view->error.result = life.result;
        if (text->escaped && !view->termination_confirmed) {
            view->state = ARG_INSTANCE_UNKNOWN;
            view->error.result = process.result == ARG_OK ? ARG_UNAVAILABLE : process.result;
            char detail[192];
            process_error(detail, sizeof detail, process.result, process.stage,
                          process.system_errno, &process.cgroup_error);
            snprintf(text->detail, sizeof text->detail, "Program left its ARG scope. %.160s%s%.180s",
                     detail, record->app_error[0] ? ". " : "", record->app_error);
        } else if (life.state == ARG_INSTANCE_EXITED && !view->termination_confirmed) {
            view->state = ARG_INSTANCE_UNKNOWN;
            view->error.result = life.result == ARG_OK ? ARG_UNAVAILABLE : life.result;
            if (life.result != ARG_OK)
                lifecycle_error(text->detail, sizeof text->detail, life.result, life.stage,
                                life.system_errno, &life.error);
            else
                snprintf(text->detail, sizeof text->detail, "Program termination is unconfirmed");
        } else if (life.state == ARG_INSTANCE_RUNNING &&
                   (!view->main_pid_confirmed || !life.owned_and_populated || life.result != ARG_OK)) {
            view->state = ARG_INSTANCE_UNKNOWN;
            if (life.result != ARG_OK && life.stage != ARG_LIFECYCLE_NONE)
                lifecycle_error(text->detail, sizeof text->detail, life.result, life.stage,
                                life.system_errno, &life.error);
            else {
                view->error.result = ARG_UNAVAILABLE;
                snprintf(text->detail, sizeof text->detail, "Cannot confirm Running in the ARG scope");
            }
        } else if (text->launch_result != ARG_OK &&
                   (life.state == ARG_INSTANCE_FAILED || life.stage == ARG_LIFECYCLE_NONE) &&
                   life.state != ARG_INSTANCE_EXITED) {
            view->error.result = text->launch_result;
            snprintf(text->detail, sizeof text->detail, "%s", text->launch_detail);
        } else if (life.result != ARG_OK && life.stage != ARG_LIFECYCLE_NONE) {
            lifecycle_error(text->detail, sizeof text->detail, life.result, life.stage,
                            life.system_errno, &life.error);
        } else if (process.result != ARG_OK && !view->termination_confirmed) {
            process_error(text->detail, sizeof text->detail, process.result, process.stage,
                          process.system_errno, &process.cgroup_error);
        }
        *poll_needed |= !view->termination_confirmed || !life.cleanup_complete;
    }
    *poll_needed |= !view->termination_confirmed;
    view->error.detail = text->detail[0] ? text->detail : NULL;
}

static void snapshot_processes(const Programs *programs, Completion *done)
{
    ProcessSnapshot *snapshot = &done->processes;
    size_t count = 0;
    for (const ProcessRecord *record = programs->records; record; record = record->next)
        ++count;
    if (!count)
        return;
    snapshot->instances = calloc(count, sizeof *snapshot->instances);
    snapshot->scopes = calloc(count, sizeof *snapshot->scopes);
    snapshot->text = calloc(count, sizeof *snapshot->text);
    if (!snapshot->instances || !snapshot->scopes || !snapshot->text) {
        free_process_snapshot(snapshot);
        done->observation_status = ARG_FAILED;
        done->poll_needed = true;
        return;
    }

    ArgScopeSnapshot borrowed = {0};
    ArgResult status = arg_lifecycle_scopes(programs->life, &borrowed);
    if (status != ARG_OK && done->kind != WORK_RUN)
        done->observation_status = status;
    for (const ProcessRecord *record = programs->records; record; record = record->next) {
        size_t i = snapshot->count++;
        ArgInstanceView *view = &snapshot->instances[i];
        ProcessText *text = &snapshot->text[i];
        observe_process(programs, record, view, text, &done->poll_needed);
        ArgScope *scope = &snapshot->scopes[i];
        *scope = (ArgScope){
            .instance = view->id, .group = view->group, .state = view->state,
            .main_pid_confirmed = view->main_pid_confirmed, .main_pid = view->main_pid,
        };
        if (view->termination_confirmed)
            scope->state = ARG_INSTANCE_EXITED;
        for (size_t j = 0; j < borrowed.count && !view->termination_confirmed; ++j) {
            const ArgScope *observed = &borrowed.entries[j];
            if (!same_instance(view->id, observed->instance))
                continue;
            if (observed->group == view->group && observed->owned_and_populated &&
                observed->scope_generation && observed->cgroup_path && observed->cgroup_path[0] == '/') {
                snprintf(text->cgroup, sizeof text->cgroup, "%s", observed->cgroup_path);
                scope->cgroup_path = text->cgroup;
                scope->owned_and_populated = true;
                scope->scope_generation = observed->scope_generation;
            }
            break;
        }
    }
}

static void run_program(Programs *programs, ArgResourceController *resource,
                        ArgRegistry **registry, const ArgStateIo *state, Work work,
                        Completion *done)
{
    done->request_id = work.request_id;
    if (!programs->process || !programs->life || !*registry) {
        done->run_status = ARG_UNAVAILABLE;
        snprintf(done->detail, sizeof done->detail, "Execution backend or Registry unavailable");
        return;
    }
    done->registry_updated = true;
    ArgRegistryStatus current = arg_registry_status(*registry);
    if (!registry_is_current(current) || current.generation != work.generation) {
        done->registry.status = (ArgRegistryStatus){.state = ARG_REGISTRY_FAILED,
                                                    .result = ARG_UNAVAILABLE};
        snprintf(done->registry.error, sizeof done->registry.error, "Registry generation changed before Run");
    } else {
        scan_registry(registry, state, work.generation, &done->registry);
    }
    if (!registry_is_current(done->registry.status)) {
        done->run_status = done->registry.status.result;
        snprintf(done->detail, sizeof done->detail, "%s", done->registry.error);
        return;
    }
    const RegistryProgram *entry = &done->registry.programs[work.program];
    if (!ready_program(entry)) {
        done->run_status = ARG_UNAVAILABLE;
        snprintf(done->detail, sizeof done->detail, "%.*s", (int)sizeof done->detail - 1,
                 entry->detail[0] ? entry->detail : "Program is no longer Ready");
        return;
    }

    /* Reserve tracking before the backend can accept and create a child. */
    ProcessRecord *record = calloc(1, sizeof *record);
    if (!record) {
        done->run_status = ARG_FAILED;
        snprintf(done->detail, sizeof done->detail, "Cannot allocate Run instance tracking");
        return;
    }
    ArgProgramId id = program_catalog[work.program].id;
    record->registry_generation = done->registry.status.generation;
    if (program_catalog[work.program].group == ARG_GROUP_APP) {
        const ArgRegistryProgram *found = NULL;
        struct stat native;
        errno = 0;
        if (arg_registry_find(*registry, id, &found) != ARG_OK || !found->target ||
            stat(found->target, &native) != 0 || !S_ISREG(native.st_mode)) {
            done->run_status = ARG_UNAVAILABLE;
            snprintf(done->detail, sizeof done->detail,
                     "Cannot verify Chrome native target from Registry (errno %d)", errno);
            free(record);
            return;
        }
        record->native_device = native.st_dev;
        record->native_inode = native.st_ino;
    }
    ArgProcessInfo error = {0};
    done->run_status = arg_process_launch(programs->process, *registry, id,
                                          record->registry_generation, &record->id, &error);
    if (done->run_status == ARG_OK)
        done->process_at = monotonic_now();
    /* Launch prepares CPUWeight itself. Read back its latest policy outcome. */
    done->policy_updated = arg_resource_get(resource, &done->policy) == ARG_OK;
    done->status = done->policy.verification == ARG_POLICY_PENDING ? ARG_BUSY :
                   done->policy.verification == ARG_POLICY_APPLIED ? ARG_OK : ARG_FAILED;
    if (done->run_status != ARG_OK) {
        if (error.stage == ARG_LAUNCH_POLICY && done->policy_updated &&
            error.cgroup_error.result == ARG_CGROUP_OK)
            error.cgroup_error = done->policy.preparation_error;
        error.result = done->run_status;
        process_error(done->detail, sizeof done->detail, error.result, error.stage,
                      error.system_errno, &error.cgroup_error);
        free(record);
        return;
    }
    done->instance_id = record->id;
    record->program = work.program;
    record->next = programs->records;
    programs->records = record;
    snapshot_processes(programs, done);
    done->poll_needed = true;
}

static void start_process_manager(ArgCgroupManager *manager, ArgResourceController *resource,
                                  ArgProcessManager **process, Completion *done)
{
    errno = 0;
    done->process_startup = arg_process_create(manager, resource, process);
    int error = errno;
    if (done->process_startup == ARG_OK)
        return;
    const char *reason = done->process_startup == ARG_UNAVAILABLE ? "SIGCHLD reaping is unavailable" :
                         done->process_startup == ARG_FAILED ? "allocation failed" :
                         "shared backend objects are invalid";
    snprintf(done->process_startup_detail, sizeof done->process_startup_detail,
             "Cannot initialize Process Manager: %s (result %d, errno %d)",
             reason, done->process_startup, error);
}

static void start_lifecycle(Programs *programs, Completion *done)
{
    if (!programs->process)
        return;
    ArgLifecycleSource source = {programs, poll_launches, count_launches, read_launch};
    done->process_startup = arg_lifecycle_create(programs->cgroup, source, &programs->life);
    if (done->process_startup != ARG_OK)
        snprintf(done->process_startup_detail, sizeof done->process_startup_detail,
                 "Cannot initialize Lifecycle Manager (result %d)", done->process_startup);
}

static void finish_stop(Programs *programs, StopOutcome *out)
{
    ArgLifecycleInfo life;
    if (arg_lifecycle_find(programs->life, programs->stop_target, &life) != ARG_OK ||
        life.stop_pending || (life.stop.requested && life.stop.result == ARG_BUSY))
        return;

    const ArgLifecycleStopResult *stop = &life.stop;
    *out = (StopOutcome){.id = programs->stop_id, .state = ARG_REQUEST_FAILED};
    if (stop->requested && stop->result != ARG_OK) {
        out->result = stop->result;
        lifecycle_error(out->detail, sizeof out->detail, stop->result, stop->stage,
                        stop->system_errno, &stop->error);
    } else if (stop->requested && life.termination_confirmed && life.cleanup_complete) {
        out->state = ARG_REQUEST_SUCCEEDED;
    } else {
        out->result = ARG_UNAVAILABLE;
        snprintf(out->detail, sizeof out->detail, "Stop termination or cleanup is unconfirmed");
    }
    programs->stop_id = 0;
}

static void request_stop(Programs *programs, Work work, Completion *done)
{
    StopOutcome *out = &done->stop;
    ArgLifecycleStopResult attempt;
    ArgResult status = arg_lifecycle_stop_with_result(programs->life, work.instance, &attempt);
    *out = (StopOutcome){.id = work.request_id, .state = ARG_REQUEST_FAILED, .result = status};
    /* Once accepted, Lifecycle returns OK even if its Monitor copy fails. */
    if (status == ARG_OK) {
        programs->stop_target = work.instance;
        programs->stop_id = work.request_id;
        out->state = ARG_REQUEST_PENDING;
        ArgLifecycleInfo info;
        if (arg_lifecycle_find(programs->life, work.instance, &info) == ARG_OK) {
            out->sent = info.stop_accepted;
            if (!out->sent && attempt.requested)
                lifecycle_error(out->detail, sizeof out->detail, attempt.result,
                                attempt.stage, attempt.system_errno, &attempt.error);
        }
    } else if (attempt.requested && attempt.result == status &&
               (attempt.system_errno || attempt.error.system_errno || attempt.error.message[0])) {
        lifecycle_error(out->detail, sizeof out->detail, status, attempt.stage,
                        attempt.system_errno, &attempt.error);
    } else {
        snprintf(out->detail, sizeof out->detail, "Lifecycle Stop request failed (result %d)", status);
    }
    snapshot_processes(programs, done);
    done->poll_needed |= programs->stop_id != 0;
}

static void verify_exit(Programs *programs, Completion *done)
{
    StopOutcome *out = &done->exit;
    check_exit(programs->cgroup, done);
    if (done->status != ARG_OK) {
        out->result = done->status;
        snprintf(out->detail, sizeof out->detail, "%s", done->detail);
        return;
    }
    if (programs->life) {
        out->result = arg_lifecycle_destroy(programs->life);
        if (out->result != ARG_OK) {
            snprintf(out->detail, sizeof out->detail, "Lifecycle cleanup is incomplete (result %d)", out->result);
            return;
        }
        programs->life = NULL;
        programs->exit_cleanup_started = true;
    }
    if (programs->process) {
        out->result = arg_process_destroy(programs->process);
        if (out->result != ARG_OK) {
            programs->exit_cleanup_started = true;
            snprintf(out->detail, sizeof out->detail, "Process Manager cleanup is incomplete (result %d)", out->result);
            return;
        }
        programs->process = NULL;
    }
    out->state = ARG_REQUEST_SUCCEEDED;
}

static void collect_exit_report(const Programs *programs, Completion *done, size_t count)
{
    enum { ROW_SIZE = 512 };
    char *summary = done->exit.detail;
    size_t used = strlen(summary);
    char *report = count <= (SIZE_MAX - used - 1) / ROW_SIZE ?
                   malloc(used + 1 + count * ROW_SIZE) : NULL;
    if (!report) {
        snprintf(summary + used, sizeof done->exit.detail - used,
                 ". Target diagnostics unavailable");
        return;
    }
    memcpy(report, summary, used + 1);
    for (const ProcessRecord *record = programs->records; record && count; record = record->next) {
        ArgLifecycleStopResult cause;
        bool cleaned_up;
        if (!arg_lifecycle_stop_all_target(programs->life, record->id, &cleaned_up, &cause))
            continue;
        char detail[384];
        if (cause.result != ARG_OK)
            lifecycle_error(detail, sizeof detail, cause.result, cause.stage,
                            cause.system_errno, &cause.error);
        else
            snprintf(detail, sizeof detail, "%s", cleaned_up ? "Termination and cleanup confirmed" :
                     "No current Stop All diagnostic available");
        for (char *p = detail; *p; ++p)
            if (*p == '\n' || *p == '\r')
                *p = ' ';
        snprintf(report + used, ROW_SIZE, "\n%s: %s [%016" PRIx64 "%016" PRIx64 "]",
                 program_catalog[record->program].label, detail,
                 record->id.words[0], record->id.words[1]);
        used += strlen(report + used);
        --count;
    }
    done->exit_report = report;
}

static void finish_exit(Programs *programs, Completion *done)
{
    ArgLifecycleStopAll all = arg_lifecycle_stop_all_status(programs->life);
    if (all.pending)
        return;
    done->exit = (StopOutcome){.id = programs->exit_id, .state = ARG_REQUEST_FAILED};
    if (all.result == ARG_OK && all.all_programs_stopped) {
        for (const ProcessRecord *record = programs->records; record; record = record->next) {
            ArgLifecycleInfo life;
            if (arg_lifecycle_find(programs->life, record->id, &life) != ARG_OK ||
                !life.termination_confirmed || !life.cleanup_complete) {
                done->exit.result = ARG_UNAVAILABLE;
                snprintf(done->exit.detail, sizeof done->exit.detail,
                         "Stop All: %s termination or cleanup is unconfirmed", program_catalog[record->program].id);
                programs->exit_id = 0;
                return;
            }
        }
        verify_exit(programs, done);
    } else {
        done->exit.result = all.result == ARG_OK ? ARG_UNAVAILABLE : all.result;
        if (all.completed && all.failed)
            done->exit.state = ARG_REQUEST_PARTIAL;
        snprintf(done->exit.detail, sizeof done->exit.detail,
                 "Stop All incomplete (%zu/%zu cleaned up, %zu failed, result %d)",
                 all.completed, all.targets, all.failed, done->exit.result);
        if (all.failed)
            collect_exit_report(programs, done, all.targets);
    }
    programs->exit_id = 0;
}

static void request_exit(Programs *programs, Work work, Completion *done)
{
    StopOutcome *out = &done->exit;
    *out = (StopOutcome){.id = work.request_id, .state = ARG_REQUEST_FAILED};
    if (!programs->life) {
        /* A retry can reach here after Lifecycle Manager has been released. */
        if (programs->process && programs->exit_cleanup_started)
            arg_process_poll(programs->process);
        verify_exit(programs, done);
        return;
    }

    ArgResult status = arg_lifecycle_stop_all(programs->life);
    snapshot_processes(programs, done);
    if (status != ARG_OK) {
        out->result = status;
        snprintf(out->detail, sizeof out->detail, "Lifecycle Stop All request failed (result %d)", status);
        return; /* The latest batch status may still belong to an older request. */
    }
    programs->exit_id = work.request_id;
    out->state = ARG_REQUEST_PENDING;
    finish_exit(programs, done);
    done->poll_needed |= programs->exit_id != 0;
}

static void poll_programs(Programs *programs, Completion *done)
{
    arg_lifecycle_poll(programs->life);
    done->process_at = monotonic_now();
    snapshot_processes(programs, done);
    if (programs->stop_id)
        finish_stop(programs, &done->stop);
    if (programs->exit_id)
        finish_exit(programs, done);
    done->poll_needed |= programs->stop_id || programs->exit_id;
}

static void *backend(void *context)
{
    ArgController *controller = context;
    ArgCgroupManager *manager = NULL;
    ArgResourceController *resource = NULL;
    ArgRegistry *registry = NULL;
    Programs programs = {0};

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
                         "Cannot open cgroup v2 or load CPUWeight policy and recovery state (result %d)",
                         done.status);
                break;
            }
            programs.cgroup = manager;
            start_process_manager(manager, resource, &programs.process, &done);
            start_lifecycle(&programs, &done);
            done.status = arg_resource_prepare(resource);
            break;
        }
        case WORK_SCAN:
            scan_registry(&registry, controller->state, work.generation, &done.registry);
            break;
        case WORK_RUN:
            run_program(&programs, resource, &registry, controller->state, work, &done);
            break;
        case WORK_POLL:
            poll_programs(&programs, &done);
            break;
        case WORK_APPLY:
            done.status = arg_resource_apply(resource, work.selection);
            break;
        case WORK_RECHECK:
            done.status = arg_resource_prepare(resource);
            break;
        case WORK_STOP:
            request_stop(&programs, work, &done);
            break;
        case WORK_EXIT:
            request_exit(&programs, work, &done);
            break;
        }
        done.exit_cleanup_started = programs.exit_cleanup_started;
        if (resource && (work.kind == WORK_START || work.kind == WORK_APPLY ||
                         work.kind == WORK_RECHECK))
            arg_resource_get(resource, &done.policy);

        pthread_mutex_lock(&controller->mutex);
        controller->completion = done;
        controller->completed = true;
    }
    pthread_mutex_unlock(&controller->mutex);

    /* After a terminal error, preserve ownership and reap on this worker
     * until both backends can release their objects. Never signal a program
     * solely because the terminal disappeared. */
    while (programs.life || programs.process) {
        if (programs.life && arg_lifecycle_destroy(programs.life) == ARG_OK)
            programs.life = NULL;
        if (!programs.life && programs.process && arg_process_destroy(programs.process) == ARG_OK)
            programs.process = NULL;
        if (!programs.process && !programs.life)
            break;
        pthread_mutex_lock(&controller->mutex);
        if (!controller->shutdown_busy) {
            controller->shutdown_busy = true;
            pthread_cond_broadcast(&controller->wake);
        }
        pthread_mutex_unlock(&controller->mutex);
        struct timespec pause = {.tv_nsec = PROCESS_POLL_MS * 1000000L};
        while (nanosleep(&pause, &pause) < 0 && errno == EINTR) {}
        if (programs.life)
            arg_lifecycle_poll(programs.life);
        else
            arg_process_poll(programs.process);
    }
    while (programs.records) {
        ProcessRecord *next = programs.records->next;
        free(programs.records);
        programs.records = next;
    }
    if (registry)
        arg_registry_destroy(registry);
    arg_resource_destroy(resource);
    arg_cgroup_close(manager);
    pthread_mutex_lock(&controller->mutex);
    controller->shutdown_done = true;
    pthread_cond_broadcast(&controller->wake);
    pthread_mutex_unlock(&controller->mutex);
    return NULL;
}

static bool queue_work(ArgController *controller, Work work)
{
    if (controller->working)
        return false;
    pthread_mutex_lock(&controller->mutex);
    if (controller->stopping || controller->queued || controller->completed) {
        pthread_mutex_unlock(&controller->mutex);
        return false;
    }
    controller->work = work;
    controller->queued = true;
    pthread_cond_signal(&controller->wake);
    pthread_mutex_unlock(&controller->mutex);
    controller->working = true;
    return true;
}

static bool receive_completion(ArgController *controller, Completion *done)
{
    pthread_mutex_lock(&controller->mutex);
    bool completed = controller->completed;
    if (completed) {
        *done = controller->completion;
        controller->completion.processes = (ProcessSnapshot){0};
        controller->completion.exit_report = NULL;
        controller->completed = false;
    }
    pthread_mutex_unlock(&controller->mutex);
    return completed;
}

static void reset_registry_view(ArgController *controller, const char *detail,
                                ArgProgramIssue issue)
{
    for (size_t i = 0; i < PROGRAM_COUNT; ++i) {
        controller->programs[i] = program_catalog[i];
        controller->programs[i].issue = issue;
        controller->programs[i].detail = detail;
    }
    controller->xterm.presence = ARG_PROGRAM_PRESENCE_UNKNOWN;
    controller->xterm.detail = detail;
}

static void publish_registry_scanning(ArgController *controller)
{
    controller->registry.status.state = ARG_REGISTRY_SCANNING;
    controller->registry.status.result = ARG_BUSY;
    controller->registry.status.reason = ARG_REGISTRY_REASON_NONE;
    reset_registry_view(controller, "Registry scan in progress", ARG_PROGRAM_ISSUE_NONE);
}

static void publish_registry_scan(ArgController *controller, const RegistrySnapshot *snapshot)
{
    bool new_error = strcmp(controller->registry.error, snapshot->error) != 0;
    controller->registry = *snapshot;
    const RegistrySnapshot *current = &controller->registry;
    if (!registry_is_current(current->status)) {
        controller->registry_retry_at = add_ms(monotonic_now(), REGISTRY_RETRY_MS);
        reset_registry_view(controller, current->error, ARG_PROGRAM_ISSUE_DISCOVERY_FAILED);
        if (new_error)
            log_message(controller, ARG_LOG_WARNING, current->error);
        return;
    }

    controller->last_registry_generation = current->status.generation;
    controller->registry_retry_at = (struct timespec){0};
    controller->xterm.presence = current->xterm_presence;
    controller->xterm.detail = current->xterm_detail[0] ? current->xterm_detail : NULL;
    size_t ready = 0;
    for (size_t i = 0; i < PROGRAM_COUNT; ++i) {
        const RegistryProgram *entry = &current->programs[i];
        ArgProgramView *program = &controller->programs[i];
        *program = program_catalog[i];
        program->presence = entry->presence;
        program->executable = entry->executable;
        program->runtime = entry->runtime;
        program->issue = entry->issue;
        program->detail = entry->detail[0] ? entry->detail : NULL;
        if (ready_program(entry))
            ++ready;
        if (program->detail) {
            char message[512];
            snprintf(message, sizeof message, "Registry %s: %s", program->label, program->detail);
            log_message(controller, program->issue == ARG_PROGRAM_ISSUE_DISCOVERY_FAILED ?
                        ARG_LOG_WARNING : ARG_LOG_INFO, message);
        }
    }
    char message[96];
    snprintf(message, sizeof message, "Registry scan completed: %zu of %d programs Ready",
             ready, PROGRAM_COUNT);
    log_message(controller, ARG_LOG_INFO, message);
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
    const ArgPolicyWeightView *weight = &controller->view.weight;
    ArgWeights observed = {weight->agent.applied, weight->app.applied};
    bool verified = weight->verification == ARG_WEIGHT_APPLIED &&
                    weight->agent.applied_known && weight->app.applied_known;
    arg_monitor_observe_weights(controller->monitor, verified ? &observed : NULL);
    controller->view.comparison = arg_monitor_comparison(controller->monitor);
    arg_resource_log_result(policy, controller->log);
    controller->policy_pending = done->status == ARG_BUSY;
    controller->policy_blocks_exit = policy->mutation_pending;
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

static bool publish_stop_outcome(ArgController *controller, const StopOutcome *out,
                                  ArgRequestStatus *request, char detail[384], bool exit)
{
    if (!out->id || request->id != out->id || request->state != ARG_REQUEST_PENDING)
        return false;
    request->state = out->state;
    request->error = (ArgStatusError){.result = out->result};
    if (out->detail[0]) {
        snprintf(detail, 384, "%s", out->detail);
        request->error.detail = detail;
    }
    if (exit && out->state == ARG_REQUEST_SUCCEEDED) {
        controller->view.exit.all_programs_stopped = true;
        controller->view.exit.may_close_tui = true;
    }

    const char *action = exit ? "Stop All" : "Stop";
    char message[448];
    if (out->detail[0]) {
        snprintf(message, sizeof message, "%s request #%" PRIu64 ": %s", action, out->id, out->detail);
    } else {
        const char *state = out->state == ARG_REQUEST_SUCCEEDED ? "termination and cleanup confirmed" :
                            out->state == ARG_REQUEST_FAILED ? "failed" :
                            out->sent ? "accepted by backend, awaiting termination" : "awaiting verification";
        snprintf(message, sizeof message, "%s request #%" PRIu64 ": %s", action, out->id, state);
    }
    log_message(controller, out->state == ARG_REQUEST_FAILED || out->state == ARG_REQUEST_PARTIAL ||
                out->detail[0] ?
                ARG_LOG_WARNING : ARG_LOG_INFO, message);
    return true;
}

static void publish_exit_outcome(ArgController *controller, Completion *done)
{
    ArgRequestStatus *request = &controller->view.exit.request;
    if (!publish_stop_outcome(controller, &done->exit, request, controller->exit_detail, true) ||
        !done->exit_report)
        return;

    controller->exit_report = done->exit_report;
    done->exit_report = NULL;
    request->error.detail = controller->exit_report;
    const char *line = strchr(controller->exit_report, '\n');
    while (line) {
        ++line;
        const char *end = strchr(line, '\n');
        int length = end ? (int)(end - line) : (int)strlen(line);
        char message[576];
        snprintf(message, sizeof message, "Stop All #%" PRIu64 " %.*s", request->id, length, line);
        log_message(controller, ARG_LOG_WARNING, message);
        line = end;
    }
}

static ArgGroupMetrics unavailable_metrics(void)
{
    return (ArgGroupMetrics){
        .cpu_percent.state = ARG_METRIC_UNAVAILABLE,
        .cpu_share.state = ARG_METRIC_UNAVAILABLE,
        .memory_mib.state = ARG_METRIC_UNAVAILABLE,
    };
}

static void clear_monitor_metrics(ArgController *controller)
{
    controller->view.agent_metrics = unavailable_metrics();
    controller->view.app_metrics = unavailable_metrics();
    arg_monitor_interrupt_comparison(controller->monitor, ARG_COMPARE_DATA_GAP);
    controller->view.comparison = arg_monitor_comparison(controller->monitor);
}

static bool scope_active(const ArgScope *scope)
{
    return scope && scope->state != ARG_INSTANCE_STOPPING && scope->state != ARG_INSTANCE_EXITED;
}

static bool same_scope_input(const ArgScope *now, const ArgScope *old)
{
    if (!scope_active(now) || !scope_active(old))
        return scope_active(now) == scope_active(old);
    if (now->owned_and_populated != old->owned_and_populated)
        return false;
    return !now->owned_and_populated || (now->scope_generation == old->scope_generation &&
                                        strcmp(now->cgroup_path, old->cgroup_path) == 0);
}

/* A sample can remain rate-limited after an observation invalidates it. Keep
 * valid groups and PID-only changes visible without advancing the baselines. */
static void update_monitor_view(ArgController *controller, const ProcessSnapshot *previous,
                                const ProcessSnapshot *next)
{
    ArgGroupMetrics *metrics[] = {
        [ARG_GROUP_AGENT] = &controller->view.agent_metrics,
        [ARG_GROUP_APP] = &controller->view.app_metrics,
    };
    bool changed[2] = {0};
    size_t running[2] = {0};
    /* The record list only prepends new instances. */
    size_t added = next->count > previous->count ? next->count - previous->count : 0;
    for (size_t i = 0; i < next->count; ++i) {
        const ArgScope *now = &next->scopes[i];
        const ArgScope *old = i >= added && i - added < previous->count ?
                              &previous->scopes[i - added] : NULL;
        if (scope_active(now) && now->main_pid_confirmed)
            ++running[now->group];
        if (!same_scope_input(now, old))
            changed[now->group] = true;
    }
    if (changed[0] || changed[1]) {
        arg_monitor_interrupt_comparison(controller->monitor, ARG_COMPARE_TARGET_CHANGED);
        controller->view.comparison = arg_monitor_comparison(controller->monitor);
    }
    for (size_t i = 0; i < sizeof metrics / sizeof *metrics; ++i) {
        if (changed[i])
            *metrics[i] = unavailable_metrics();
        metrics[i]->running = running[i];
        if (changed[0] || changed[1])
            metrics[i]->cpu_share = (ArgMetric){.state = ARG_METRIC_UNAVAILABLE};
    }
}

static const char snapshot_allocation_error[] = "Cannot allocate a Process Manager snapshot";

static bool publish_processes(ArgController *controller, Completion *done)
{
    ProcessSnapshot *previous = &controller->processes;
    ProcessSnapshot *next = &done->processes;
    bool allocation_failed = done->observation_status != ARG_OK && !next->count;
    if (done->observation_status != ARG_OK) {
        if (!controller->process_snapshot_failed)
            log_message(controller, ARG_LOG_WARNING, allocation_failed ? snapshot_allocation_error :
                        "Lifecycle Monitor snapshot unavailable");
        clear_monitor_metrics(controller);
    }
    if (!allocation_failed)
        update_monitor_view(controller, previous, next);
    controller->poll_needed = done->poll_needed;
    controller->process_snapshot_failed = done->observation_status != ARG_OK;
    if (allocation_failed) {
        /* Keep identities and Stop hints. The backend revalidates any Stop. */
        for (size_t i = 0; i < previous->count; ++i) {
            ArgInstanceView *view = &previous->instances[i];
            if (view->termination_confirmed)
                continue;
            view->state = ARG_INSTANCE_UNKNOWN;
            view->main_pid_confirmed = false;
            view->main_pid = 0;
            view->error = (ArgStatusError){done->observation_status, snapshot_allocation_error};
        }
        return false;
    }

    size_t added = next->count > previous->count ? next->count - previous->count : 0;
    for (size_t i = 0; i < next->count; ++i) {
        const ArgInstanceView *view = &next->instances[i];
        if (view->state == ARG_INSTANCE_STARTING && !view->error.detail)
            continue;
        size_t old = i >= added ? i - added : previous->count;
        bool known = old < previous->count && same_instance(view->id, previous->instances[old].id);
        if (known) {
            const ArgInstanceView *last = &previous->instances[old];
            /* Scopes retain the real observation when a live row is marked Unknown. */
            ArgInstanceState state = last->termination_confirmed ? last->state : previous->scopes[old].state;
            if (view->state == state && view->termination_confirmed == last->termination_confirmed &&
                !strcmp(next->text[i].detail, previous->text[old].detail))
                continue;
        }

        static const char *const states[] = {
            [ARG_INSTANCE_UNKNOWN] = "Unknown", [ARG_INSTANCE_STARTING] = "Starting",
            [ARG_INSTANCE_RUNNING] = "Running",
            [ARG_INSTANCE_STOPPING] = "Stopping", [ARG_INSTANCE_EXITED] = "Exited",
            [ARG_INSTANCE_FAILED] = "Failed", [ARG_INSTANCE_CLEANUP_FAILED] = "Cleanup Failed",
        };
        char message[480];
        snprintf(message, sizeof message, "%s [%016" PRIx64 "%016" PRIx64 "]: %s%s%s",
                 view->program, view->id.words[0], view->id.words[1], states[view->state],
                 view->error.detail ? ": " : "", view->error.detail ? view->error.detail : "");
        log_message(controller, view->error.detail ? ARG_LOG_WARNING : ARG_LOG_INFO, message);
    }
    free_process_snapshot(previous);
    *previous = *next;
    *next = (ProcessSnapshot){0};
    controller->view.instances = previous->instances;
    controller->view.instance_count = previous->count;
    controller->scopes = (ArgScopeSnapshot){.entries = previous->scopes, .count = previous->count};
    return true;
}

static void set_run_result(ArgController *controller, ArgRequestState state, ArgResult status,
                           const char *detail)
{
    ArgRequestStatus *request = &controller->view.run_request;
    request->state = state;
    request->error = (ArgStatusError){.result = status};
    if (detail) {
        snprintf(controller->run_detail, sizeof controller->run_detail, "%s", detail);
        request->error.detail = controller->run_detail;
    }
}

static void publish_run(ArgController *controller, Completion *done)
{
    bool scan_failed = done->registry_updated && !registry_is_current(done->registry.status);
    if (done->registry_updated)
        publish_registry_scan(controller, &done->registry);
    if (done->policy_updated)
        publish_policy(controller, done);
    if (done->request_id != controller->view.run_request.id)
        return;
    if (done->run_status != ARG_OK) {
        set_run_result(controller, ARG_REQUEST_FAILED, done->run_status, done->detail);
        if (!scan_failed)
            log_message(controller, ARG_LOG_WARNING, done->detail);
        return;
    }
    controller->run_instance = done->instance_id;
    controller->run_deadline = add_ms(done->process_at, RUN_CONFIRM_MS);
    char message[144];
    snprintf(message, sizeof message, "Run request #%" PRIu64 " accepted as [%016" PRIx64 "%016" PRIx64 "]",
             done->request_id, done->instance_id.words[0], done->instance_id.words[1]);
    log_message(controller, ARG_LOG_INFO, message);
    bool published = publish_processes(controller, done);
    if (!clock_known(controller->run_deadline)) {
        static const char reason[] = "Cannot read Run confirmation clock";
        set_run_result(controller, ARG_REQUEST_FAILED, ARG_FAILED, reason);
        log_message(controller, ARG_LOG_WARNING, reason);
    } else if (!published)
        set_run_result(controller, ARG_REQUEST_PENDING, ARG_FAILED, snapshot_allocation_error);
}

static void observe_run_result(ArgController *controller, struct timespec observed_at, bool published)
{
    if (controller->view.run_request.state != ARG_REQUEST_PENDING)
        return;
    if (!published) {
        set_run_result(controller, ARG_REQUEST_PENDING, ARG_FAILED, snapshot_allocation_error);
        return;
    }
    const ProcessSnapshot *snapshot = &controller->processes;
    for (size_t i = 0; i < snapshot->count; ++i) {
        const ArgInstanceView *instance = &snapshot->instances[i];
        if (!same_instance(controller->run_instance, instance->id))
            continue;
        const ProcessText *text = &snapshot->text[i];
        if (text->launch_result != ARG_OK) {
            set_run_result(controller, ARG_REQUEST_FAILED, text->launch_result, text->launch_detail);
            if (strcmp(text->launch_detail, text->detail)) {
                char message[480];
                snprintf(message, sizeof message, "Run request #%" PRIu64 " [%016" PRIx64 "%016" PRIx64 "]: %s",
                         controller->view.run_request.id, instance->id.words[0], instance->id.words[1],
                         text->launch_detail);
                log_message(controller, ARG_LOG_WARNING, message);
            }
        } else if (instance->state == ARG_INSTANCE_RUNNING) {
            if (!clock_known(observed_at) || deadline_due(observed_at, controller->run_deadline))
                return;
            set_run_result(controller, ARG_REQUEST_SUCCEEDED, ARG_OK, NULL);
            char message[96];
            snprintf(message, sizeof message, "%s is running in its ARG scope", instance->program);
            log_message(controller, ARG_LOG_INFO, message);
        } else if (text->observed && (instance->state == ARG_INSTANCE_FAILED ||
                   instance->state == ARG_INSTANCE_EXITED || instance->state == ARG_INSTANCE_CLEANUP_FAILED)) {
            ArgResult status = instance->error.result == ARG_OK ? ARG_UNAVAILABLE : instance->error.result;
            const char *detail = instance->error.detail ? instance->error.detail :
                                 "Program did not reach verified Running";
            set_run_result(controller, ARG_REQUEST_FAILED, status, detail);
            if (!instance->error.detail)
                log_message(controller, ARG_LOG_WARNING, detail);
        } else if (instance->state == ARG_INSTANCE_STARTING)
            set_run_result(controller, ARG_REQUEST_PENDING, ARG_OK, NULL);
        else
            set_run_result(controller, ARG_REQUEST_PENDING, instance->error.result, instance->error.detail);
        return;
    }
}

static void expire_run(ArgController *controller, struct timespec now)
{
    if (controller->view.run_request.state != ARG_REQUEST_PENDING ||
        !clock_known(controller->run_deadline) ||
        (clock_known(now) && !deadline_due(now, controller->run_deadline)))
        return;
    const char *detail = clock_known(now) ? "Run confirmation timed out before verified Running" :
                                          "Cannot read Run confirmation clock";
    set_run_result(controller, ARG_REQUEST_FAILED, clock_known(now) ? ARG_UNAVAILABLE : ARG_FAILED,
                   detail);
    log_message(controller, ARG_LOG_WARNING, detail);
    ++controller->view.revision;
}

static void sample_monitor(ArgController *controller)
{
    if (controller->process_snapshot_failed)
        return;
    ArgResult result = arg_monitor_sample(controller->monitor, &controller->scopes);
    if (result == ARG_BUSY)
        return;
    if (result == ARG_OK) {
        arg_monitor_get(controller->monitor, ARG_GROUP_AGENT, &controller->view.agent_metrics);
        arg_monitor_get(controller->monitor, ARG_GROUP_APP, &controller->view.app_metrics);
        controller->view.comparison = arg_monitor_comparison(controller->monitor);
        controller->monitor_failed = false;
        ++controller->view.revision;
        return;
    }
    if (!controller->monitor_failed) {
        clear_monitor_metrics(controller);
        controller->monitor_failed = true;
        ++controller->view.revision;
        log_message(controller, ARG_LOG_WARNING, "Monitor sample unavailable");
    }
}

static ArgResult pump(void *context)
{
    ArgController *controller = context;
    if (!controller->started) {
        if (!queue_work(controller, (Work){.kind = WORK_START})) {
            snprintf(controller->fatal_detail, sizeof controller->fatal_detail,
                     "Cannot queue Controller startup");
            return ARG_FAILED;
        }
        controller->started = true;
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
        if (done.kind == WORK_SCAN) {
            publish_registry_scan(controller, &done.registry);
            controller->background_at = add_ms(monotonic_now(), BACKGROUND_GAP_MS);
        } else if (done.kind == WORK_RUN) {
            publish_run(controller, &done);
            if (done.run_status == ARG_OK)
                controller->poll_at = add_ms(monotonic_now(), PROCESS_POLL_MS);
        } else if (done.kind == WORK_POLL || done.kind == WORK_STOP || done.kind == WORK_EXIT) {
            bool published = false;
            if (done.kind != WORK_EXIT || done.processes.count || done.observation_status != ARG_OK)
                published = publish_processes(controller, &done);
            if (done.kind == WORK_POLL)
                observe_run_result(controller, done.process_at, published);
            publish_stop_outcome(controller, &done.stop, &controller->view.stop_request,
                                 controller->stop_detail, false);
            publish_exit_outcome(controller, &done);
            controller->exit_cleanup_started = done.exit_cleanup_started;
            if (controller->exit_cleanup_started || controller->view.exit.may_close_tui)
                controller->registry_retry_at = (struct timespec){0};
            struct timespec now = monotonic_now();
            controller->poll_at = add_ms(now, PROCESS_POLL_MS);
            controller->background_at = add_ms(now, BACKGROUND_GAP_MS);
        } else {
            publish_policy(controller, &done);
            if (done.kind == WORK_RECHECK)
                controller->background_at = add_ms(monotonic_now(), BACKGROUND_GAP_MS);
            /* Give the initial scan one turn before any policy recheck.
             * The policy's pending-write guards still apply to requests. */
            if (done.kind == WORK_START) {
                controller->process_available = done.process_startup == ARG_OK;
                if (!controller->process_available)
                    log_message(controller, ARG_LOG_WARNING, done.process_startup_detail);
                if (!queue_work(controller, (Work){.kind = WORK_SCAN})) {
                    snprintf(controller->fatal_detail, sizeof controller->fatal_detail,
                             "Cannot queue Registry scan");
                    return ARG_FAILED;
                }
                publish_registry_scanning(controller);
                log_message(controller, ARG_LOG_INFO, "Registry initial scan started");
            }
        }
        free_process_snapshot(&done.processes);
        free(done.exit_report);
        ++controller->view.revision;
    }
    if (controller->fatal_detail[0])
        return ARG_FAILED;
    if (controller->view.exit.may_close_tui)
        return ARG_OK;
    struct timespec now = monotonic_now();
    expire_run(controller, now);
    sample_monitor(controller);
    if (controller->exit_cleanup_started || controller->working || !clock_known(now) ||
        !deadline_due(now, controller->background_at))
        return ARG_OK;
    /* A recheck gets the next turn when both are due. Each background
     * completion leaves a UI input interval before queuing background work. */
    Work work = {0};
    bool registry_failed = controller->registry.status.state == ARG_REGISTRY_FAILED;
    if (registry_failed && !clock_known(controller->registry_retry_at))
        controller->registry_retry_at = add_ms(now, REGISTRY_RETRY_MS);
    if (controller->view.exit.request.state == ARG_REQUEST_PENDING ||
        controller->view.stop_request.state == ARG_REQUEST_PENDING) {
        if (!deadline_due(now, controller->poll_at))
            return ARG_OK;
        work.kind = WORK_POLL;
    } else if (controller->policy_pending && deadline_due(now, controller->retry_at))
        work.kind = WORK_RECHECK;
    else if (registry_failed && deadline_due(now, controller->registry_retry_at))
        work = (Work){.kind = WORK_SCAN, .generation = controller->last_registry_generation};
    /* A failed snapshot still needs refresh after the last program exits. */
    else if ((controller->poll_needed || controller->process_snapshot_failed) &&
             deadline_due(now, controller->poll_at))
        work.kind = WORK_POLL;
    else
        return ARG_OK;
    if (queue_work(controller, work)) {
        if (work.kind == WORK_SCAN) {
            publish_registry_scanning(controller);
            ++controller->view.revision;
        }
        return ARG_OK;
    }
    snprintf(controller->fatal_detail, sizeof controller->fatal_detail,
             "Cannot queue %s", work.kind == WORK_POLL ? "Process Manager poll" :
                              work.kind == WORK_SCAN ? "Registry recovery scan" : "CPUWeight recheck");
    return ARG_FAILED;
}

static const ArgTuiSnapshot *get_snapshot(const void *context)
{
    const ArgController *controller = context;
    return &controller->view;
}

static size_t program_index(ArgProgramId id)
{
    for (size_t i = 0; i < PROGRAM_COUNT; ++i)
        if (strcmp(id, program_catalog[i].id) == 0)
            return i;
    return PROGRAM_COUNT;
}

static bool valid_install_target(ArgInstallTarget target)
{
    switch (target.kind) {
    case ARG_INSTALL_TARGET_PROGRAM:
        return target.data.program && program_index(target.data.program) != PROGRAM_COUNT;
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
        case ARG_COMMAND_RUN: {
            ArgProgramId program = request->data.command.data.program;
            if (!program || !*program)
                return ARG_INVALID;
            work.program = program_index(program);
            if (work.program == PROGRAM_COUNT)
                return ARG_INVALID;
            if (strcmp(program, "codex") != 0 && strcmp(program, "chrome") != 0)
                return ARG_UNSUPPORTED;
            work.kind = WORK_RUN;
            break;
        }
        case ARG_COMMAND_STOP:
            work.instance = request->data.command.data.instance;
            if (!work.instance.words[0] && !work.instance.words[1])
                return ARG_INVALID;
            work.kind = WORK_STOP;
            break;
        case ARG_COMMAND_EXIT:
            return ARG_UNSUPPORTED;
        case ARG_COMMAND_APPLY_WEIGHTS:
            break;
        default:
            return ARG_INVALID;
        }
        if (work.kind == WORK_RUN || work.kind == WORK_STOP)
            break;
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
        work.kind = WORK_EXIT;
        break;
    case ARG_CTL_INSTALL_ONE:
        return valid_install_target(request->data.install.target) &&
               (!request->data.install.run_after_ready ||
                request->data.install.target.kind == ARG_INSTALL_TARGET_PROGRAM) ?
               ARG_UNSUPPORTED : ARG_INVALID;
    case ARG_CTL_INSTALL_SELECTION:
        if (!request->data.selection.targets || !request->data.selection.count)
            return ARG_INVALID;
        for (size_t i = 0; i < request->data.selection.count; ++i)
            if (!valid_install_target(request->data.selection.targets[i]))
                return ARG_INVALID;
        return ARG_UNSUPPORTED;
    case ARG_CTL_RETRY_SETUP:
        return request->data.retry_id ? ARG_UNSUPPORTED : ARG_INVALID;
    case ARG_CTL_INSTALL_ALL:
    case ARG_CTL_CONTINUE_SETUP:
        return ARG_UNSUPPORTED;
    default:
        return ARG_INVALID;
    }

    bool stop_pending = controller->view.stop_request.state == ARG_REQUEST_PENDING;
    if (!controller->started || controller->working ||
        (controller->policy_blocks_exit && work.kind != WORK_STOP) ||
        (work.kind == WORK_APPLY && controller->policy_pending) ||
        controller->view.run_request.state == ARG_REQUEST_PENDING ||
        controller->view.exit.request.state == ARG_REQUEST_PENDING ||
        controller->view.exit.may_close_tui ||
        (controller->exit_cleanup_started && work.kind != WORK_EXIT) ||
        (stop_pending && work.kind != WORK_APPLY))
        return ARG_BUSY;
    if (work.kind == WORK_STOP) {
        size_t i = 0;
        while (i < controller->view.instance_count &&
               !same_instance(work.instance, controller->view.instances[i].id))
            ++i;
        if (i == controller->view.instance_count || !controller->view.instances[i].stop_available)
            return ARG_UNAVAILABLE;
    }
    if (work.kind == WORK_RUN) {
        if (!controller->process_available || !registry_is_current(controller->registry.status) ||
            !ready_program(&controller->registry.programs[work.program]))
            return ARG_UNAVAILABLE;
        work.generation = controller->registry.status.generation;
    }
    if (controller->last_id == UINT64_MAX)
        return ARG_FAILED;

    work.request_id = controller->last_id + 1;
    if (!queue_work(controller, work))
        return ARG_FAILED;
    ArgRequestStatus accepted = {.id = work.request_id, .state = ARG_REQUEST_PENDING};
    controller->last_id = accepted.id;
    if (work.kind == WORK_EXIT) {
        free(controller->exit_report);
        controller->exit_report = NULL;
        controller->view.exit = (ArgExitView){.mode = ARG_EXIT_STOP_ALL, .request = accepted};
        log_message(controller, ARG_LOG_INFO, "Exit requested with Stop All");
    } else if (work.kind == WORK_STOP) {
        controller->view.stop_request = accepted;
        char message[144];
        snprintf(message, sizeof message, "Stop requested for [%016" PRIx64 "%016" PRIx64 "]",
                 work.instance.words[0], work.instance.words[1]);
        log_message(controller, ARG_LOG_INFO, message);
    } else if (work.kind == WORK_RUN) {
        controller->view.run_request = accepted;
        controller->run_deadline = (struct timespec){0};
        char message[96];
        snprintf(message, sizeof message, "Run requested for %s", program_catalog[work.program].id);
        log_message(controller, ARG_LOG_INFO, message);
    } else {
        controller->view.weight_request = accepted;
        ArgWeights requested;
        const ArgPolicyWeightView *weight = &controller->view.weight;
        if (arg_policy_weights(work.selection, &requested) != ARG_OK ||
            weight->verification != ARG_WEIGHT_APPLIED ||
            requested.agent != weight->agent.applied || requested.app != weight->app.applied) {
            arg_monitor_observe_weights(controller->monitor, NULL);
            controller->view.comparison = arg_monitor_comparison(controller->monitor);
        }
    }
    ++controller->view.revision;
    *out_id = accepted.id;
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
    free(controller->exit_report);
    free_process_snapshot(&controller->processes);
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
        .revision = 1, .programs = controller->programs, .program_count = PROGRAM_COUNT,
        .setup = {.targets = &controller->xterm, .target_count = 1},
    };
    controller->xterm = (ArgSetupTargetView){
        .target = {.kind = ARG_INSTALL_TARGET_DEPENDENCY, .data.dependency = ARG_DEPENDENCY_XTERM},
        .label = "xterm",
        .required_by = xterm_users,
        .required_by_count = sizeof xterm_users / sizeof *xterm_users,
    };
    reset_registry_view(controller, "Registry has not scanned yet", ARG_PROGRAM_ISSUE_NONE);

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
                            "Automatic installation is unavailable");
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
    while (!controller->shutdown_busy && !controller->shutdown_done)
        pthread_cond_wait(&controller->wake, &controller->mutex);
    bool busy = controller->shutdown_busy;
    pthread_mutex_unlock(&controller->mutex);
    if (busy)
        log_message(controller, ARG_LOG_WARNING,
                    "Process Manager cleanup is busy; retaining the backend and Controller lock");
    /* After the TUI returns, join before releasing state or the lock. An
     * unconsumed completion may still own an independently allocated view. */
    pthread_join(controller->worker, NULL);
    free_process_snapshot(&controller->completion.processes);
    free(controller->completion.exit_report);
    pthread_cond_destroy(&controller->wake);
    pthread_mutex_destroy(&controller->mutex);
    release(controller);
}
