#define _POSIX_C_SOURCE 200809L

#include "monitor_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char root[] = "/tmp/arg-monitor-XXXXXX";

static void file_path(char path[256], const char *scope, const char *file)
{
    int length = snprintf(path, 256, "%s%s%s", root, scope, file);
    assert(length > 0 && length < 256);
}

static void write_stat(const char *scope, const char *file, const char *value)
{
    char path[256];
    file_path(path, scope, file);
    FILE *stream = fopen(path, "w");
    assert(stream);
    assert(fputs(value, stream) >= 0);
    assert(fclose(stream) == 0);
}

static void create_scope(const char *scope, const char *cpu, const char *memory)
{
    char path[256];
    file_path(path, scope, "");
    assert(mkdir(path, 0700) == 0);
    write_stat(scope, "/cpu.stat", cpu);
    write_stat(scope, "/memory.current", memory);
}

static void remove_stat(const char *scope, const char *file)
{
    char path[256];
    file_path(path, scope, file);
    assert(unlink(path) == 0);
}

static void remove_scope(const char *scope)
{
    char path[256];
    remove_stat(scope, "/cpu.stat");
    remove_stat(scope, "/memory.current");
    file_path(path, scope, "");
    assert(rmdir(path) == 0);
}

static ArgGroupMetrics get(ArgMonitor *monitor, ArgGroupId group)
{
    ArgGroupMetrics metrics;
    assert(arg_monitor_get(monitor, group, &metrics) == ARG_OK);
    return metrics;
}

static void expect(ArgMetric metric, ArgMetricState state, double value)
{
    assert(metric.state == state);
    if (state == ARG_METRIC_VALID)
        assert(metric.value == value);
}

static void sample(ArgMonitor *monitor, ArgScopeSnapshot snapshot, uint64_t time)
{
    assert(arg_monitor_sample_at(monitor, &snapshot, time, root) == ARG_OK);
}

static ArgScope fixture_scope(uint64_t id, ArgGroupId group, const char *path)
{
    return (ArgScope){
        .instance = {{id, 0}}, .group = group, .state = ARG_INSTANCE_RUNNING,
        .main_pid_confirmed = true, .main_pid = (pid_t)id,
        .owned_and_populated = true, .cgroup_path = path, .scope_generation = 1
    };
}

static void expect_conflict(ArgMonitor *monitor, ArgGroupId group)
{
    ArgGroupMetrics metrics = get(monitor, group);
    assert(metrics.running == 1 && metrics.monitored == 0);
    expect(metrics.cpu_percent, ARG_METRIC_UNAVAILABLE, 0);
    expect(metrics.memory_mib, ARG_METRIC_UNAVAILABLE, 0);
    expect(metrics.cpu_share, ARG_METRIC_UNAVAILABLE, 0);
}

