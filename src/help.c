#include "screens_internal.h"

static const struct {
    const char *title;
    const char *description;
    const char *lines[5];
} topics[] = {
    {"Run", "How to launch managed programs", {
        "Choose Agent or App, then choose a program. The Registry shows whether it is installed and Ready.",
        "MVP Run supports Codex CLI and Google Chrome. Claude and VS Code are discovery only.",
        "Detected executable shows the Linux path found by Registry, including installations outside PATH.",
        "ARG opens Agents in xterm and needs X11. Codex CLI itself can run in a plain terminal.",
        "If GUI checks fail, reopen ARG from a terminal in the active desktop session. Check xterm and the reported probe tool.",
    }},
    {"Weight", "Understand CPU allocation policies", {
        "Choose a preset or edit the Agent percentage in Custom. The App percentage is the remainder.",
        "Left and Right adjust the draft from 1% to 99%. The header shows the draft ratio.",
        "Up and Down choose Apply or Cancel. Enter confirms the choice. Esc discards the draft.",
        "Desired is the saved policy. Applied is the last verified kernel value for each group.",
    }},
    {"Monitor", "Understand group resource statistics", {
        "All Groups shows both group readings. Agent Group and App Group show one group each.",
        "Running counts confirmed main processes. Monitored counts scopes with readable measurements.",
        "CPU Usage can exceed 100%. Observed CPU Share compares the groups over the same interval.",
        "Warm-up means the next sample is needed. Unavailable means a reading could not be confirmed.",
    }},
    {"Stop", "How program termination works", {
        "Choose the managed instance by its execution ID, then confirm. Cancel is selected initially.",
        "The confirmation closes if its instance disappears or termination is confirmed.",
        "An accepted Stop request is followed by Controller updates about actual termination.",
    }},
    {"Exit", "Understand safe exit options", {
        "Stop All and Exit waits for confirmed termination. Keep Programs requires backend support.",
        "Cancel returns to Main. A failed exit shows the reason and can be retried.",
    }},
    {"Installation and Setup", "Manage required applications", {
        "Setup requires automatic installation support. Install programs separately for the MVP.",
        "xterm is a separate dependency for Agents. License, system package and VS Code fallback approvals are separate.",
        "The host terminal handles authentication. Retry starts a new installation request with fresh approvals.",
    }},
    {"Keyboard and Display", "Navigation and responsive layout", {
        "Arrow keys move the selection. Enter opens or confirms it. Esc goes back.",
        "Page Up and Page Down scroll content. Outside Custom Weight, Home and End jump to the first or last item.",
        "On the main menu, Page Up and Page Down scroll the Activity Log. The last log page follows new events.",
    }},
    {"About ARG", "Project and system information", {
        "Agent Resource Governor",
        "Kyungpook National University ELEC462 System Programming. C11, Linux cgroup v2, "
        "systemd user manager, sd-bus and ncursesw.",
        "Designed for Ubuntu 24.04 LTS on Linux, VM or WSL2 with systemd and a Linux GUI display.",
    }},
};

_Static_assert(sizeof(topics) / sizeof(*topics) ==
               sizeof(((Screens *)0)->help_topic_nav) / sizeof(ScreenNav), "Help topic count");

void screens_help_view(const Screens *ui, ScreenView *view)
{
    if (ui->page == SCREEN_HELP) {
        for (size_t i = 0; i < sizeof(topics) / sizeof(*topics); ++i)
            screen_choice(view, topics[i].title, topics[i].description);
        screen_back(view, "Return to main menu");
        return;
    }
    screen_heading(view, topics[ui->help_topic].title);
    for (size_t i = 0; i < sizeof(topics[0].lines) / sizeof(*topics[0].lines); ++i)
        screen_text(view, topics[ui->help_topic].lines[i]);
    if (view->separate_menu)
        screen_back(view, "Return to help topics");
}

void screens_help_action(Screens *ui, bool back)
{
    size_t choice = ui->nav[SCREEN_HELP].choice;
    if (ui->page == SCREEN_HELP_TOPIC) {
        screen_open(ui, SCREEN_HELP);
    } else if (back || choice >= sizeof(topics) / sizeof(*topics)) {
        screen_open(ui, SCREEN_MAIN);
    } else {
        ui->help_topic = choice;
        screen_open(ui, SCREEN_HELP_TOPIC);
    }
}
