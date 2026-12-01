#ifndef ARG_CGROUP_MANAGER_INTERNAL_H
#define ARG_CGROUP_MANAGER_INTERNAL_H

#include "cgroup_manager.h"

/* Private A-module boundary. Public #10 API and error values remain unchanged.
 * may_have_sent is reset before validation. It becomes true only when the
 * mutation reaches sd_bus_call; RETRY before that cannot hide a weight write.
 * True is conservative and does not prove delivery, acceptance or completion.
 */
ArgCgroupResult arg_cgroup_set_weight_tracked(ArgCgroupManager *manager,
    const ArgCgroupUnit *expected, uint64_t weight, bool *may_have_sent,
    ArgCgroupError *error);

#endif
