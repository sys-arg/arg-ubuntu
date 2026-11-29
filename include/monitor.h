#ifndef ARG_MONITOR_H
#define ARG_MONITOR_H

#include <stddef.h>
#include <stdint.h>

#include "arg_types.h"

/* A/B/C review draft. Published by the lifecycle owner. */
typedef struct {
    ArgInstanceId instance;
    ArgGroupId group;
    ArgInstanceState state;
    bool main_pid_confirmed;
    pid_t main_pid;
    bool owned_and_populated;
    const char *cgroup_path;
    uint64_t scope_generation;
} ArgScope;

/* Producer owns entries and strings and keeps them immutable for the call.
 * main_pid is valid only if main_pid_confirmed. Owned, populated scopes
 * with an unknown PID can still be sampled. A recreated scope must receive
 * a different generation for the same instance.
 */
typedef struct {
    const ArgScope *entries;
    size_t count;
} ArgScopeSnapshot;

typedef struct ArgMonitor ArgMonitor;

/* Main thread. monitor and snapshot are required; entries may be NULL
 * only for count == 0. ARG_OK means the sample was processed; unavailable
 * measurements remain unavailable in monitor state. No input is retained.
 */
ArgResult arg_monitor_sample(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot);

#endif
