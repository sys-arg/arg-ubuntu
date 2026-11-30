#ifndef ARG_MONITOR_INTERNAL_H
#define ARG_MONITOR_INTERNAL_H

#include "monitor.h"

/* Run one measurement using an explicit monotonic time and cgroup root. */
ArgResult arg_monitor_sample_at(ArgMonitor *monitor,
                               const ArgScopeSnapshot *snapshot,
                               uint64_t now_usec, const char *cgroup_root);

/* Apply the production cadence using an explicit time and cgroup root. */
ArgResult arg_monitor_poll_at(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot,
                             uint64_t now_usec, const char *cgroup_root);

#endif
