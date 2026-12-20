#define _POSIX_C_SOURCE 200809L

#include "monitor_internal.h"
#include "metrics.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SAMPLE_INTERVAL_USEC UINT64_C(1000000)

typedef struct {
    ArgInstanceId instance;
    ArgGroupId group;
    uint64_t generation;
    char *path;
    uint64_t usage_usec;
} Baseline;

/* Production samples are at least one second apart. Ten intervals cover
 * the window; scan newest first so scheduler jitter cannot shorten it. */
#define WINDOW_INTERVALS 10
#define WINDOW_USEC (WINDOW_INTERVALS * SAMPLE_INTERVAL_USEC)
#define MAX_INTERVAL_USEC (2 * SAMPLE_INTERVAL_USEC)

typedef struct {
    uint64_t elapsed;
    double agent_delta, app_delta;
} CpuInterval;

struct ArgMonitor {
    CpuInterval history[WINDOW_INTERVALS];
    size_t history_count;
    uint64_t history_end;
    bool weights_verified;
    bool skip_interval;
    ArgWeightComparison comparison;
    Baseline *baselines;
    size_t baseline_count;
    uint64_t last_usec;
    bool sampled;
    ArgGroupMetrics groups[2];
};

typedef struct {
    ArgGroupMetrics metrics;
    double cpu_delta;
    double memory_bytes;
    bool new_scope;
} GroupSample;

static void free_baselines(Baseline *baselines, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        free(baselines[i].path);
    free(baselines);
}

ArgMonitor *arg_monitor_create(void)
{
    return calloc(1, sizeof(ArgMonitor));
}

void arg_monitor_destroy(ArgMonitor *monitor)
{
    if (!monitor)
        return;
    free_baselines(monitor->baselines, monitor->baseline_count);
    free(monitor);
}

static bool valid_group(ArgGroupId group)
{
    return group == ARG_GROUP_AGENT || group == ARG_GROUP_APP;
}

ArgResult arg_monitor_get(const ArgMonitor *monitor, ArgGroupId group,
                          ArgGroupMetrics *out)
{
    if (!monitor || !out || !valid_group(group))
        return ARG_INVALID;

    *out = monitor->sampled ? monitor->groups[group] : (ArgGroupMetrics){
        .cpu_percent.state = ARG_METRIC_UNAVAILABLE,
        .cpu_share.state = ARG_METRIC_UNAVAILABLE,
        .memory_mib.state = ARG_METRIC_UNAVAILABLE
    };
    return ARG_OK;
}

static bool active(const ArgScope *scope)
{
    return scope->state != ARG_INSTANCE_STOPPING &&
           scope->state != ARG_INSTANCE_EXITED;
}

static bool valid_path(const char *path)
{
    if (!path || *path != '/')
        return false;

    /* Kernel cgroup paths use canonical components below the root. */
    do {
        const char *component = ++path;
        path += strcspn(path, "/");
        size_t length = (size_t)(path - component);
        if (length == 0 || (length == 1 && component[0] == '.') ||
            (length == 2 && component[0] == '.' && component[1] == '.'))
            return false;
    } while (*path);
    return true;
}

static bool scope_has_path(const ArgScope *scope)
{
    return valid_group(scope->group) && active(scope) &&
           valid_path(scope->cgroup_path);
}

static bool descendant_path(const char *path, const char *parent)
{
    size_t length = strlen(parent);
    return strncmp(path, parent, length) == 0 && path[length] == '/';
}

static bool cross_group_conflict(const ArgScopeSnapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->count; ++i) {
        const ArgScope *scope = &snapshot->entries[i];
        if (!scope_has_path(scope))
            continue;
        const char *path = scope->cgroup_path;
        for (size_t j = 0; j < i; ++j) {
            const ArgScope *other = &snapshot->entries[j];
            if (other->group == scope->group || !scope_has_path(other))
                continue;
            const char *other_path = other->cgroup_path;
            if (strcmp(path, other_path) == 0 || descendant_path(path, other_path) ||
                descendant_path(other_path, path))
                return true;
        }
    }
    return false;
}

static bool same_instance(ArgInstanceId a, ArgInstanceId b)
{
    return a.words[0] == b.words[0] && a.words[1] == b.words[1];
}

static bool already_running(const ArgScopeSnapshot *snapshot, size_t index)
{
    const ArgScope *scope = &snapshot->entries[index];
    for (size_t i = 0; i < index; ++i) {
        const ArgScope *other = &snapshot->entries[i];
        if (other->group == scope->group && active(other) &&
            other->main_pid_confirmed && same_instance(other->instance, scope->instance))
            return true;
    }
    return false;
}

