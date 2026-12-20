#ifndef ARG_LIFECYCLE_MANAGER_INTERNAL_H
#define ARG_LIFECYCLE_MANAGER_INTERNAL_H

#include "lifecycle_manager.h"

/* Return the result of the attempt made by this call. An early return before
 * a new attempt leaves attempt->requested false, even if find() has history. */
ArgResult arg_lifecycle_stop_with_result(ArgLifecycleManager *manager, ArgInstanceId id,
                                        ArgLifecycleStopResult *attempt);

/* Read a target just after the accepted batch finishes, before another
 * lifecycle mutation. A failed target can have an empty diagnostic when
 * the current batch has no specific Stop or cleanup error for it. */
bool arg_lifecycle_stop_all_target(const ArgLifecycleManager *manager, ArgInstanceId id,
                                  bool *cleaned_up, ArgLifecycleStopResult *cause);

#endif
