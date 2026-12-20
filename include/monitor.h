#ifndef ARG_MONITOR_H
#define ARG_MONITOR_H

#include <stddef.h>
#include <stdint.h>

#include "arg_types.h"

/* Published by the lifecycle owner. Each scope belongs to one group. */
typedef struct {
    ArgInstanceId instance;
    ArgGroupId group;
    ArgInstanceState state;
    bool main_pid_confirmed;
    pid_t main_pid;
    bool owned_and_populated;
    const char *cgroup_path; /* Hierarchy-absolute, relative to /sys/fs/cgroup. */
    uint64_t scope_generation;
} ArgScope;

/* Producer owns entries and strings and keeps them immutable for the call.
 * main_pid is valid only if main_pid_confirmed. Owned, populated scopes
 * with an unknown PID can still be sampled. A recreated scope must receive
 * a different generation even at the same path. Temporary PID lookup
 * failures alone leave the generation unchanged.
 * Active scopes in different groups must have disjoint cgroup paths.
 */
typedef struct {
    const ArgScope *entries;
    size_t count;
} ArgScopeSnapshot;

typedef struct ArgMonitor ArgMonitor;

typedef enum {
    ARG_COMPARE_POLICY_UNKNOWN, ARG_COMPARE_WARMUP, ARG_COMPARE_BASELINE_READY,
    ARG_COMPARE_NEED_GROUPS, ARG_COMPARE_COLLECTING, ARG_COMPARE_READY,
    ARG_COMPARE_SHORT_BEFORE, ARG_COMPARE_IDLE, ARG_COMPARE_TARGET_CHANGED,
    ARG_COMPARE_DATA_GAP
} ArgComparisonState;

typedef struct {
    double agent_share; /* App's share is the complement. */
    double seconds;
} ArgCpuWindow;

typedef struct {
    ArgComparisonState state;
    ArgWeights previous, current;
    ArgCpuWindow before, after;
    bool baseline_ready; /* A fresh comparison can be started with another change. */
} ArgWeightComparison;

/* Pass NULL while a write or its verification is outstanding. Comparisons
 * only use complete sampling intervals under an observed weight pair. */
void arg_monitor_observe_weights(ArgMonitor *monitor, const ArgWeights *verified);
ArgWeightComparison arg_monitor_comparison(const ArgMonitor *monitor);
/* Invalidate a discontinuity observed between rate-limited Monitor samples. */
void arg_monitor_interrupt_comparison(ArgMonitor *monitor, ArgComparisonState reason);

typedef enum {
    ARG_METRIC_VALID,
    ARG_METRIC_SAMPLING,
    ARG_METRIC_UNAVAILABLE,
    ARG_METRIC_IDLE /* CPU Share only. Both groups have zero CPU delta. */
} ArgMetricState;

typedef struct {
    ArgMetricState state;
    double value; /* Defined only when state is ARG_METRIC_VALID. */
} ArgMetric;

typedef struct {
    size_t running;   /* Active instances with confirmed main PID membership. */
    size_t monitored; /* Distinct active scopes with at least one readable counter. */
    ArgMetric cpu_percent;
    ArgMetric cpu_share;
    ArgMetric memory_mib;
} ArgGroupMetrics;

/* The Controller owns the returned Monitor. All calls are on the main
 * thread. Allocation failure returns NULL.
 */
ArgMonitor *arg_monitor_create(void);
/* Releases the Monitor and its baselines. Accepts NULL. */
void arg_monitor_destroy(ArgMonitor *monitor);

/* Copies the latest Agent or App result into caller-owned out and returns
 * ARG_OK. NULL arguments or an unsupported group return ARG_INVALID.
 * Before the first sample, metrics are unavailable. Each group metric
 * requires valid measurements from every contributing scope. CPU Share
 * requires both groups' CPU measurements.
 * Equal or nested active paths across groups make all resource metrics
 * unavailable in both results, including when shown together.
 */
ArgResult arg_monitor_get(const ArgMonitor *monitor, ArgGroupId group,
                          ArgGroupMetrics *out);

/* The Controller requests a sample on the main thread every second.
 * NULL monitor or snapshot, or NULL entries with a nonzero count, returns
 * ARG_INVALID. ARG_OK publishes a sample with per-metric state, including
 * unavailable data. A cross-group path conflict discards both CPU baselines.
 * Snapshot pointers are never retained. ARG_BUSY within the one-second
 * interval leaves the last result and baselines intact. Clock or
 * allocation failure returns ARG_FAILED and preserves the last sample.
 */
ArgResult arg_monitor_sample(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot);

#endif
