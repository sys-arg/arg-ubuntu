#ifndef ARG_CGROUP_MANAGER_H
#define ARG_CGROUP_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "arg_types.h"

typedef enum {
    ARG_CGROUP_OK,
    ARG_CGROUP_INVALID,
    ARG_CGROUP_MISSING,
    ARG_CGROUP_DENIED,
    ARG_CGROUP_RETRY,
    ARG_CGROUP_BAD_DATA,
    ARG_CGROUP_IO,
    ARG_CGROUP_UNSUPPORTED,
    ARG_CGROUP_NOT_OWNED,
    ARG_CGROUP_INACTIVE
} ArgCgroupResult;

/* root_fd refers to the cgroup v2 mount. path is an absolute ControlGroup
 * path within that mount. The caller owns root_fd and successful PID arrays.
 * Outputs are written only on success. An empty PID array is NULL.
 */
ArgCgroupResult arg_cgroup_read_populated(int root_fd, const char *path,
                                         bool *populated);
ArgCgroupResult arg_cgroup_read_weight(int root_fd, const char *path,
                                      uint64_t *weight);
ArgCgroupResult arg_cgroup_read_pids(int root_fd, const char *path,
                                    pid_t **pids, size_t *count);

#define ARG_CGROUP_PATH_MAX 4096
#define ARG_CGROUP_NAME_MAX 256

typedef struct ArgCgroupManager ArgCgroupManager;

/* All manager calls run on the controller thread. No PID is reaped here.
 * result/errno/message describe the last operation through the required error
 * argument. RETRY includes transport timeouts and state transitions. A timed
 * out mutation may have been accepted; observe before resubmitting it.
 */
typedef struct {
    ArgCgroupResult result;
    int system_errno;
    char message[256];
} ArgCgroupError;

typedef struct {
    char name[ARG_CGROUP_NAME_MAX];
    char description[256];
    char control_group[ARG_CGROUP_PATH_MAX];
    char slice[ARG_CGROUP_NAME_MAX];
    char active_state[32];
    char sub_state[32];
    bool transient;
    bool delegate;
    bool owned;
    unsigned char invocation_id[16];
    dev_t device;
    ino_t inode;
} ArgCgroupUnit;

typedef struct {
    bool populated;
    uint64_t weight;
    pid_t *pids;
    size_t count;
} ArgCgroupSample;

/* open performs read-only Linux/cgroup-v2/CPU/user-manager checks and rejects
 * root or a controller inside arg.slice. owner is a persistent caller-supplied
 * identifier (1..96 ASCII letters, digits, '-' or '_'). It must be reused for
 * recovery and be distinct between independent ARG owners in one user session.
 * The caller owns *manager and closes it. Outputs change only on success.
 */
ArgCgroupResult arg_cgroup_open(const char *owner, ArgCgroupManager **manager,
                                ArgCgroupError *error);
void arg_cgroup_close(ArgCgroupManager *manager);

/* Description required on ARG-created slices/scopes. The lifecycle owner must
 * set it when creating a scope. Ownership also requires a transient active
 * Unit, exact manager-relative hierarchy and a current kernel directory.
 */
ArgCgroupResult arg_cgroup_description(const ArgCgroupManager *manager,
                                       const char *name, char *description,
                                       size_t capacity);

/* Create missing arg.slice/arg-agent.slice/arg-app.slice with CPUWeight 't'.
 * parent_weight and weights must be in 1..10000. Existing foreign Units are
 * rejected. Existing owned weights are preserved.
 * OK requires observed active sibling slices and CPU enablement. RETRY leaves
 * completed steps in place so another call can continue partial setup.
 */
ArgCgroupResult arg_cgroup_ensure_slices(ArgCgroupManager *manager,
                                        uint64_t parent_weight,
                                        ArgWeights weights,
                                        ArgCgroupError *error);

/* Observe only .slice/.scope. An inactive Unit can be returned with owned=false
 * and an empty ControlGroup. Missing/inaccessible Units return an error.
 * Snapshot fields are observations, never proof that a stop job completed.
 */
ArgCgroupResult arg_cgroup_observe(ArgCgroupManager *manager, const char *name,
                                  ArgCgroupUnit *unit, ArgCgroupError *error);

/* Sample only an owned, unchanged Unit. The caller frees sample.pids.
 * A failed read leaves the output untouched, including previous known values.
 */
ArgCgroupResult arg_cgroup_sample(ArgCgroupManager *manager,
                                 const ArgCgroupUnit *expected,
                                 ArgCgroupSample *sample, ArgCgroupError *error);

/* Revalidate ownership, InvocationID, cgroup path and inode before mutation.
 * OK means the manager accepted the request. Observe/sample again to determine
 * completion and applied weight. A slice can be stopped only when kernel
 * occupancy is zero and no child Units remain. Weights accept slices and
 * scopes. No state or weight is cached optimistically.
 */
ArgCgroupResult arg_cgroup_stop(ArgCgroupManager *manager,
                               const ArgCgroupUnit *expected,
                               ArgCgroupError *error);
ArgCgroupResult arg_cgroup_set_weight(ArgCgroupManager *manager,
                                     const ArgCgroupUnit *expected,
                                     uint64_t weight, ArgCgroupError *error);

#endif