static void test_cross_group_conflict(const char *conflicting_path)
{
    ArgMonitor *monitor = arg_monitor_create();
    assert(monitor);
    ArgScope agent = fixture_scope(1, ARG_GROUP_AGENT, "/agent.scope");
    ArgScope app = fixture_scope(2, ARG_GROUP_APP, "/app.scope");
    ArgScope entries[] = {agent, app};
    ArgScopeSnapshot snapshot = {entries, 2};
    write_stat("/agent.scope", "/cpu.stat", "usage_usec 100\n");
    write_stat("/app.scope", "/cpu.stat", "usage_usec 100\n");
    sample(monitor, snapshot, 1000000);
    sample(monitor, snapshot, 2000000);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_percent, ARG_METRIC_VALID, 0);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_VALID, 0);

    entries[1].cgroup_path = conflicting_path;
    sample(monitor, snapshot, 3000000);
    expect_conflict(monitor, ARG_GROUP_AGENT);
    expect_conflict(monitor, ARG_GROUP_APP);

    entries[0] = entries[1];
    entries[1] = agent;
    sample(monitor, snapshot, 4000000);
    expect_conflict(monitor, ARG_GROUP_AGENT);
    expect_conflict(monitor, ARG_GROUP_APP);

    entries[0] = app;
    write_stat("/agent.scope", "/cpu.stat", "usage_usec 3000100\n");
    write_stat("/app.scope", "/cpu.stat", "usage_usec 1000100\n");
    sample(monitor, snapshot, 5000000);
    ArgGroupMetrics agent_metrics = get(monitor, ARG_GROUP_AGENT);
    ArgGroupMetrics app_metrics = get(monitor, ARG_GROUP_APP);
    assert(agent_metrics.monitored == 1 && app_metrics.monitored == 1);
    expect(agent_metrics.cpu_percent, ARG_METRIC_SAMPLING, 0);
    expect(app_metrics.cpu_percent, ARG_METRIC_SAMPLING, 0);
    expect(agent_metrics.cpu_share, ARG_METRIC_SAMPLING, 0);
    expect(app_metrics.cpu_share, ARG_METRIC_SAMPLING, 0);
    expect(agent_metrics.memory_mib, ARG_METRIC_VALID, 1.5);
    expect(app_metrics.memory_mib, ARG_METRIC_VALID, 2.0);

    write_stat("/agent.scope", "/cpu.stat", "usage_usec 4500100\n");
    write_stat("/app.scope", "/cpu.stat", "usage_usec 1500100\n");
    sample(monitor, snapshot, 6000000);
    agent_metrics = get(monitor, ARG_GROUP_AGENT);
    app_metrics = get(monitor, ARG_GROUP_APP);
    expect(agent_metrics.cpu_percent, ARG_METRIC_VALID, 150.0);
    expect(app_metrics.cpu_percent, ARG_METRIC_VALID, 50.0);
    expect(agent_metrics.cpu_share, ARG_METRIC_VALID, 75.0);
    expect(app_metrics.cpu_share, ARG_METRIC_VALID, 25.0);
    arg_monitor_destroy(monitor);
}

static void test_cadence_and_partial_metrics(void)
{
    ArgMonitor *monitor = arg_monitor_create();
    assert(monitor);
    ArgScope entries[] = {
        fixture_scope(1, ARG_GROUP_AGENT, "/agent.scope"),
        fixture_scope(2, ARG_GROUP_APP, "/app.scope")
    };
    ArgScopeSnapshot snapshot = {entries, 2};
    write_stat("/app.scope", "/cpu.stat", "usage_usec 100\n");
    sample(monitor, snapshot, 1000000);
    write_stat("/app.scope", "/cpu.stat", "usage_usec 500100\n");
    assert(arg_monitor_poll_at(monitor, &snapshot, 2000000, root) == ARG_OK);
    ArgGroupMetrics app = get(monitor, ARG_GROUP_APP);
    assert(app.running == 1 && app.monitored == 1);
    expect(app.cpu_percent, ARG_METRIC_VALID, 50.0);
    expect(app.cpu_share, ARG_METRIC_VALID, 100.0);
    expect(app.memory_mib, ARG_METRIC_VALID, 2.0);

    /* A throttled conflicting snapshot must not publish or clear baselines. */
    entries[1].cgroup_path = "/agent.scope";
    write_stat("/app.scope", "/cpu.stat", "usage_usec 750100\n");
    assert(arg_monitor_poll_at(monitor, &snapshot, 2999999, root) == ARG_BUSY);
    app = get(monitor, ARG_GROUP_APP);
    assert(app.running == 1 && app.monitored == 1);
    expect(app.cpu_percent, ARG_METRIC_VALID, 50.0);
    expect(app.cpu_share, ARG_METRIC_VALID, 100.0);
    expect(app.memory_mib, ARG_METRIC_VALID, 2.0);

    entries[1].cgroup_path = "/app.scope";
    entries[1].main_pid_confirmed = false;
    entries[1].state = ARG_INSTANCE_UNKNOWN;
    remove_stat("/app.scope", "/memory.current");
    write_stat("/app.scope", "/cpu.stat", "usage_usec 1500100\n");
    assert(arg_monitor_poll_at(monitor, &snapshot, 3000000, root) == ARG_OK);
    app = get(monitor, ARG_GROUP_APP);
    assert(app.running == 0 && app.monitored == 1);
    expect(app.cpu_percent, ARG_METRIC_VALID, 100.0);
    expect(app.cpu_share, ARG_METRIC_VALID, 100.0);
    expect(app.memory_mib, ARG_METRIC_UNAVAILABLE, 0);

    write_stat("/app.scope", "/memory.current", "2097152\n");
    write_stat("/app.scope", "/cpu.stat", "usage_usec 2000100\n");
    sample(monitor, snapshot, 4000000);
    app = get(monitor, ARG_GROUP_APP);
    expect(app.cpu_percent, ARG_METRIC_VALID, 50.0);
    expect(app.memory_mib, ARG_METRIC_VALID, 2.0);
    arg_monitor_destroy(monitor);
}

