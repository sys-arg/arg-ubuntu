#ifndef ARG_LIFECYCLE_MANAGER_H
#define ARG_LIFECYCLE_MANAGER_H

#include "cgroup_manager.h"
#include "monitor.h"

typedef struct ArgLifecycleManager ArgLifecycleManager;

/* Trusted #17 launch record, copied by value. Map from ArgProcessInfo; never
 * construct this from user-supplied PIDs/paths. The launch owner retains the
 * sole waitpid responsibility, including failed launches. Records remain
 * enumerable until this lifecycle manager is destroyed. */
typedef struct {
    ArgInstanceId id;
    char program[16];
    ArgGroupId group;
    ArgInstanceState state;
    ArgResult result;
    int system_errno;
    unsigned launch_stage; /* #17 ArgLaunchStage, preserved as source metadata. */
    pid_t child_pid;
    uint64_t child_start_time;
    bool child_reaped;
    int child_wait_status;
    bool main_pid_confirmed;
    pid_t main_pid;
    uint64_t main_start_time;
    /* Explicit lifetime facts from the trusted launch owner, never inferred
     * from an arbitrary terminal state or a failed PID lookup. main_exited
     * refers to this exact nonzero PID/start time; payload_not_started requires
     * a reaped pre-exec failure with no observed main. */
    bool main_exited;
    bool payload_not_started;
    bool invocation_exited; /* Owner's registered synchronous launch-root proof;
                             * requires reaping/start time and no observed main. */
    bool scope_confirmed;
    ArgCgroupUnit scope;
    uint64_t scope_generation;
    bool scope_escaped;
    char profile[4096];
} ArgLifecycleObservation;

typedef struct {
    void *context;
    /* Worker I/O; #17 polls its children here. read/count are memory-only.
     * All callbacks and Manager calls use the SAME serialized backend worker.
     * No launch/reap/registry mutation concurrently with lifecycle operations. */
    ArgResult (*poll)(void *context);
    size_t (*count)(const void *context);
    ArgResult (*read)(const void *context, size_t index, ArgLifecycleObservation *out);
} ArgLifecycleSource;

typedef enum {
    ARG_LIFECYCLE_NONE, ARG_LIFECYCLE_TRACKER, ARG_LIFECYCLE_PID,
    ARG_LIFECYCLE_SCOPE, ARG_LIFECYCLE_STOP, ARG_LIFECYCLE_CLEANUP
} ArgLifecycleStage;

typedef struct {
    bool requested;
    ArgResult result;
    ArgLifecycleStage stage;
    int system_errno;
    ArgCgroupError error;
} ArgLifecycleStopResult;

typedef struct {
    ArgInstanceId id;
    char program[16];
    ArgGroupId group;
    ArgInstanceState state;
    ArgResult result;
    ArgLifecycleStage stage;
    int system_errno;
    ArgResult launch_result;
    int launch_errno;
    unsigned launch_stage;
    bool main_pid_confirmed;
    pid_t main_pid;
    uint64_t main_start_time;
    ArgCgroupUnit scope;
    uint64_t scope_generation;
    bool owned_and_populated;
    bool stop_available;
    bool stop_pending;
    bool stop_accepted; /* D-Bus reply, never completion. */
    bool termination_confirmed;
    bool cleanup_complete;
    ArgCgroupError error;
    /* Latest Stop attempt, independent of current observation errors. A final
     * failure (including timeout) remains until the next non-duplicate Stop. */
    ArgLifecycleStopResult stop;
} ArgLifecycleInfo;

typedef struct {
    bool pending;
    bool all_programs_stopped; /* This request succeeded, including timely cleanup. */
    size_t targets, completed, failed;
    ArgResult result; /* BUSY while pending; late termination does not erase failure. */
} ArgLifecycleStopAll;

/* Borrow the existing Manager and launch source until destroy. No new thread,
 * D-Bus connection, reaper or process signal handler is created. */
ArgResult arg_lifecycle_create(ArgCgroupManager *cgroup, ArgLifecycleSource source,
                               ArgLifecycleManager **out);
ArgResult arg_lifecycle_poll(ArgLifecycleManager *manager);
size_t arg_lifecycle_count(const ArgLifecycleManager *manager);
ArgResult arg_lifecycle_get(const ArgLifecycleManager *manager, size_t index,
                            ArgLifecycleInfo *out);
ArgResult arg_lifecycle_find(const ArgLifecycleManager *manager, ArgInstanceId id,
                             ArgLifecycleInfo *out);

/* Refresh and revalidate immediately before Stop. OK means request accepted
 * OR an uncertain send is being observed; inspect stop_accepted separately.
 * Child/PID lookup errors are never successful termination. Repair an escaped
 * App using #20 and poll #17 before retrying Stop; no foreign Unit is stopped.
 * Duplicate pending requests return BUSY. Poll until completion or failure.
 * A 10-second observation deadline requires verified exit AND cleanup before
 * expiry. Late confirmation records STOP/ETIMEDOUT in info.stop even when
 * the current instance is Exited/cleaned. Poll after expiry cannot prove an
 * earlier completion time. Current observation is never a cached Stop failure;
 * explicit retry revalidates everything. Calls may perform bounded D-Bus I/O
 * and MUST be queued from TUI submit/pump to the existing backend worker.
 * Once accepted, Monitor allocation failure does not reject the operation:
 * get/find and stop_all_status remain valid; scopes reports UNAVAILABLE. */
ArgResult arg_lifecycle_stop(ArgLifecycleManager *manager, ArgInstanceId id);
ArgResult arg_lifecycle_stop_all(ArgLifecycleManager *manager);
/* Latest accepted Stop All result, retained until the next accepted request.
 * Bind it to Controller's request ID; do not reuse an old success for a later
 * Exit after new launches. New launches must be blocked while Stop All runs. */
ArgLifecycleStopAll arg_lifecycle_stop_all_status(const ArgLifecycleManager *manager);

/* Borrowed immutable entries/paths until the next mutating lifecycle call.
 * Excludes confirmed terminations and foreign/replaced Units. Unknown owned
 * candidates remain present with unavailable identity; Stopping is excluded
 * by Monitor's existing rule. Controller copies before publishing to UI/main.
 */
ArgResult arg_lifecycle_scopes(const ArgLifecycleManager *manager, ArgScopeSnapshot *out);

/* No implicit Stop, Keep Programs handoff or persisted-instance recovery.
 * BUSY preserves the manager until all children/scopes and cleanup are done. */
ArgResult arg_lifecycle_destroy(ArgLifecycleManager *manager);

#endif
