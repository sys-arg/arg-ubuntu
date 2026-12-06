#include <curses.h>
#include <inttypes.h>
#include <stdio.h>

#include "screens_internal.h"

static const char *const weight_names[] = {
    [ARG_WEIGHT_TO_APP] = "Weight to App",
    [ARG_WEIGHT_TO_AGENT] = "Weight to Agent",
    [ARG_WEIGHT_BALANCED] = "Balanced",
    [ARG_WEIGHT_CUSTOM] = "Custom",
};

static const ArgWeightMode choices[] = {
    ARG_WEIGHT_TO_APP, ARG_WEIGHT_TO_AGENT, ARG_WEIGHT_BALANCED, ARG_WEIGHT_CUSTOM,
};

const char *screen_weight_name(ArgWeightMode mode)
{
    return weight_names[mode];
}

const char *screen_weight_verification(ArgWeightVerification verification)
{
    static const char *const names[] = {"Pending", "Applied", "Mismatch"};
    return names[verification];
}

void screen_ratio_bar(char bar[101], int width, unsigned agent)
{
    if (width < 3)
        width = 3;
    if (width > 100)
        width = 100;
    int divider = 1 + (width - 3) * (int)agent / 100;
    bar[0] = '[';
    for (int i = 1; i < width - 1; ++i)
        bar[i] = i == divider ? '|' : '=';
    bar[width - 1] = ']';
    bar[width] = '\0';
}

static void slice_view(ScreenView *view, const char *group, const ArgWeightSliceView *slice)
{
    static const char *const update[] = {"None", "Unchanged", "Requested", "Changed", "Failed"};
    static const char *const rollback[] = {"None", "Pending", "Verified", "Failed"};
    if (slice->applied_known)
        screen_line(view, "%s applied: %" PRIu64, group, slice->applied);
    else
        screen_line(view, "%s applied: Unknown", group);
    screen_line(view, "%s update: %s / Rollback: %s", group, update[slice->update],
                rollback[slice->rollback]);
    screen_error(view, "Apply reason", slice->update_error);
    screen_error(view, "Verification reason", slice->verify_error);
    screen_error(view, "Rollback reason", slice->rollback_error);
}

void screens_weight_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    const ArgPolicyWeightView *weight = &snapshot->weight;
    static const char *const descriptions[] = {
        "Agent 20% / App 80%", "Agent 80% / App 20%", "Agent 50% / App 50%",
        "Set the relative CPU weight",
    };

    if (ui->page == SCREEN_CUSTOM) {
        screen_line(view, "Draft: Agent %u%% / App %u%%", ui->draft_agent, 100 - ui->draft_agent);
        if (view->separate_menu) {
            char bar[101];
            screen_ratio_bar(bar, (int)view->columns, ui->draft_agent);
            screen_text(view, bar);
            screen_choice(view, "Apply", "Enter to apply the draft CPU weights");
            screen_choice(view, "Cancel", "Esc to return without applying");
        }
        screen_line(view, "Agent CPUWeight %u | App CPUWeight %u",
                    5 * ui->draft_agent, 5 * (100 - ui->draft_agent));
        screen_text(view, "Relative CPU priority under contention.");
    } else {
        for (size_t i = 0; i < sizeof(choices) / sizeof(*choices); ++i)
            screen_choice(view, weight_names[choices[i]], descriptions[i]);
        screen_back(view, "Return to main menu");
    }
    screen_request(view, "Weight request", &snapshot->weight_request, ui->weight_id);
    if (weight->desired_known) {
        screen_line(view, "Desired: %s (Agent %" PRIu64 " / App %" PRIu64 ")",
                    weight_names[weight->desired_selection.mode], weight->desired.agent,
                    weight->desired.app);
    } else {
        screen_text(view, "Desired: Unknown");
    }
    screen_line(view, "Verification: %s", screen_weight_verification(weight->verification));
    slice_view(view, "Agent", &weight->agent);
    slice_view(view, "App", &weight->app);
}

static bool apply(Screens *ui, const ArgTuiSnapshot *snapshot, const ArgTuiController *ctl,
                  ArgWeightMode mode, unsigned agent)
{
    if (screen_pending(&snapshot->weight_request, ui->weight_id)) {
        ui->input_result = ARG_BUSY;
        return false;
    }
    ArgControllerRequest request = {
        .kind = ARG_CTL_APPLY_WEIGHT,
        .data.weight = {.mode = mode, .custom_agent_percent = agent},
    };
    return screen_submit(ui, ctl, request, &ui->weight_id);
}

unsigned screen_agent_ratio(const ArgPolicyWeightView *weight)
{
    if (!weight->desired_known)
        return 50;
    switch (weight->desired_selection.mode) {
    case ARG_WEIGHT_TO_APP: return 20;
    case ARG_WEIGHT_TO_AGENT: return 80;
    case ARG_WEIGHT_CUSTOM:
        if (weight->desired_selection.custom_agent_percent >= 1 &&
            weight->desired_selection.custom_agent_percent <= 99)
            return weight->desired_selection.custom_agent_percent;
        break;
    case ARG_WEIGHT_BALANCED:
        break;
    }
    return 50;
}

void screens_weight_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                           const ArgTuiController *ctl, int key)
{
    if (ui->page == SCREEN_CUSTOM) {
        if (key == 27) {
            screen_open(ui, SCREEN_WEIGHT);
        } else if (screen_enter(key)) {
            if (apply(ui, snapshot, ctl, ARG_WEIGHT_CUSTOM, ui->draft_agent))
                screen_open(ui, SCREEN_WEIGHT);
        } else if (key == KEY_UP || key == KEY_RIGHT) {
            if (ui->draft_agent < 99)
                ++ui->draft_agent;
        } else if (key == KEY_DOWN || key == KEY_LEFT) {
            if (ui->draft_agent > 1)
                --ui->draft_agent;
        } else {
            return;
        }
        if (!screen_enter(key))
            ui->input_result = ARG_OK;
        if (key == KEY_UP || key == KEY_RIGHT || key == KEY_DOWN || key == KEY_LEFT)
            ui->nav[SCREEN_CUSTOM] = (ScreenNav){0};
        return;
    }

    size_t choice = ui->nav[SCREEN_WEIGHT].choice;
    if (key == 27 || choice >= sizeof(choices) / sizeof(*choices)) {
        screen_open(ui, SCREEN_MAIN);
    } else if (choices[choice] == ARG_WEIGHT_CUSTOM) {
        ui->draft_agent = screen_agent_ratio(&snapshot->weight);
        ui->nav[SCREEN_CUSTOM] = (ScreenNav){0};
        screen_open(ui, SCREEN_CUSTOM);
    } else {
        apply(ui, snapshot, ctl, choices[choice], 0);
    }
}
