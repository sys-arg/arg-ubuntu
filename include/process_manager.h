#ifndef ARG_PROCESS_MANAGER_H
#define ARG_PROCESS_MANAGER_H

#include "application_registry.h"
#include "resource_controller.h"
#include "session_manager.h"

typedef struct ArgProcessManager ArgProcessManager;

typedef enum {
    ARG_LAUNCH_NONE, ARG_LAUNCH_REGISTRY, ARG_LAUNCH_POLICY, ARG_LAUNCH_SESSION,
    ARG_LAUNCH_FORK, ARG_LAUNCH_SETSID, ARG_LAUNCH_IO, ARG_LAUNCH_EXEC,
    ARG_LAUNCH_SCOPE, ARG_LAUNCH_IDENTITY, ARG_LAUNCH_CHILD
} ArgLaunchStage;

typedef struct {
    ArgInstanceId id;
    char program[16];
    ArgGroupId group;
    ArgInstanceState state;
    ArgResult result;
    ArgLaunchStage stage;
    int system_errno;
    uint64_t registry_generation;
    pid_t child_pid;           /* systemd-run, exclusively reaped by this module. */
    uint64_t child_start_time;
    bool runner_exec_confirmed;
    bool child_reaped;
    int child_wait_status;     /* waitpid status, valid only when child_reaped. */
    bool scope_confirmed;
    ArgCgroupUnit scope;       /* Current owned scope observation, if confirmed. */
    uint64_t scope_generation;
    bool owned_and_populated;
    bool main_pid_confirmed;
    pid_t main_pid;
    uint64_t main_start_time;
    /* #20 handoff evidence, never a Running/management success. Currently
     * identifies a Chrome main process with a verified launch ancestry rooted
     * at our unreaped direct child (including a retained launcher wrapper).
     * The consumer revalidates PID/start time and both Units before any move;
     * do not poll/reap between that validation and the attachment operation. */
    bool scope_escaped;
    pid_t escaped_pid;
    uint64_t escaped_start_time;
    char escaped_cgroup[ARG_CGROUP_PATH_MAX];
    char profile[ARG_SESSION_PATH_MAX]; /* Unique Chrome profile, empty for Agent. */
    ArgCgroupError cgroup_error;
} ArgProcessInfo;

/* All calls are serialized on the SAME backend worker as the borrowed cgroup
 * manager/resource controller. No internal thread or second D-Bus Manager.
 * Registry calls must also be serialized with that owner. UI submit/pump must
 * queue these I/O operations. Only Codex and Chrome are enabled in this MVP.
 */
ArgResult arg_process_create(ArgCgroupManager *cgroup,
                             ArgResourceController *resource,
                             ArgProcessManager **out);

/* Calls ready_path on the CURRENT expected generation and copies its data.
 * Environment and cwd must remain stable between Registry scan and this call;
 * they are inherited unchanged, including PATH/GUI/authentication settings.
 * Calls resource_prepare immediately before fork; cached Applied is insufficient.
 * OK means accepted with an instance ID, NEVER Running. Admission failures do not
 * fork. Publish rejection details from error; *id is zero on rejection.
 */
ArgResult arg_process_launch(ArgProcessManager *manager, const ArgRegistry *registry,
                             ArgProgramId program, uint64_t generation,
                             ArgInstanceId *id, ArgProcessInfo *error);

/* Observe scope, identity and membership, drain the structured exec-error pipe,
 * and waitpid ONLY this manager's direct child, with WNOHANG. Failed reads remain
 * Unknown. Running requires owned scope, actual payload PID/start time, UID,
 * launch ancestry and exact /proc cgroup match. App escape remains Unknown for
 * #20/#21, with scope_escaped evidence when confirmed. Poll on the worker;
 * it may perform bounded cgroup-manager I/O.
 */
ArgResult arg_process_poll(ArgProcessManager *manager);
size_t arg_process_count(const ArgProcessManager *manager);
ArgResult arg_process_get(const ArgProcessManager *manager, size_t index,
                          ArgProcessInfo *out);
ArgResult arg_process_find(const ArgProcessManager *manager, ArgInstanceId id,
                           ArgProcessInfo *out);

/* #21 may use scope with the shared manager's ownership-checked stop API, then
 * poll until exit/child reaping. No process is killed on destroy. BUSY leaves
 * manager live while any child or possibly populated scope remains. Caller must
 * not install a competing waitpid(-1) handler. Session cleanup removes only empty
 * directories; populated profiles remain for lifecycle cleanup.
 */
ArgResult arg_process_destroy(ArgProcessManager *manager);

#endif
