#include <stdio.h>
#include <string.h>

#include "screens_internal.h"

bool screens_setup_visible(const ArgSetupView *setup)
{
    return setup->phase == ARG_SETUP_INSTALLING || setup->phase == ARG_SETUP_SUCCEEDED ||
           setup->phase == ARG_SETUP_PARTIAL || setup->phase == ARG_SETUP_FAILED ||
           setup->approval || setup->item_count;
}

void screens_setup_progress(Screens *ui, ScreenPage back)
{
    ui->progress_back = back;
    screen_open(ui, SCREEN_SETUP_PROGRESS);
}

static bool same_target(ArgInstallTarget a, ArgInstallTarget b)
{
    if (a.kind != b.kind)
        return false;
    if (a.kind == ARG_INSTALL_TARGET_DEPENDENCY)
        return a.data.dependency == b.data.dependency;
    return strcmp(a.data.program, b.data.program) == 0;
}

static size_t selected_index(const Screens *ui, ArgInstallTarget target)
{
    for (size_t i = 0; i < ui->selected_count; ++i) {
        if (same_target(ui->selected_targets[i], target))
            return i;
    }
    return ui->selected_count;
}

static void prune_selection(Screens *ui, const ArgSetupView *setup)
{
    size_t count = 0;
    for (size_t i = 0; i < ui->selected_count; ++i) {
        for (size_t j = 0; j < setup->target_count; ++j) {
            const ArgSetupTargetView *target = &setup->targets[j];
            if (target->selectable && same_target(ui->selected_targets[i], target->target)) {
                ui->selected_targets[count++] = target->target;
                break;
            }
        }
    }
    ui->selected_count = count;
}

static const char *target_label(const ArgTuiSnapshot *snapshot, ArgInstallTarget target)
{
    for (size_t i = 0; i < snapshot->setup.target_count; ++i) {
        const ArgSetupTargetView *row = &snapshot->setup.targets[i];
        if (same_target(row->target, target) && row->label)
            return row->label;
    }
    if (target.kind == ARG_INSTALL_TARGET_DEPENDENCY)
        return "xterm";
    return screen_program_label(snapshot, target.data.program);
}

static bool current_approval(const Screens *ui, const ArgSetupView *setup)
{
    return setup->approval && setup->approval->id && setup->approval->install_id &&
           setup->approval->install_id == setup->request.id &&
           setup->approval->id != ui->answered_approval;
}

static SetupProgressAction progress_action_at(const Screens *ui, const ArgSetupView *setup,
                                              size_t choice)
{
    if (!choice)
        return (SetupProgressAction){.kind = SETUP_PROGRESS_BACK};
    bool failed = setup->request.state == ARG_REQUEST_FAILED ||
                  setup->request.state == ARG_REQUEST_PARTIAL;
    if (setup->request.id && failed && !screen_pending(&setup->request, ui->setup_id)) {
        if (choice == 1)
            return (SetupProgressAction){SETUP_PROGRESS_RETRY, setup->request.id, 0};
        --choice;
    }
    if (choice == 1 && current_approval(ui, setup))
        return (SetupProgressAction){SETUP_PROGRESS_REVIEW,
                                     setup->approval->install_id, setup->approval->id};
    return (SetupProgressAction){.kind = SETUP_PROGRESS_UNAVAILABLE};
}

static bool same_progress_action(SetupProgressAction a, SetupProgressAction b)
{
    return a.kind == b.kind && a.install_id == b.install_id && a.approval_id == b.approval_id;
}

static void reset_progress_selection(Screens *ui)
{
    ui->nav[SCREEN_SETUP_PROGRESS] = (ScreenNav){0};
    ui->progress_action = (SetupProgressAction){.kind = SETUP_PROGRESS_BACK};
}

static void open_approval(Screens *ui, const ArgInstallApproval *approval, ScreenPage back)
{
    ui->approval_back = back;
    ui->approval = (ArgInstallResponse){.approval_id = approval->id,
                                        .install_id = approval->install_id};
    ui->nav[SCREEN_APPROVAL] = (ScreenNav){0};
    screen_open(ui, SCREEN_APPROVAL);
}

