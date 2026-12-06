#include <inttypes.h>
#include <stdio.h>

#include "screens_internal.h"

static bool same_id(ArgInstanceId a, ArgInstanceId b)
{
    return a.words[0] == b.words[0] && a.words[1] == b.words[1];
}

static const ArgInstanceView *instance_at(const ArgTuiSnapshot *snapshot, size_t index)
{
    for (size_t i = 0; i < snapshot->instance_count; ++i) {
        if (!snapshot->instances[i].termination_confirmed && index-- == 0)
            return &snapshot->instances[i];
    }
    return NULL;
}

static const ArgInstanceView *find_instance(const Screens *ui, const ArgTuiSnapshot *snapshot,
                                           size_t *row)
{
    *row = 0;
    for (size_t i = 0; i < snapshot->instance_count; ++i) {
        const ArgInstanceView *instance = &snapshot->instances[i];
        if (instance->termination_confirmed)
            continue;
        if (ui->stop_target_set && same_id(ui->stop_target, instance->id))
            return instance;
        ++*row;
    }
    return NULL;
}

void screens_stop_focus(Screens *ui, const ArgTuiSnapshot *snapshot)
{
    const ArgInstanceView *instance = instance_at(snapshot, ui->nav[SCREEN_STOP].choice);
    ui->stop_target_set = instance != NULL;
    ui->stop_at_back = !instance;
    if (instance)
        ui->stop_target = instance->id;
}

bool screens_stop_sync(Screens *ui, const ArgTuiSnapshot *snapshot)
{
    if (ui->page != SCREEN_STOP && ui->page != SCREEN_STOP_CONFIRM)
        return false;
    ScreenNav *nav = &ui->nav[SCREEN_STOP];
    size_t row;
    if (find_instance(ui, snapshot, &row)) {
        nav->choice = row;
        return false;
    }
    if (ui->stop_target_set) {
        ui->stop_target_set = false;
        ui->stop_at_back = true;
        *nav = (ScreenNav){.choice = row}; /* No substitution for a vanished ID. */
        screen_open(ui, SCREEN_STOP);
        return true;
    }
    if (ui->stop_at_back || nav->choice >= row)
        nav->choice = row;
    screens_stop_focus(ui, snapshot);
    return false;
}

static const char *instance_state(ArgInstanceState state)
{
    static const char *const names[] = {
        [ARG_INSTANCE_UNKNOWN] = "Unknown",
        [ARG_INSTANCE_STARTING] = "Starting",
        [ARG_INSTANCE_RUNNING] = "Running",
        [ARG_INSTANCE_STOPPING] = "Stopping",
        [ARG_INSTANCE_EXITED] = "Exited",
        [ARG_INSTANCE_FAILED] = "Failed",
        [ARG_INSTANCE_CLEANUP_FAILED] = "Cleanup Failed",
    };
    return names[state];
}

static bool stop_available(const Screens *ui, const ArgTuiSnapshot *snapshot,
                           const ArgInstanceView *instance)
{
    return instance->stop_available && instance->state != ARG_INSTANCE_STOPPING &&
           !screen_pending(&snapshot->stop_request, ui->stop_id);
}

static void describe_instance(const Screens *ui, const ArgTuiSnapshot *snapshot,
                              const ArgInstanceView *instance, ScreenView *view)
{
    screen_line(view, "%s: %s", screen_program_label(snapshot, instance->program),
                instance_state(instance->state));
    screen_line(view, "Execution ID: %016" PRIx64 "%016" PRIx64,
                instance->id.words[0], instance->id.words[1]);
    if (instance->main_pid_confirmed)
        screen_line(view, "Main PID: %jd", (intmax_t)instance->main_pid);
    else
        screen_text(view, "Main PID: Unknown");
    if (!stop_available(ui, snapshot, instance))
        screen_text(view, "Stop unavailable");
    screen_error(view, "Instance reason", instance->error);
}

void screens_current_instance_errors(const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    bool heading = false;
    for (size_t i = 0; i < snapshot->instance_count; ++i) {
        const ArgInstanceView *instance = &snapshot->instances[i];
        if (!instance->termination_confirmed &&
            (instance->error.result != ARG_OK || instance->error.detail)) {
            if (!heading) {
                screen_heading(view, "Current instance status");
                heading = true;
            }
            screen_line(view, "%s [%016" PRIx64 "%016" PRIx64 "]: %s",
                        screen_program_label(snapshot, instance->program),
                        instance->id.words[0], instance->id.words[1], instance_state(instance->state));
            screen_error(view, "Instance reason", instance->error);
        }
    }
}

void screens_stop_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    size_t row;
    const ArgInstanceView *selected = find_instance(ui, snapshot, &row);
    if (ui->page == SCREEN_STOP_CONFIRM) {
        bool available = selected && stop_available(ui, snapshot, selected);
        screen_choice(view, "Cancel", "Keep the program running");
        screen_choice(view, available ? "Stop Instance" : "Stop Unavailable",
                      available ? "Confirm termination" : "Termination cannot be requested");
        if (selected) {
            screen_line(view, "Stop %s #%zu?", screen_program_label(snapshot, selected->program),
                        row + 1);
            screen_text(view, "This stops the selected program and its managed processes. "
                        "Unsaved work may be lost.");
        }
    } else {
        size_t count = 0;
        for (size_t i = 0; i < snapshot->instance_count; ++i) {
            const ArgInstanceView *instance = &snapshot->instances[i];
            if (instance->termination_confirmed)
                continue;
            char label[160], description[96];
            snprintf(label, sizeof(label), "%s #%zu",
                     screen_program_label(snapshot, instance->program), ++count);
            snprintf(description, sizeof(description), "%s | %s",
                     instance->group == ARG_GROUP_AGENT ? "Agent" : "App",
                     instance_state(instance->state));
            screen_choice(view, label, description);
        }
        screen_back(view, "Return to main menu");
        if (!count)
            screen_text(view, "No managed programs are running.");
    }
    screen_request(view, "Stop request", &snapshot->stop_request, ui->stop_id);
    if (selected)
        describe_instance(ui, snapshot, selected, view);
}

void screens_stop_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                         const ArgTuiController *ctl, bool back)
{
    size_t row;
    const ArgInstanceView *selected = find_instance(ui, snapshot, &row);
    if (ui->page == SCREEN_STOP) {
        if (back || !selected)
            screen_open(ui, SCREEN_MAIN);
        else if (stop_available(ui, snapshot, selected)) {
            ui->nav[SCREEN_STOP_CONFIRM] = (ScreenNav){0};
            screen_open(ui, SCREEN_STOP_CONFIRM);
        } else {
            ui->input_result = ARG_UNAVAILABLE;
        }
        return;
    }

    if (back || ui->nav[SCREEN_STOP_CONFIRM].choice == 0 || !selected) {
        screen_open(ui, SCREEN_STOP);
    } else if (!stop_available(ui, snapshot, selected)) {
        ui->input_result = ARG_UNAVAILABLE;
    } else {
        ArgControllerRequest request = {
            .kind = ARG_CTL_COMMAND,
            .data.command = {.type = ARG_COMMAND_STOP, .data.instance = selected->id},
        };
        if (screen_submit(ui, ctl, request, &ui->stop_id))
            screen_open(ui, SCREEN_STOP);
    }
}