static bool covered_scope(const ArgScopeSnapshot *snapshot, size_t index)
{
    const ArgScope *scope = &snapshot->entries[index];
    const char *path = scope->cgroup_path;
    for (size_t i = 0; i < snapshot->count; ++i) {
        const ArgScope *other = &snapshot->entries[i];
        if (i == index || other->group != scope->group ||
            !other->owned_and_populated || !scope_has_path(other))
            continue;
        if (descendant_path(path, other->cgroup_path) ||
            (i < index && strcmp(path, other->cgroup_path) == 0))
            return true;
    }
    return false;
}

static const Baseline *find_baseline(const ArgMonitor *monitor, const ArgScope *scope)
{
    for (size_t i = 0; i < monitor->baseline_count; ++i) {
        const Baseline *previous = &monitor->baselines[i];
        if (previous->generation == scope->scope_generation &&
            previous->group == scope->group &&
            same_instance(previous->instance, scope->instance) &&
            strcmp(previous->path, scope->cgroup_path) == 0)
            return previous;
    }
    return NULL;
}

static void sample_cpu(const ArgMonitor *monitor, const ArgScope *scope,
                       GroupSample *group, uint64_t elapsed, uint64_t usage)
{
    const Baseline *previous = find_baseline(monitor, scope);
    if (!previous)
        group->new_scope = true;
    uint64_t delta;
    if (previous && arg_metrics_cpu_delta(previous->usage_usec, usage, elapsed, &delta))
        group->cpu_delta += (double)delta;
    else if (group->metrics.cpu_percent.state == ARG_METRIC_VALID)
        group->metrics.cpu_percent.state = ARG_METRIC_SAMPLING;
}

static void finish_groups(ArgMonitor *monitor, GroupSample groups[2], uint64_t elapsed)
{
    double total = groups[ARG_GROUP_AGENT].cpu_delta + groups[ARG_GROUP_APP].cpu_delta;
    ArgMetricState share_state = groups[ARG_GROUP_AGENT].metrics.cpu_percent.state;
    if (groups[ARG_GROUP_APP].metrics.cpu_percent.state > share_state)
        share_state = groups[ARG_GROUP_APP].metrics.cpu_percent.state;

    for (size_t i = 0; i < 2; ++i) {
        const GroupSample *group = &groups[i];
        ArgGroupMetrics metrics = group->metrics;
        if (metrics.cpu_percent.state == ARG_METRIC_VALID && elapsed != 0)
            metrics.cpu_percent.value = arg_metrics_cpu_percent(group->cpu_delta, elapsed);
        if (metrics.memory_mib.state == ARG_METRIC_VALID)
            metrics.memory_mib.value = arg_metrics_memory_mib(group->memory_bytes);

        metrics.cpu_share.state = share_state;
        if (share_state == ARG_METRIC_VALID &&
            !arg_metrics_cpu_share(group->cpu_delta, total, &metrics.cpu_share.value))
            metrics.cpu_share.state = ARG_METRIC_IDLE;
        monitor->groups[i] = metrics;
    }
}

static ArgComparisonState read_window(const ArgMonitor *monitor, ArgCpuWindow *out)
{
    uint64_t duration = 0;
    double agent = 0, app = 0;
    for (size_t i = monitor->history_count; i > 0; --i) {
        const CpuInterval *interval = &monitor->history[i - 1];
        duration += interval->elapsed;
        agent += interval->agent_delta;
        app += interval->app_delta;
        if (duration >= WINDOW_USEC) {
            out->seconds = (double)duration / SAMPLE_INTERVAL_USEC;
            return arg_metrics_cpu_share(agent, agent + app, &out->agent_share) ?
                   ARG_COMPARE_READY : ARG_COMPARE_IDLE;
        }
    }
    return ARG_COMPARE_SHORT_BEFORE;
}

ArgWeightComparison arg_monitor_comparison(const ArgMonitor *monitor)
{
    ArgWeightComparison result = monitor->comparison;
    if (!monitor->weights_verified)
        result.state = ARG_COMPARE_POLICY_UNKNOWN;
    return result;
}

void arg_monitor_interrupt_comparison(ArgMonitor *monitor, ArgComparisonState reason)
{
    monitor->history_count = 0;
    monitor->skip_interval = true;
    monitor->comparison.state = reason;
    monitor->comparison.baseline_ready = false;
}

