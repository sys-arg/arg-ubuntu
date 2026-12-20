#ifndef ARG_APP_SCOPE_H
#define ARG_APP_SCOPE_H

#include "cgroup_manager.h"

/* Copied, trusted launch-tracker observation. #17/#21 provide this from their
 * live instance record, NOT from user-supplied PID/path input. native_device/
 * inode identify the already verified native payload. MVP repair supports
 * Chrome's native main PID only when it is OUR unreaped direct child.
 */
typedef struct {
    ArgInstanceId id;
    char program[16];
    ArgGroupId group;
    ArgInstanceState state;
    pid_t pid;
    uint64_t start_time;
    dev_t native_device;
    ino_t native_inode;
    bool direct_child_unreaped;
    uint64_t scope_generation;
    ArgCgroupUnit scope;
} ArgAppScopeTarget;

typedef struct {
    void *context;
    /* Memory-only lookup/copy of the latest instance record. Return OK only
     * for a launch-verified native PID. Never poll/reap/stop here. */
    ArgResult (*read)(void *context, ArgInstanceId id, ArgAppScopeTarget *out);
} ArgAppScopeTracker;

typedef enum {
    ARG_APP_SCOPE_NONE, ARG_APP_SCOPE_TRACKER, ARG_APP_SCOPE_PID,
    ARG_APP_SCOPE_DESTINATION, ARG_APP_SCOPE_SOURCE, ARG_APP_SCOPE_ATTACH,
    ARG_APP_SCOPE_VERIFY
} ArgAppScopeStage;

typedef struct {
    ArgResult result;
    ArgInstanceState state;
    ArgAppScopeStage stage;
    int system_errno;
    ArgInstanceId id;
    pid_t pid;
    uint64_t start_time;
    uint64_t scope_generation;
    bool escaped;
    bool may_have_sent;
    bool request_accepted;
    bool membership_verified;
    ArgCgroupUnit destination;
    ArgCgroupUnit source; /* Read-only external Unit snapshot, if observed. */
    ArgCgroupError error;
    ArgCgroupError mutation_error;
} ArgAppScopeReport;

/* SAME serialized backend worker and borrowed Cgroup Manager as #17/#21/#22.
 * Poll the launch module before calling; do not reap its direct child during
 * this operation. No internal thread, extra Manager, signal or waitpid call.
 * At most ONE cgroup.procs write per call, containing only the tracker-verified
 * PID, using existing ordinary-user permissions. No permission/delegation
 * changes. Desktop Unit names/paths must match the measured
 * Chrome pattern in the same User Manager. Other launchers return UNSUPPORTED.
 * Re-read tracker, PID identity, both Units and actual kernel membership.
 * OK/Running requires membership_verified, never just request acceptance.
 * On uncertain writes observe before calling again; an attached PID is a no-op.
 * The caller still polls #17 to publish its complete launch state to the UI.
 */
ArgResult arg_app_scope_reconcile(ArgCgroupManager *manager,
    const ArgAppScopeTracker *tracker, ArgInstanceId id, ArgAppScopeReport *out);

#endif
