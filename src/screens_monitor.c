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
                       bool table)
{
    char cpu[32], share[32], memory[32];
    format_metric(cpu, sizeof(cpu), metrics->cpu_percent, "%");
    format_metric(share, sizeof(share), metrics->cpu_share, "%");
    format_metric(memory, sizeof(memory), metrics->memory_mib, " MiB");
    if (table) {
        char counts[64];
        snprintf(counts, sizeof(counts), "%zu running / %zu monitored",
                 metrics->running, metrics->monitored);
        screen_line(view, "%-6s %-25s %-12s %-18s %s", group, counts, cpu, share, memory);
        return;
    }
    screen_line(view, "%s: %zu running / %zu monitored", group, metrics->running, metrics->monitored);
    screen_line(view, "CPU Usage: %s", cpu);
    screen_line(view, "Observed CPU Share: %s", share);
    screen_line(view, "Memory: %s", memory);
}

void screens_monitor_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    bool both = ui->page == SCREEN_ALL_GROUPS;
    if (ui->page == SCREEN_MONITOR) {
        screen_choice(view, "All Groups");
        screen_choice(view, "Agent Group");
        screen_choice(view, "App Group");
        screen_choice(view, "Back");
        return;
    }
    bool table = both && view->columns >= 78;
    if (table)
        screen_line(view, "%-6s %-25s %-12s %-18s %s", "Group", "Running / Monitored",
                    "CPU Usage", "Observed CPU Share", "Memory MiB");
    if (both || ui->page == SCREEN_AGENT_GROUP)
        show_group(view, "Agent", &snapshot->agent_metrics, table);
    if (both || ui->page == SCREEN_APP_GROUP)
        show_group(view, "App", &snapshot->app_metrics, table);
    screen_text(view, "Esc or Enter: Back");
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
