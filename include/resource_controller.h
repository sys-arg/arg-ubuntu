#ifndef ARG_RESOURCE_CONTROLLER_H
#define ARG_RESOURCE_CONTROLLER_H

#include "cgroup_manager.h"
#include "logger.h"
#include "policy_manager.h"

typedef enum {
    ARG_POLICY_PENDING,
    ARG_POLICY_APPLIED,
    ARG_POLICY_MISMATCH
} ArgPolicyVerification;

typedef struct {
    bool known;
    uint64_t applied;
    bool previous_known;
    uint64_t previous;
    bool rollback_unavailable; /* ENOENT repair had no measurable prior value. */
    bool update_requested;
    bool rollback_requested;
    bool rollback_verified;
    ArgCgroupError read_error;
    ArgCgroupError update_error;
    ArgCgroupError rollback_error;
} ArgPolicySliceResult;

typedef struct {
    ArgPolicySelection desired_selection;
    ArgWeights desired;
    ArgPolicyVerification verification;
    ArgPolicySliceResult agent;
    ArgPolicySliceResult app;
    ArgCgroupError preparation_error;
    bool cpu_available_known;
    bool cpu_available;
    bool mutation_pending; /* Backend issued a weight write or slice start still being verified. */
} ArgPolicyResult;

typedef struct ArgResourceController ArgResourceController;

/* Module-local API proposal for #14, to be adapted to #37 views.
 * Borrows manager and state for its lifetime. Caller holds the Controller lock.
 * All operations are serialized on the manager's owner thread. These operations
 * perform synchronous D-Bus and file I/O; the UI event loop must not call them
 * directly. A nonblocking integration adapter is required in #22.
 */
ArgResult arg_resource_create(ArgCgroupManager *manager, const ArgStateIo *state,
                              ArgResourceController **out);
void arg_resource_destroy(ArgResourceController *controller);

/* Validate and persist intent before touching the kernel. Storage failure leaves
 * both kernel and in-memory desired unchanged. Rollback preserves desired.
 * OK requires both current kernel values equal desired. BUSY means Pending;
 * FAILED means a confirmed mismatch/application failure. Details are available
 * through get(), including per-slice rollback results. Never changes PID/scope
 * lifecycle. A new desired request is rejected with BUSY while Pending after a
 * previous update; prepare() can retry the same desired idempotently.
 * RETRY writes are observed at their requested target before further writes;
 * uncertain updates are not compensated with a competing rollback request.
 */
ArgResult arg_resource_apply(ArgResourceController *controller,
                             ArgPolicySelection selection);
/* Initialization, recovery, and mandatory check before every Launch. Creates
 * missing slices, repairs an owned cpu.weight ENOENT and observes again. Launch
 * must proceed only on OK from this call, never from a cached result alone.
 */
ArgResult arg_resource_prepare(ArgResourceController *controller);
/* Copies the last result. Applied fields require known=true. */
ArgResult arg_resource_get(const ArgResourceController *controller,
                           ArgPolicyResult *out);
/* Main-thread publication of a copied result, once per attempt/state change.
 * Appends a summary and both slice diagnostics to the existing Activity Log.
 * No manager access or kernel I/O. Logging failure does not change the result.
 */
ArgResult arg_resource_log_result(const ArgPolicyResult *result, ArgActivityLog *log);

#endif