void arg_monitor_observe_weights(ArgMonitor *monitor, const ArgWeights *verified)
{
    if (!verified) {
        monitor->weights_verified = false;
        return;
    }
    ArgWeightComparison *comparison = &monitor->comparison;
    bool resumed = !monitor->weights_verified;
    monitor->weights_verified = true;
    if (comparison->current.agent == verified->agent && comparison->current.app == verified->app) {
        if (resumed) {
            comparison->baseline_ready = false;
            monitor->history_count = 0;
            monitor->skip_interval = true;
            if (comparison->state == ARG_COMPARE_COLLECTING)
                comparison->state = ARG_COMPARE_DATA_GAP;
            else if (!comparison->previous.agent)
                comparison->state = ARG_COMPARE_WARMUP;
        }
        return;
    }

    ArgWeights previous = comparison->current;
    *comparison = (ArgWeightComparison){.previous = previous, .current = *verified,
                                        .state = ARG_COMPARE_WARMUP};
    if (previous.agent) {
        comparison->state = read_window(monitor, &comparison->before);
        if (comparison->state == ARG_COMPARE_READY)
            comparison->state = ARG_COMPARE_COLLECTING;
    }
    monitor->history_count = 0;
    monitor->skip_interval = true; /* The boundary interval can contain both policies. */
}

static void record_comparison(ArgMonitor *monitor, const GroupSample groups[2],
                              size_t count, uint64_t now, uint64_t elapsed)
{
    ArgWeightComparison *comparison = &monitor->comparison;
    const ArgGroupMetrics *agent = &groups[ARG_GROUP_AGENT].metrics;
    const ArgGroupMetrics *app = &groups[ARG_GROUP_APP].metrics;
    if (agent->cpu_percent.state == ARG_METRIC_UNAVAILABLE ||
        app->cpu_percent.state == ARG_METRIC_UNAVAILABLE) {
        arg_monitor_interrupt_comparison(monitor, ARG_COMPARE_DATA_GAP);
        return;
    }
    if (!agent->monitored || !app->monitored) {
        arg_monitor_interrupt_comparison(monitor, ARG_COMPARE_NEED_GROUPS);
        return;
    }
    if (monitor->sampled) {
        bool targets_changed = count != monitor->baseline_count || groups[0].new_scope ||
                               groups[1].new_scope || agent->running != monitor->groups[0].running ||
                               app->running != monitor->groups[1].running;
        bool late_boundary = monitor->skip_interval && comparison->state == ARG_COMPARE_COLLECTING &&
                             now - monitor->history_end > MAX_INTERVAL_USEC;
        if (targets_changed)
            arg_monitor_interrupt_comparison(monitor, ARG_COMPARE_TARGET_CHANGED);
        else if (!elapsed || elapsed > MAX_INTERVAL_USEC || late_boundary ||
                 agent->cpu_percent.state == ARG_METRIC_SAMPLING || app->cpu_percent.state == ARG_METRIC_SAMPLING)
            arg_monitor_interrupt_comparison(monitor, ARG_COMPARE_DATA_GAP);
    }
    if (!monitor->weights_verified) {
        if (monitor->history_count && now - monitor->history_end > MAX_INTERVAL_USEC)
            arg_monitor_interrupt_comparison(monitor, ARG_COMPARE_DATA_GAP);
        return;
    }
    if (monitor->skip_interval) {
        monitor->skip_interval = false;
        return;
    }

    if (monitor->history_count == WINDOW_INTERVALS) {
        memmove(monitor->history, monitor->history + 1,
                (WINDOW_INTERVALS - 1) * sizeof *monitor->history);
        --monitor->history_count;
    }
    monitor->history[monitor->history_count++] = (CpuInterval){
        elapsed, groups[ARG_GROUP_AGENT].cpu_delta, groups[ARG_GROUP_APP].cpu_delta
    };
    monitor->history_end = now;
    ArgCpuWindow window = {0};
    ArgComparisonState state = read_window(monitor, &window);
    comparison->baseline_ready = state == ARG_COMPARE_READY;
    if (comparison->state == ARG_COMPARE_COLLECTING) {
        if (state != ARG_COMPARE_SHORT_BEFORE) {
            comparison->after = window;
            comparison->state = state;
        }
    } else if (!comparison->previous.agent) {
        comparison->state = state == ARG_COMPARE_SHORT_BEFORE ? ARG_COMPARE_WARMUP :
                            state == ARG_COMPARE_IDLE ? ARG_COMPARE_IDLE : ARG_COMPARE_BASELINE_READY;
    }
}

static bool valid_snapshot(const ArgScopeSnapshot *snapshot)
{
    return snapshot && (snapshot->entries || snapshot->count == 0);
}

