#ifndef ARG_STATE_MANAGER_H
#define ARG_STATE_MANAGER_H

#include "arg_types.h"

typedef struct ArgStateProfile ArgStateProfile;

/* #21 worker-only cleanup of #17's unique runtime profile. Pin while the
 * trusted launch record is live; path must end in arg/launch-<id>/profile.
 * Empty path means no profile. No saved-instance recovery is implemented.
 * A successful pin owns directory FDs, not the launch module's session. */
ArgResult arg_state_profile_pin(ArgInstanceId id, const char *path,
                                ArgStateProfile **out);

/* Call ONLY after confirmed main termination, empty/inactive or removed scope,
 * and direct-child reaping. Rechecks directory identity and same-UID /proc
 * command lines. Never follows symlinks or crosses filesystems. Uncertain use
 * or inaccessible processes prevents deletion. Repeated success is a no-op.
 * Removes profile contents only, leaving launch/session directory ownership
 * with #17. A partial cleanup failure can be retried after revalidation. */
ArgResult arg_state_profile_cleanup(ArgStateProfile *profile);
/* Read-only registered path binding and same-UID use check. NULL means the
 * invocation has no private profile. Does not delete or establish PID exit. */
ArgResult arg_state_profile_unused(ArgStateProfile *profile);
void arg_state_profile_release(ArgStateProfile *profile);

#endif
