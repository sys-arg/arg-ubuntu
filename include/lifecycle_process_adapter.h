#ifndef ARG_LIFECYCLE_PROCESS_ADAPTER_H
#define ARG_LIFECYCLE_PROCESS_ADAPTER_H

/* #17 integration header. Requires the corrected PR #50 in dev 1b44e6f;
 * All objects stay on the existing serialized backend worker. */
#include "process_manager.h"
#include "lifecycle_manager.h"
#include <string.h>

static inline ArgResult arg_lifecycle_process_poll(void *context)
{
    return arg_process_poll(context);
}

static inline size_t arg_lifecycle_process_count(const void *context)
{
    return arg_process_count(context);
}

static inline ArgResult arg_lifecycle_process_read(const void *context, size_t index,
    ArgLifecycleObservation *out)
{
    ArgProcessInfo info;
    ArgResult result = arg_process_get(context, index, &info);
    if (result != ARG_OK) return result;
    *out = (ArgLifecycleObservation){.id = info.id, .group = info.group, .state = info.state,
        .result = info.result, .system_errno = info.system_errno, .launch_stage = info.stage,
        .child_pid = info.child_pid,
        .child_start_time = info.child_start_time, .child_reaped = info.child_reaped,
        .child_wait_status = info.child_wait_status, .main_pid_confirmed = info.main_pid_confirmed,
        .main_pid = info.main_pid, .main_start_time = info.main_start_time,
        .scope_confirmed = info.scope_confirmed, .scope = info.scope,
        .scope_generation = info.scope_generation, .scope_escaped = info.scope_escaped};
    memcpy(out->program, info.program, sizeof out->program);
    memcpy(out->profile, info.profile, sizeof out->profile);
    /* Corrected #17 publishes CHILD terminal status for an observed main only
     * after its retained pidfd proof, child reaping and scope occupancy checks.
     * This is an owner contract, not a generic Exited -> main-exited mapping. */
    out->main_exited = info.main_pid > 0 && info.main_start_time && info.child_reaped &&
        info.stage == ARG_LAUNCH_CHILD &&
        (info.state == ARG_INSTANCE_EXITED || info.state == ARG_INSTANCE_FAILED);
    out->payload_not_started = !info.main_pid && info.child_reaped && !info.runner_exec_confirmed &&
        info.state == ARG_INSTANCE_FAILED && info.system_errno &&
        (info.stage == ARG_LAUNCH_SETSID || info.stage == ARG_LAUNCH_EXEC || info.stage == ARG_LAUNCH_IO);
    if (!out->scope.slice[0]) strcpy(out->scope.slice,
        info.group == ARG_GROUP_AGENT ? "arg-agent.slice" : "arg-app.slice");
    return ARG_OK;
}

static inline ArgLifecycleSource arg_lifecycle_process_source(ArgProcessManager *processes)
{
    return (ArgLifecycleSource){processes, arg_lifecycle_process_poll,
        arg_lifecycle_process_count, arg_lifecycle_process_read};
}

#endif
