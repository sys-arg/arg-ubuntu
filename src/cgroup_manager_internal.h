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

/* #20 private transport boundary. Revalidate destination ownership and BOTH
 * Unit identities, pin the destination directory, then call the worker's final
 * tracker/PID guard immediately before ONE cgroup.procs write with one PID.
 * Uses existing ordinary-user permissions; no delegation/permission changes.
 * The guard must not reap or mutate state.
 * The caller pins an unreaped direct child and checks its current source.
 * No source Unit properties/Stop requests are sent. OK is acceptance only;
 * may_have_sent covers a failed/partial write too. Verify actual membership.
 */
ArgCgroupResult arg_cgroup_attach_one(ArgCgroupManager *manager,
    const ArgCgroupUnit *destination, const ArgCgroupUnit *source, pid_t pid,
    bool (*guard)(void *), void *context, bool *may_have_sent,
    ArgCgroupError *error);

/* Read-only. Success means GetUnit explicitly returned NoSuchUnit and the
 * corresponding kernel directory was absent under the live Manager cgroup. */
ArgCgroupResult arg_cgroup_confirm_absence(ArgCgroupManager *manager,
                                          ArgCgroupError *error);
bool arg_cgroup_slice_start_pending(const ArgCgroupManager *manager);

/* #21 read-only completion proof for a registered launch scope. Requires the
 * original name/description/slice and, once observed, its InvocationID and
 * kernel identity. OK means inactive/removed Unit plus absent/empty kernel
 * scope, rechecked against recreation. Never interprets lookup failure as exit. */
ArgCgroupResult arg_cgroup_confirm_scope_end(ArgCgroupManager *manager,
    const ArgCgroupUnit *expected, ArgCgroupError *error);

#endif
