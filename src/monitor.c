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

struct ArgMonitor {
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
