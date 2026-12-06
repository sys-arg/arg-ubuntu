#include <inttypes.h>
#include <stdio.h>

#include "screens_internal.h"

static void format_metric(char *out, size_t length, ArgMetric metric, const char *unit)
{
    switch (metric.state) {
    case ARG_METRIC_VALID: snprintf(out, length, "%.1f%s", metric.value, unit); break;
    case ARG_METRIC_SAMPLING: snprintf(out, length, "Warm-up"); break;
    case ARG_METRIC_IDLE: snprintf(out, length, "Idle / N/A"); break;
    case ARG_METRIC_UNAVAILABLE: snprintf(out, length, "Unavailable"); break;
    default: snprintf(out, length, "Unknown"); break;
    }
}

static void show_group(ScreenView *view, const char *group, const ArgGroupMetrics *metrics,
                       const ArgWeightSliceView *weight, bool table, bool both)
{
    char cpu[32], share[32], memory[32], applied[24];
    format_metric(cpu, sizeof(cpu), metrics->cpu_percent, "%");
    format_metric(share, sizeof(share), metrics->cpu_share, "%");
    format_metric(memory, sizeof(memory), metrics->memory_mib, " MiB");
    if (weight->applied_known)
        snprintf(applied, sizeof(applied), "%" PRIu64, weight->applied);
    else
        snprintf(applied, sizeof(applied), "Unknown");
    if (table) {
        char counts[64];
        snprintf(counts, sizeof(counts), "%zu running / %zu monitored",
                 metrics->running, metrics->monitored);
        screen_line(view, "%-7s %-25s %-12s %-14s %s", group, counts, cpu, memory, applied);
        return;
    }
    screen_line(view, "%s | %zu running / %zu monitored", group, metrics->running, metrics->monitored);
    screen_line(view, "Applied CPUWeight: %s", applied);
    screen_line(view, "CPU Usage: %s | Active Memory: %s", cpu, memory);
    if (!both)
        screen_line(view, "Observed CPU Share: %s", share);
}

void screens_monitor_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    bool both = ui->page == SCREEN_ALL_GROUPS;
    if (ui->page == SCREEN_MONITOR) {
        screen_choice(view, "All Groups", "Monitor Agent and App together");
        screen_choice(view, "Agent Group", "Monitor AI agent resources");
        screen_choice(view, "App Group", "Monitor desktop app resources");
        screen_back(view, "Return to main menu");
        return;
    }
    const ArgPolicyWeightView *weight = &snapshot->weight;
    bool table = both && view->columns >= 76;
    screen_heading(view, both ? "LIVE RESOURCE USAGE" :
                   ui->page == SCREEN_AGENT_GROUP ? "AGENT GROUP MONITOR" : "APP GROUP MONITOR");
    screen_line(view, "%s | Refresh: ~1 second", weight->desired_known ?
                screen_weight_name(weight->desired_selection.mode) : "Policy unknown");
    if (weight->desired_known) {
        unsigned ratio = screen_agent_ratio(weight);
        screen_line(view, "Configured Weight Ratio: Agent %u%% / App %u%%", ratio, 100 - ratio);
    }
    if (table)
        screen_line(view, "%-7s %-25s %-12s %-14s %s", "Group", "Running / Monitored",
                    "CPU Usage", "Active Memory", "Weight");
    if (both || ui->page == SCREEN_AGENT_GROUP)
        show_group(view, "Agent", &snapshot->agent_metrics, &weight->agent, table, both);
    if (both || ui->page == SCREEN_APP_GROUP)
        show_group(view, "App", &snapshot->app_metrics, &weight->app, table, both);
    if (both) {
        char agent[32], app[32];
        format_metric(agent, sizeof(agent), snapshot->agent_metrics.cpu_share, "%");
        format_metric(app, sizeof(app), snapshot->app_metrics.cpu_share, "%");
        screen_line(view, "Observed CPU Share: Agent %s / App %s", agent, app);
    }
    screen_text(view, "CPU Usage: 100% = one logical CPU. Weight applies during contention.");
    if (view->separate_menu)
        screen_back(view, "Return to monitor selection");
}

void screens_monitor_action(Screens *ui, bool back)
{
    static const ScreenPage pages[] = {SCREEN_ALL_GROUPS, SCREEN_AGENT_GROUP, SCREEN_APP_GROUP};
    size_t choice = ui->nav[SCREEN_MONITOR].choice;
    if (ui->page != SCREEN_MONITOR)
        screen_open(ui, SCREEN_MONITOR);
    else if (back || choice >= sizeof(pages) / sizeof(*pages))
        screen_open(ui, SCREEN_MAIN);
    else
        screen_open(ui, pages[choice]);
}