static void test_failed_managed_scope(void)
{
    ArgMonitor *monitor = arg_monitor_create();
    assert(monitor);
    ArgScope entry = fixture_scope(1, ARG_GROUP_AGENT, "/agent.scope");
    ArgScopeSnapshot snapshot = {&entry, 1};
    entry.state = ARG_INSTANCE_FAILED;
    write_stat("/agent.scope", "/cpu.stat", "usage_usec 100\n");
    sample(monitor, snapshot, 1000000);
    ArgGroupMetrics metrics = get(monitor, ARG_GROUP_AGENT);
    assert(metrics.running == 1 && metrics.monitored == 1);
    expect(metrics.memory_mib, ARG_METRIC_VALID, 1.5);

    entry.state = ARG_INSTANCE_CLEANUP_FAILED;
    entry.main_pid_confirmed = false;
    write_stat("/agent.scope", "/cpu.stat", "usage_usec 500100\n");
    sample(monitor, snapshot, 2000000);
    metrics = get(monitor, ARG_GROUP_AGENT);
    assert(metrics.running == 0 && metrics.monitored == 1);
    expect(metrics.cpu_percent, ARG_METRIC_VALID, 50);
    expect(metrics.memory_mib, ARG_METRIC_VALID, 1.5);

    entry.state = ARG_INSTANCE_UNKNOWN;
    entry.owned_and_populated = false;
    entry.cgroup_path = NULL;
    sample(monitor, snapshot, 3000000);
    metrics = get(monitor, ARG_GROUP_AGENT);
    assert(metrics.running == 0 && metrics.monitored == 0);
    expect(metrics.cpu_percent, ARG_METRIC_UNAVAILABLE, 0);
    expect(metrics.memory_mib, ARG_METRIC_UNAVAILABLE, 0);
    expect(metrics.cpu_share, ARG_METRIC_UNAVAILABLE, 0);

    entry.state = ARG_INSTANCE_STOPPING;
    sample(monitor, snapshot, 4000000);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_percent, ARG_METRIC_VALID, 0);
    arg_monitor_destroy(monitor);
}

static void compare_sample(ArgMonitor *monitor, ArgScopeSnapshot snapshot, unsigned second,
                           unsigned agent_usage, unsigned app_usage)
{
    char stat[64];
    snprintf(stat, sizeof stat, "usage_usec %u\n", agent_usage);
    write_stat("/agent.scope", "/cpu.stat", stat);
    snprintf(stat, sizeof stat, "usage_usec %u\n", app_usage);
    write_stat("/app.scope", "/cpu.stat", stat);
    sample(monitor, snapshot, (uint64_t)second * 1000000);
}

static void test_comparison_sampling_boundaries(void)
{
    ArgMonitor *monitor = arg_monitor_create();
    assert(monitor);
    ArgScope entries[] = {fixture_scope(1, ARG_GROUP_AGENT, "/agent.scope"),
                          fixture_scope(2, ARG_GROUP_APP, "/app.scope")};
    ArgScopeSnapshot snapshot = {entries, 2};
    ArgWeights balanced = {100, 100}, to_app = {100, 400};
    arg_monitor_observe_weights(monitor, &balanced);
    /* Nine 1.2s intervals cover 10.8s. An interval count alone is insufficient. */
    write_stat("/app.scope", "/cpu.stat", "usage_usec 200\n");
    for (unsigned i = 0; i <= 9; ++i) {
        char counter[48];
        snprintf(counter, sizeof counter, "usage_usec %u\n", 50 + i);
        write_stat("/agent.scope", "/cpu.stat", counter);
        sample(monitor, snapshot, i * UINT64_C(1200000));
    }
    arg_monitor_observe_weights(monitor, &to_app);
    ArgWeightComparison result = arg_monitor_comparison(monitor);
    assert(result.state == ARG_COMPARE_COLLECTING && result.before.seconds == 10.8);
    assert(result.before.agent_share == 100);
    for (unsigned i = 10; i <= 19; ++i)
        sample(monitor, snapshot, i * UINT64_C(1200000));
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_IDLE);
    for (unsigned t = 24; t <= 34; ++t)
        compare_sample(monitor, snapshot, t, 100 + t, 200 + t);
    arg_monitor_observe_weights(monitor, NULL);
    for (unsigned t = 35; t <= 38; ++t)
        compare_sample(monitor, snapshot, t, 100 + t, 200 + t);
    arg_monitor_observe_weights(monitor, &balanced);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_SHORT_BEFORE);
    for (unsigned t = 39; t <= 49; ++t)
        compare_sample(monitor, snapshot, t, 100 + t, 200 + t);
    assert(arg_monitor_comparison(monitor).baseline_ready);
    arg_monitor_observe_weights(monitor, &to_app);
    compare_sample(monitor, snapshot, 50, 5, 250); /* Counter reset at the boundary. */
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_DATA_GAP);
    arg_monitor_destroy(monitor);
}