bool screens_setup_sync(Screens *ui, const ArgSetupView *setup)
{
    if (ui->initial_setup && setup->phase == ARG_SETUP_CONTINUED) {
        ui->initial_setup = false;
        screen_open(ui, SCREEN_MAIN);
        return true;
    }
    bool current = current_approval(ui, setup);
    if (current && (ui->approval.approval_id != setup->approval->id ||
                    ui->approval.install_id != setup->approval->install_id)) {
        ScreenPage back = ui->page == SCREEN_APPROVAL ? ui->approval_back : ui->page;
        open_approval(ui, setup->approval, back);
        ui->discard_input = true;
        return true;
    }
    if (!current && ui->page == SCREEN_APPROVAL) {
        screen_open(ui, ui->approval_back);
        ui->discard_input = true;
        return true;
    }
    if (ui->page == SCREEN_SETUP_PROGRESS) {
        SetupProgressAction action = progress_action_at(ui, setup, ui->nav[ui->page].choice);
        if (!same_progress_action(ui->progress_action, action)) {
            reset_progress_selection(ui);
            ui->discard_input = true;
            return true;
        }
    }
    if (ui->page == SCREEN_SETUP_SELECT) {
        size_t selected_before = ui->selected_count;
        prune_selection(ui, setup);
        bool selection_changed = selected_before != ui->selected_count;
        ScreenNav *nav = &ui->nav[SCREEN_SETUP_SELECT];
        if (ui->setup_focus_set) {
            for (size_t i = 0; i < setup->target_count; ++i) {
                if (same_target(ui->setup_focus, setup->targets[i].target)) {
                    nav->choice = i + 2;
                    return selection_changed;
                }
            }
            ui->setup_focus_set = false;
            ui->setup_at_back = true;
            nav->choice = setup->target_count + 2;
            return true;
        }
        if (ui->setup_at_back)
            nav->choice = setup->target_count + 2;
        return selection_changed;
    }
    return false;
}

void screens_setup_focus(Screens *ui, const ArgSetupView *setup)
{
    size_t choice = ui->nav[ui->page].choice;
    if (ui->page == SCREEN_SETUP_PROGRESS) {
        ui->progress_action = progress_action_at(ui, setup, choice);
        return;
    }
    ui->setup_focus_set = choice >= 2 && choice - 2 < setup->target_count;
    ui->setup_at_back = choice >= setup->target_count + 2;
    if (ui->setup_focus_set)
        ui->setup_focus = setup->targets[choice - 2].target;
}

void screens_setup_summary(const Screens *ui, const ArgSetupView *setup, ScreenView *view)
{
    static const char *const phase[] = {
        [ARG_SETUP_CHOOSING] = "Choosing programs",
        [ARG_SETUP_INSTALLING] = "Installation in progress",
        [ARG_SETUP_SUCCEEDED] = "Installation complete",
        [ARG_SETUP_PARTIAL] = "Installation partially complete",
        [ARG_SETUP_FAILED] = "Installation failed",
        [ARG_SETUP_CONTINUED] = "Setup continued",
    };
    static const char *const resume[] = {
        [ARG_RESUME_WAITING] = "Waiting for Ready",
        [ARG_RESUME_STARTING] = "Starting",
        [ARG_RESUME_SUCCEEDED] = "Succeeded",
        [ARG_RESUME_SKIPPED] = "Skipped",
        [ARG_RESUME_FAILED] = "Failed",
    };
    screen_text(view, phase[setup->phase]);
    screen_request(view, "Installation request", &setup->request, ui->setup_id);
    if (setup->resume.state != ARG_RESUME_NONE) {
        screen_line(view, "Automatic Run: %s", resume[setup->resume.state]);
        screen_error(view, "Run reason", setup->resume.error);
    }
}

static void show_progress(const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    static const char *const item_states[] = {
        "Queued", "Awaiting approval", "Authenticating", "In progress", "Verifying",
        "Installed", "Skipped", "Declined", "Failed",
    };
    static const char *const failure[] = {
        [ARG_INSTALL_FAILURE_LICENSE_DECLINED] = "License declined",
        [ARG_INSTALL_FAILURE_PERMISSION_DECLINED] = "System package permission declined",
        [ARG_INSTALL_FAILURE_AUTH] = "Authentication failed",
        [ARG_INSTALL_FAILURE_FALLBACK_DECLINED] = "Alternative installation declined",
        [ARG_INSTALL_FAILURE_TERMINAL] = "Terminal handoff failed",
        [ARG_INSTALL_FAILURE_WORKER] = "Installer failed",
        [ARG_INSTALL_FAILURE_REGISTRY] = "Registry verification failed",
    };
    for (size_t i = 0; i < snapshot->setup.item_count; ++i) {
        const ArgInstallProgress *item = &snapshot->setup.items[i];
        const char *label = target_label(snapshot, item->target);
        if (item->percent_known)
            screen_line(view, "%s: %s (%u%%)", label, item_states[item->state], item->percent);
        else
            screen_line(view, "%s: %s", label, item_states[item->state]);
        screen_text(view, failure[item->failure]);
        screen_error(view, "Install reason", item->error);
    }
}