ArgResult arg_monitor_sample_at(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot,
                               uint64_t now_usec, const char *cgroup_root)
{
    if (!monitor || !valid_snapshot(snapshot) || !cgroup_root)
        return ARG_INVALID;

    bool conflict = cross_group_conflict(snapshot);
    size_t count = 0;
    Baseline *next = NULL;
    if (!conflict && snapshot->count != 0) {
        next = calloc(snapshot->count, sizeof *next);
        if (!next)
            return ARG_FAILED;
    }

    uint64_t elapsed = 0;
    if (monitor->sampled && now_usec > monitor->last_usec)
        elapsed = now_usec - monitor->last_usec;

    GroupSample groups[2] = {0};
    /* A conflicting sample keeps PID counts and publishes no resource data
     * or baselines. Recovery starts a fresh CPU interval for both groups.
     */
    int root = -1;
    if (conflict) {
        for (size_t i = 0; i < 2; ++i) {
            groups[i].metrics.cpu_percent.state = ARG_METRIC_UNAVAILABLE;
            groups[i].metrics.memory_mib.state = ARG_METRIC_UNAVAILABLE;
        }
    } else if (snapshot->count != 0) {
        root = open(cgroup_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }
    ArgResult result = ARG_OK;
    for (size_t i = 0; i < snapshot->count; ++i) {
        const ArgScope *scope = &snapshot->entries[i];
        if (!valid_group(scope->group) || !active(scope))
            continue;

        GroupSample *group = &groups[scope->group];
        if (scope->main_pid_confirmed && !already_running(snapshot, i))
            ++group->metrics.running;

        if (conflict)
            continue;
        if (!scope->owned_and_populated || !valid_path(scope->cgroup_path)) {
            group->metrics.cpu_percent.state = ARG_METRIC_UNAVAILABLE;
            group->metrics.memory_mib.state = ARG_METRIC_UNAVAILABLE;
            continue;
        }
        if (covered_scope(snapshot, i))
            continue;

        int fd = root < 0 ? -1 :
            openat(root, scope->cgroup_path + 1, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        uint64_t usage, bytes;
        bool cpu_ok = fd >= 0 && arg_metrics_read_cpu(fd, &usage);
        bool memory_ok = fd >= 0 && arg_metrics_read_memory(fd, &bytes);
        if (fd >= 0)
            close(fd);

        if (cpu_ok || memory_ok)
            ++group->metrics.monitored;
        if (memory_ok)
            group->memory_bytes += (double)bytes;
        else
            group->metrics.memory_mib.state = ARG_METRIC_UNAVAILABLE;

        if (!cpu_ok) {
            group->metrics.cpu_percent.state = ARG_METRIC_UNAVAILABLE;
            continue;
        }

        char *path = strdup(scope->cgroup_path);
        if (!path) {
            result = ARG_FAILED;
            break;
        }
        next[count++] = (Baseline){
            .instance = scope->instance,
            .group = scope->group,
            .generation = scope->scope_generation,
            .path = path,
            .usage_usec = usage
        };
        sample_cpu(monitor, scope, group, elapsed, usage);
    }
    if (root >= 0)
        close(root);
    if (result != ARG_OK) {
        free_baselines(next, count);
        return result;
    }

    record_comparison(monitor, groups, count, now_usec, elapsed);
    free_baselines(monitor->baselines, monitor->baseline_count);
    monitor->baselines = next;
    monitor->baseline_count = count;
    monitor->last_usec = now_usec;
    monitor->sampled = true;
    finish_groups(monitor, groups, elapsed);
    return ARG_OK;
}

ArgResult arg_monitor_poll_at(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot,
                             uint64_t now_usec, const char *cgroup_root)
{
    if (!monitor || !valid_snapshot(snapshot) || !cgroup_root)
        return ARG_INVALID;
    if (monitor->sampled && now_usec >= monitor->last_usec &&
        now_usec - monitor->last_usec < SAMPLE_INTERVAL_USEC)
        return ARG_BUSY;
    return arg_monitor_sample_at(monitor, snapshot, now_usec, cgroup_root);
}

ArgResult arg_monitor_sample(ArgMonitor *monitor, const ArgScopeSnapshot *snapshot)
{
    if (!monitor || !valid_snapshot(snapshot))
        return ARG_INVALID;

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return ARG_FAILED;
    uint64_t usec = (uint64_t)now.tv_sec * SAMPLE_INTERVAL_USEC +
                    (uint64_t)now.tv_nsec / 1000;
    return arg_monitor_poll_at(monitor, snapshot, usec, "/sys/fs/cgroup");
}