static void test_weight_comparison(void)
{
    ArgMonitor *monitor = arg_monitor_create();
    assert(monitor);
    ArgScope entries[] = {fixture_scope(1, ARG_GROUP_AGENT, "/agent.scope"),
                          fixture_scope(2, ARG_GROUP_APP, "/app.scope")};
    ArgScopeSnapshot snapshot = {entries, 2};
    ArgWeights balanced = {100, 100}, to_app = {100, 400};
    arg_monitor_observe_weights(monitor, &balanced);
    /* A single busy second and nine idle seconds. The window uses total
     * CPU time, including the zero deltas, not an average of percentages. */
    compare_sample(monitor, snapshot, 0, 0, 0);
    for (unsigned t = 1; t <= 10; ++t)
        compare_sample(monitor, snapshot, t, 300, 100);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_BASELINE_READY);
    arg_monitor_observe_weights(monitor, &balanced);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_BASELINE_READY);
    arg_monitor_observe_weights(monitor, NULL);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_POLICY_UNKNOWN);
    /* Neither the pending sample nor the interval containing confirmation
     * belongs to the before or after measurement. */
    compare_sample(monitor, snapshot, 11, 1500, 1100);
    arg_monitor_observe_weights(monitor, &to_app);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_COLLECTING);
    for (unsigned t = 12; t <= 21; ++t) {
        compare_sample(monitor, snapshot, t, 1500 + t, 1100 + 3 * t);
        assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_COLLECTING);
    }
    compare_sample(monitor, snapshot, 22, 1522, 1166);
    ArgWeightComparison result = arg_monitor_comparison(monitor);
    assert(result.state == ARG_COMPARE_READY && result.before.seconds == 10 && result.after.seconds == 10);
    assert(result.before.agent_share == 75 && result.after.agent_share == 25);
    assert(result.previous.app == 100 && result.current.app == 400);

    arg_monitor_observe_weights(monitor, &balanced);
    compare_sample(monitor, snapshot, 23, 1522, 1166);
    arg_monitor_observe_weights(monitor, &to_app);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_SHORT_BEFORE);
    for (unsigned t = 24; t <= 34; ++t)
        compare_sample(monitor, snapshot, t, 1522, 1166);
    arg_monitor_observe_weights(monitor, &balanced);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_IDLE);
    for (unsigned t = 35; t <= 45; ++t)
        compare_sample(monitor, snapshot, t, 1522 + t, 1166 + t);
    arg_monitor_observe_weights(monitor, &to_app);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_COLLECTING);
    ++entries[0].scope_generation;
    compare_sample(monitor, snapshot, 46, 1570, 1215);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_TARGET_CHANGED);
    remove_stat("/app.scope", "/cpu.stat");
    sample(monitor, snapshot, 47000000);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_DATA_GAP);
    compare_sample(monitor, (ArgScopeSnapshot){entries, 1}, 48, 1600, 1230);
    assert(arg_monitor_comparison(monitor).state == ARG_COMPARE_NEED_GROUPS);
    arg_monitor_destroy(monitor);
}