static void show_targets(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    const ArgSetupView *setup = &snapshot->setup;
    screen_choice(view, "Install Selected", "Install the marked targets");
    screen_choice(view, "Install One", "Install one marked target");
    for (size_t i = 0; i < setup->target_count; ++i) {
        const ArgSetupTargetView *row = &setup->targets[i];
        char title[160];
        bool selected = selected_index(ui, row->target) < ui->selected_count;
        snprintf(title, sizeof(title), "[%c] %s", selected && row->selectable ? 'x' : ' ',
                 target_label(snapshot, row->target));
        screen_choice(view, title, row->selectable ? "Toggle installation" : "Unavailable for installation");
    }
    screen_back(view, "Return to setup");
    screen_text(view, "Enter on a program or dependency toggles its selection. Install One requires one.");
    for (size_t i = 0; i < setup->target_count; ++i) {
        const ArgSetupTargetView *row = &setup->targets[i];
        static const char *const presence[] = {"Unknown", "Not installed", "Installed"};
        screen_line(view, "%s: %s%s", target_label(snapshot, row->target),
                    presence[row->presence], row->selectable ? "" : " / Unavailable for installation");
        if (row->target.kind == ARG_INSTALL_TARGET_DEPENDENCY) {
            for (size_t j = 0; j < row->required_by_count; ++j)
                screen_line(view, "Required by %s", screen_program_label(snapshot, row->required_by[j]));
        }
        screen_text(view, row->detail);
    }
}

void screens_setup_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    const ArgSetupView *setup = &snapshot->setup;
    switch (ui->page) {
    case SCREEN_SETUP:
        screen_choice(view, "Install All", "Install eligible missing programs");
        screen_choice(view, "Select Programs", "Choose programs to install");
        screen_choice(view, "Continue", "Use available programs");
        if (screens_setup_visible(setup))
            screen_choice(view, "Installation Status", "Review installation progress");
        screens_setup_summary(ui, setup, view);
        break;
    case SCREEN_SETUP_SELECT:
        show_targets(ui, snapshot, view);
        break;
    case SCREEN_SETUP_PROGRESS: {
        static const char *const labels[] = {
            [SETUP_PROGRESS_BACK] = "Back",
            [SETUP_PROGRESS_RETRY] = "Retry",
            [SETUP_PROGRESS_REVIEW] = "Review Approval",
        };
        static const char *const descriptions[] = {
            [SETUP_PROGRESS_BACK] = "Return to previous menu",
            [SETUP_PROGRESS_RETRY] = "Retry eligible targets",
            [SETUP_PROGRESS_REVIEW] = "Review pending installation approval",
        };
        for (size_t i = 0; ; ++i) {
            SetupProgressAction action = progress_action_at(ui, setup, i);
            if (action.kind == SETUP_PROGRESS_UNAVAILABLE)
                break;
            screen_choice(view, labels[action.kind], descriptions[action.kind]);
        }
        screens_setup_summary(ui, setup, view);
        show_progress(snapshot, view);
        break;
    }
    case SCREEN_APPROVAL:
        if (current_approval(ui, setup)) {
            const ArgInstallApproval *approval = setup->approval;
            static const char *const kinds[] = {
                "License approval", "System package approval", "VS Code tar.gz fallback approval",
            };
            screen_choice(view, "Decide Later", "Return to installation status");
            screen_choice(view, "Approve", "Authorize this installation step");
            screen_choice(view, "Decline", "Decline this installation step");
            screen_line(view, "%s: %s", kinds[approval->kind],
                        target_label(snapshot, approval->target));
            screen_text(view, approval->notice);
            screen_text(view, approval->document_url);
        }
        break;
    default:
        break;
    }
}

static void toggle(Screens *ui, const ArgSetupTargetView *target)
{
    size_t index = selected_index(ui, target->target);
    if (index < ui->selected_count) {
        --ui->selected_count;
        memmove(&ui->selected_targets[index], &ui->selected_targets[index + 1],
                (ui->selected_count - index) * sizeof(*ui->selected_targets));
    } else if (target->selectable && ui->selected_count < SETUP_TARGET_LIMIT) {
        ui->selected_targets[ui->selected_count++] = target->target;
    } else {
        ui->input_result = ARG_UNAVAILABLE;
    }
}

