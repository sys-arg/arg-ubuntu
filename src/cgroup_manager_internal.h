#ifndef ARG_CGROUP_MANAGER_INTERNAL_H
#define ARG_CGROUP_MANAGER_INTERNAL_H

#include "cgroup_manager.h"

/* Private A-module boundary. Public #10 API and error values remain unchanged.
 * may_have_sent is reset before validation. It becomes true only when the
 * mutation reaches sd_bus_call and stays true unless the reply proves rejection.
 * True is conservative and does not prove delivery, acceptance or completion.
 */
ArgCgroupResult arg_cgroup_set_weight_tracked(ArgCgroupManager *manager,
    const ArgCgroupUnit *expected, uint64_t weight, bool *may_have_sent,
    ArgCgroupError *error);

/* Read-only. Success means GetUnit explicitly returned NoSuchUnit and the
 * corresponding kernel directory was absent under the live Manager cgroup. */
ArgCgroupResult arg_cgroup_confirm_absence(ArgCgroupManager *manager,
                                          ArgCgroupError *error);
bool arg_cgroup_slice_start_pending(const ArgCgroupManager *manager);

#endif