int main(void)
{
    assert(mkdtemp(root));
    create_scope("/agent.scope", "user_usec 5\nusage_usec 100\n", "1572864\n");
    create_scope("/agent.scope/child", "usage_usec 100\n", "1048576\n");
    create_scope("/app.scope", "usage_usec 500\n", "2097152\n");
    create_scope("/gone.scope", "usage_usec 900\n", "4194304\n");
    create_scope("/agent.scope-extra", "usage_usec 200\n", "524288\n");

    char agent_path[] = "/agent.scope";
    ArgScope scopes[] = {
        { .instance = {{1, 0}}, .group = ARG_GROUP_AGENT,
          .state = ARG_INSTANCE_UNKNOWN, .owned_and_populated = true,
          .cgroup_path = agent_path, .scope_generation = 1 },
        { .instance = {{2, 0}}, .group = ARG_GROUP_APP,
          .state = ARG_INSTANCE_RUNNING, .main_pid_confirmed = true,
          .main_pid = 200, .owned_and_populated = true,
          .cgroup_path = "/app.scope", .scope_generation = 1 },
        { .instance = {{3, 0}}, .group = ARG_GROUP_AGENT,
          .state = ARG_INSTANCE_UNKNOWN, .owned_and_populated = true,
          .cgroup_path = "/agent.scope/child", .scope_generation = 1 },
        { .instance = {{4, 0}}, .group = ARG_GROUP_AGENT,
          .state = ARG_INSTANCE_EXITED, .main_pid_confirmed = true,
          .owned_and_populated = true, .cgroup_path = "/gone.scope" },
        { .instance = {{5, 0}}, .group = ARG_GROUP_AGENT,
          .state = ARG_INSTANCE_STOPPING, .main_pid_confirmed = true,
          .owned_and_populated = true, .cgroup_path = "/gone.scope" },
        { .instance = {{6, 0}}, .group = ARG_GROUP_AGENT,
          .state = ARG_INSTANCE_UNKNOWN, .owned_and_populated = true,
          .cgroup_path = "/agent.scope-extra" },
        { .instance = {{0, 0}} }
    };
    scopes[6] = scopes[0];
    ArgScopeSnapshot snapshot = { scopes, sizeof scopes / sizeof scopes[0] };
    ArgMonitor *monitor = arg_monitor_create();
    assert(monitor);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_percent, ARG_METRIC_UNAVAILABLE, 0);

    sample(monitor, snapshot, 1000000);
    ArgGroupMetrics agent = get(monitor, ARG_GROUP_AGENT);
    assert(agent.running == 0 && agent.monitored == 2);
    expect(agent.cpu_percent, ARG_METRIC_SAMPLING, 0);
    expect(agent.cpu_share, ARG_METRIC_SAMPLING, 0);
    expect(agent.memory_mib, ARG_METRIC_VALID, 2.0);

    /* The original path buffer no longer contains the sampled path. */
    agent_path[1] = 'x';
    scopes[0].cgroup_path = "/agent.scope";
    scopes[6] = scopes[0];
    write_stat("/agent.scope", "/cpu.stat", "usage_usec 3000100\n");
    write_stat("/agent.scope/child", "/cpu.stat", "usage_usec 1000100\n");
    write_stat("/app.scope", "/cpu.stat", "usage_usec 1000500\n");
    sample(monitor, snapshot, 2500000);
    agent = get(monitor, ARG_GROUP_AGENT);
    ArgGroupMetrics app = get(monitor, ARG_GROUP_APP);
    assert(agent.running == 0 && agent.monitored == 2);
    assert(app.running == 1 && app.monitored == 1);
    expect(agent.cpu_percent, ARG_METRIC_VALID, 200.0);
    expect(agent.cpu_share, ARG_METRIC_VALID, 75.0);
    expect(agent.memory_mib, ARG_METRIC_VALID, 2.0);
    expect(app.cpu_share, ARG_METRIC_VALID, 25.0);

    sample(monitor, snapshot, 3500000);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_percent, ARG_METRIC_VALID, 0);
    expect(get(monitor, ARG_GROUP_APP).cpu_share, ARG_METRIC_IDLE, 0);

    ++scopes[0].scope_generation;
    scopes[6] = scopes[0];
    sample(monitor, snapshot, 4500000);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_percent, ARG_METRIC_SAMPLING, 0);
    write_stat("/agent.scope", "/cpu.stat", "usage_usec 3500100\n");
    sample(monitor, snapshot, 5500000);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_percent, ARG_METRIC_VALID, 50.0);
    write_stat("/agent.scope", "/cpu.stat", "usage_usec 1\n");
    sample(monitor, snapshot, 6500000);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_percent, ARG_METRIC_SAMPLING, 0);
    sample(monitor, snapshot, 6500000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_SAMPLING, 0);
    sample(monitor, snapshot, 7500000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_VALID, 0);
    sample(monitor, snapshot, 7000000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_SAMPLING, 0);

    remove_stat("/app.scope", "/cpu.stat");
    sample(monitor, snapshot, 8500000);
    app = get(monitor, ARG_GROUP_APP);
    assert(app.running == 1 && app.monitored == 1);
    expect(app.cpu_percent, ARG_METRIC_UNAVAILABLE, 0);
    expect(app.memory_mib, ARG_METRIC_VALID, 2.0);
    expect(get(monitor, ARG_GROUP_AGENT).cpu_share, ARG_METRIC_UNAVAILABLE, 0);

    write_stat("/app.scope", "/cpu.stat", "usage_usec 18446744073709551616\n");
    write_stat("/app.scope", "/memory.current", "-1\n");
    sample(monitor, snapshot, 9500000);
    app = get(monitor, ARG_GROUP_APP);
    assert(app.running == 1 && app.monitored == 0);
    expect(app.cpu_percent, ARG_METRIC_UNAVAILABLE, 0);
    expect(app.memory_mib, ARG_METRIC_UNAVAILABLE, 0);

    write_stat("/app.scope", "/cpu.stat", "usage_usec 2000500\n");
    write_stat("/app.scope", "/memory.current", "2097152\n");
    sample(monitor, snapshot, 10500000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_SAMPLING, 0);
    sample(monitor, snapshot, 11500000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_VALID, 0);

    scopes[1].state = ARG_INSTANCE_EXITED;
    sample(monitor, snapshot, 12500000);
    app = get(monitor, ARG_GROUP_APP);
    assert(app.running == 0 && app.monitored == 0);
    expect(app.cpu_percent, ARG_METRIC_VALID, 0);
    expect(app.memory_mib, ARG_METRIC_VALID, 0);

    scopes[1].state = ARG_INSTANCE_RUNNING;
    sample(monitor, snapshot, 13500000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_SAMPLING, 0);
    ++scopes[1].instance.words[1];
    sample(monitor, snapshot, 14500000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_SAMPLING, 0);
    scopes[1].cgroup_path = "/gone.scope";
    sample(monitor, snapshot, 15500000);
    expect(get(monitor, ARG_GROUP_APP).cpu_percent, ARG_METRIC_SAMPLING, 0);
    expect(get(monitor, ARG_GROUP_APP).memory_mib, ARG_METRIC_VALID, 4.0);

    scopes[1].owned_and_populated = false;
    sample(monitor, snapshot, 16500000);
    app = get(monitor, ARG_GROUP_APP);
    assert(app.running == 1 && app.monitored == 0);
    expect(app.cpu_percent, ARG_METRIC_UNAVAILABLE, 0);
    expect(app.memory_mib, ARG_METRIC_UNAVAILABLE, 0);

    sample(monitor, (ArgScopeSnapshot){0}, 17500000);
    agent = get(monitor, ARG_GROUP_AGENT);
    expect(agent.cpu_percent, ARG_METRIC_VALID, 0);
    expect(agent.memory_mib, ARG_METRIC_VALID, 0);
    expect(agent.cpu_share, ARG_METRIC_IDLE, 0);
    arg_monitor_destroy(monitor);

    test_cross_group_conflict("/agent.scope");
    test_cross_group_conflict("/agent.scope/child");
    test_cadence_and_partial_metrics();
    test_failed_managed_scope();
    test_weight_comparison();
    test_comparison_sampling_boundaries();

    remove_scope("/agent.scope/child");
    remove_scope("/agent.scope");
    remove_scope("/agent.scope-extra");
    remove_scope("/app.scope");
    remove_scope("/gone.scope");
    assert(rmdir(root) == 0);
    return 0;
}