static void install_selected(Screens *ui, const ArgSetupView *setup,
                             const ArgTuiController *ctl, bool one)
{
    size_t previous_count = ui->selected_count;
    prune_selection(ui, setup);
    size_t count = ui->selected_count;
    if (!count || count != previous_count || (one && count != 1)) {
        ui->input_result = ARG_UNAVAILABLE;
        return;
    }
    ArgControllerRequest request;
    if (one) {
        request = (ArgControllerRequest){.kind = ARG_CTL_INSTALL_ONE,
                                         .data.install = {.target = ui->selected_targets[0]}};
    } else {
        request = (ArgControllerRequest){.kind = ARG_CTL_INSTALL_SELECTION,
                                         .data.selection = {.targets = ui->selected_targets,
                                                            .count = count}};
    }
    if (screen_submit(ui, ctl, request, &ui->setup_id)) {
        ui->selected_count = 0;
        ui->nav[SCREEN_SETUP_SELECT] = (ScreenNav){0};
        ui->setup_focus_set = false;
        ui->setup_at_back = false;
        screens_setup_progress(ui, SCREEN_SETUP);
    }
}

void screens_setup_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                          const ArgTuiController *ctl, bool back)
{
    const ArgSetupView *setup = &snapshot->setup;
    size_t choice = ui->nav[ui->page].choice;
    bool busy = screen_pending(&setup->request, ui->setup_id);
    switch (ui->page) {
    case SCREEN_SETUP:
        if (back) {
            if (screens_setup_visible(setup))
                screens_setup_progress(ui, SCREEN_SETUP);
        } else if (choice == 1) {
            screen_open(ui, SCREEN_SETUP_SELECT);
        } else if (choice == 3 && screens_setup_visible(setup)) {
            screens_setup_progress(ui, SCREEN_SETUP);
        } else if (busy) {
            ui->input_result = ARG_BUSY;
        } else if (choice == 0) {
            ArgControllerRequest request = {.kind = ARG_CTL_INSTALL_ALL};
            if (screen_submit(ui, ctl, request, &ui->setup_id))
                screens_setup_progress(ui, SCREEN_SETUP);
        } else if (choice == 2) {
            ArgControllerRequest request = {.kind = ARG_CTL_CONTINUE_SETUP};
            screen_submit(ui, ctl, request, &ui->setup_id);
        }
        break;
    case SCREEN_SETUP_SELECT:
        if (back || choice >= setup->target_count + 2)
            screen_open(ui, SCREEN_SETUP);
        else if (choice >= 2)
            toggle(ui, &setup->targets[choice - 2]);
        else if (busy)
            ui->input_result = ARG_BUSY;
        else
            install_selected(ui, setup, ctl, choice == 1);
        break;
    case SCREEN_SETUP_PROGRESS: {
        SetupProgressAction action = progress_action_at(ui, setup, choice);
        if (back) {
            screen_open(ui, ui->progress_back);
        } else if (!same_progress_action(ui->progress_action, action)) {
            reset_progress_selection(ui);
        } else if (action.kind == SETUP_PROGRESS_BACK) {
            screen_open(ui, ui->progress_back);
        } else if (action.kind == SETUP_PROGRESS_RETRY) {
            ArgControllerRequest request = {.kind = ARG_CTL_RETRY_SETUP,
                                             .data.retry_id = action.install_id};
            if (screen_submit(ui, ctl, request, &ui->setup_id))
                reset_progress_selection(ui);
        } else if (action.kind == SETUP_PROGRESS_REVIEW) {
            open_approval(ui, setup->approval, SCREEN_SETUP_PROGRESS);
        }
        break;
    }
    case SCREEN_APPROVAL:
        if (back || choice == 0) {
            screen_open(ui, ui->approval_back);
        } else if (current_approval(ui, setup) && setup->approval->id == ui->approval.approval_id &&
                   setup->approval->install_id == ui->approval.install_id) {
            ArgInstallResponse response = ui->approval;
            response.decision = choice == 1 ? ARG_APPROVAL_ACCEPT : ARG_APPROVAL_DECLINE;
            ui->input_result = ctl->respond_install(ctl->context, &response);
            if (ui->input_result == ARG_OK || ui->input_result == ARG_UNAVAILABLE) {
                ui->answered_approval = response.approval_id;
                ui->page = ui->approval_back;
            }
        }
        break;
    default:
        break;
    }
}
