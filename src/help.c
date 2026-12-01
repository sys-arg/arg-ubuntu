#include "screens_internal.h"

static const struct {
    const char *title;
    const char *lines[5];
} topics[] = {
    {"Run", {
        "Choose Agent or App, then choose a program. The Registry shows whether it is installed and Ready.",
        "If a program is missing, confirm installation. The Controller resumes Run once it verifies Ready.",
    }},
    {"Weight", {
        "Choose a preset or edit the Agent percentage in Custom. The App percentage is the remainder.",
        "Arrows adjust the draft from 1% to 99%. Enter submits it and Esc discards it.",
        "Desired is the saved policy. Applied is the last verified kernel value for each group.",
    }},
    {"Monitor", {
        "All Groups shows both group readings. Agent Group and App Group show one group each.",
        "Running counts confirmed main processes. Monitored counts scopes with readable measurements.",
        "CPU Usage can exceed 100%. Observed CPU Share compares the groups over the same interval.",
        "Warm-up means the next sample is needed. Unavailable means a reading could not be confirmed.",
    }},
    {"Stop", {
        "Choose the managed instance by its execution ID, then confirm. Cancel is selected initially.",
        "The confirmation closes if its instance disappears or termination is confirmed.",
        "An accepted Stop request is followed by Controller updates about actual termination.",
    }},
    {"Exit", {
        "Keep Programs leaves managed programs running. Stop All and Exit waits for confirmed termination.",
        "Cancel returns to Main. A failed exit shows the reason and can be retried.",
    }},
    {"Installation", {
        "Setup can install all eligible targets, install selected programs, or continue with the current setup.",
        "xterm is a separate dependency for Agents. License, system package and VS Code fallback approvals are separate.",
        "The host terminal handles authentication. Retry starts a new installation request with fresh approvals.",
    }},
    {"Keys and Activity Log", {
        "Arrow keys move the selection. Enter opens or confirms it. Esc goes back.",
        "Page Up and Page Down scroll content. Home and End go to the first or last item.",
        "On Main, Page Up and Page Down scroll the Activity Log. The last page follows new events.",
    }},
};

_Static_assert(sizeof(topics) / sizeof(*topics) ==
               sizeof(((Screens *)0)->help_topic_nav) / sizeof(ScreenNav), "Help topic count");

void screens_help_view(const Screens *ui, ScreenView *view)
{
    if (ui->page == SCREEN_HELP) {
        for (size_t i = 0; i < sizeof(topics) / sizeof(*topics); ++i)
            screen_choice(view, topics[i].title);
        screen_choice(view, "Back");
        return;
    }
    screen_text(view, topics[ui->help_topic].title);
    for (size_t i = 0; i < sizeof(topics[0].lines) / sizeof(*topics[0].lines); ++i)
        screen_text(view, topics[ui->help_topic].lines[i]);
    screen_text(view, "Esc or Enter: Back");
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
