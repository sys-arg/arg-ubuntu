#include <string.h>

#include "screens_internal.h"

static ArgGroupId run_group(const Screens *ui)
{
    return ui->page == SCREEN_APP ? ARG_GROUP_APP : ARG_GROUP_AGENT;
}

static const ArgProgramView *program_at(const ArgTuiSnapshot *snapshot, ArgGroupId group,
                                       size_t index)
{
    for (size_t i = 0; i < snapshot->program_count; ++i) {
        if (snapshot->programs[i].group == group && index-- == 0)
            return &snapshot->programs[i];
    }
    return NULL;
}

static bool ready(const ArgProgramView *program)
{
    return program->presence == ARG_PROGRAM_PRESENT &&
           program->executable == ARG_CHECK_PASSED && program->runtime == ARG_CHECK_PASSED;
}

static bool run_supported(const ArgProgramView *program)
{
    return !strcmp(program->id, "codex") || !strcmp(program->id, "chrome");
}

static bool installable(const ArgSetupView *setup, ArgProgramId id)
{
    for (size_t i = 0; id && i < setup->target_count; ++i) {
        const ArgSetupTargetView *target = &setup->targets[i];
        if (target->target.kind == ARG_INSTALL_TARGET_PROGRAM && target->selectable &&
            target->presence == ARG_PROGRAM_ABSENT && target->target.data.program &&
            strcmp(target->target.data.program, id) == 0)
            return true;
    }
    return false;
}

static const char *program_status(const ArgProgramView *program)
{
    bool supported = run_supported(program);
    if (ready(program))
        return supported ? "Installed / Ready" : "Installed / Ready (Run unsupported)";
    if (program->presence == ARG_PROGRAM_ABSENT)
        return supported ? "Not installed" : "Not installed (Run unsupported)";
    if (program->presence == ARG_PROGRAM_PRESENT)
        return supported ? "Installed / Not ready" : "Installed / Not ready (Run unsupported)";
    return supported ? "Installation unknown / Not ready" : "Installation unknown (Run unsupported)";
}

static const char *program_issue(ArgProgramIssue issue)
{
    static const char *const issues[] = {
        [ARG_PROGRAM_ISSUE_NOT_FOUND] = "Program not found",
        [ARG_PROGRAM_ISSUE_NO_EXEC_PERMISSION] = "Executable permission missing",
        [ARG_PROGRAM_ISSUE_UNSUPPORTED_LAUNCHER] = "Unsupported launcher",
        [ARG_PROGRAM_ISSUE_MISSING_DEPENDENCY] = "Missing runtime dependency",
        [ARG_PROGRAM_ISSUE_GUI_UNAVAILABLE] = "GUI unavailable",
        [ARG_PROGRAM_ISSUE_DISCOVERY_FAILED] = "Program discovery failed",
    };
    return issues[issue];
}

void screens_run_focus(Screens *ui, const ArgTuiSnapshot *snapshot)
{
    ArgGroupId group = run_group(ui);
    const ArgProgramView *program = program_at(snapshot, group, ui->nav[ui->page].choice);
    ui->run_at_back[group] = !program;
    if (program)
        ui->run_focus[group] = program->id;
}

bool screens_run_sync(Screens *ui, const ArgTuiSnapshot *snapshot)
{
    if (ui->page == SCREEN_RUN && ui->nav[SCREEN_RUN].choice == 3 &&
        !screens_setup_visible(&snapshot->setup)) {
        ui->nav[SCREEN_RUN].choice = 2;
        return true;
    }
    if (ui->page == SCREEN_RUN_INSTALL &&
        !installable(&snapshot->setup, ui->run_install)) {
        ui->nav[SCREEN_RUN_MANUAL] = (ScreenNav){0};
        screen_open(ui, SCREEN_RUN_MANUAL);
        ui->discard_input = true;
        return true;
    }
    if (ui->page != SCREEN_AGENT && ui->page != SCREEN_APP)
        return false;

    ArgGroupId group = run_group(ui);
    ScreenNav *nav = &ui->nav[ui->page];
    ArgProgramId id = ui->run_focus[group];
    size_t index = 0;
    for (size_t i = 0; i < snapshot->program_count; ++i) {
        const ArgProgramView *program = &snapshot->programs[i];
        if (program->group != group)
            continue;
        if (!ui->run_at_back[group] && id && strcmp(id, program->id) == 0) {
            nav->choice = index;
            return false;
        }
        ++index;
    }
    if (ui->run_at_back[group]) {
        nav->choice = index;
        return false;
    }
    if (nav->choice > index || id) {
        nav->choice = index; /* Back */
        ui->run_focus[group] = NULL;
        return true;
    }
    screens_run_focus(ui, snapshot);
    return false;
}

static ScreenPage install_back(const Screens *ui, const ArgTuiSnapshot *snapshot)
{
    const ArgProgramView *program = screen_program(snapshot, ui->run_install);
    if (!program)
        return SCREEN_RUN;
    return program->group == ARG_GROUP_AGENT ? SCREEN_AGENT : SCREEN_APP;
}

static void manual_setup(const ArgProgramView *program, ScreenView *view)
{
    if (!program || program->presence != ARG_PROGRAM_ABSENT) {
        screen_text(view, "Program status changed. Return to the program list to check it.");
        screen_back(view, "Return to program selection");
        return;
    }

    screen_line(view, "%s is not installed.", program->label ? program->label : program->id);
    if (run_supported(program)) {
        screen_text(view, "Install it in Ubuntu using the official instructions.");
        if (strcmp(program->id, "codex") == 0) {
            screen_text(view, "https://learn.chatgpt.com/docs/codex/cli");
            screen_text(view, "ARG also needs xterm and an active X11 session for Codex.");
        } else {
            screen_text(view, "https://www.google.com/chrome/");
        }
        screen_text(view, "Reopen ARG from the desktop terminal after installation.");
    } else {
        screen_text(view, "Run is unsupported. ARG only detects this program.");
    }
    screen_text(view, "See README.md for Ubuntu setup steps and supported programs.");
    screen_text(view, "https://github.com/sys-arg/arg-ubuntu#readme");
    screen_back(view, "Return to program selection");
}

void screens_run_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    screen_request(view, "Run request", &snapshot->run_request, ui->run_id);
    if (ui->page == SCREEN_RUN) {
        screen_choice(view, "Agent", "Launch an AI coding agent");
        screen_choice(view, "App", "Launch a desktop application");
        screen_back(view, "Return to main menu");
        if (screens_setup_visible(&snapshot->setup))
            screen_choice(view, "Installation Status", "Review installation progress");
    } else if (ui->page == SCREEN_RUN_MANUAL) {
        manual_setup(screen_program(snapshot, ui->run_install), view);
    } else if (ui->page == SCREEN_RUN_INSTALL) {
        screen_choice(view, "Cancel", "Return to program selection");
        screen_choice(view, "Install and Run", "Requires automatic installation support");
        screen_line(view, "Install %s using the official installation method?",
                    screen_program_label(snapshot, ui->run_install));
        screen_text(view, "Run resumes after the Controller verifies the program is Ready.");
    } else {
        ArgGroupId group = run_group(ui);
        screen_text(view, "MVP Run supports Codex CLI and Chrome. Other programs are discovery only.");
        if (group == ARG_GROUP_AGENT)
            screen_text(view, "ARG opens Agents in xterm and needs X11. Codex CLI itself also works in a plain terminal.");
        for (size_t i = 0; i < snapshot->program_count; ++i) {
            const ArgProgramView *program = &snapshot->programs[i];
            if (program->group == group)
                screen_choice(view, program->label ? program->label : program->id,
                              program_status(program));
        }
        screen_back(view, "Return to group selection");
        for (size_t i = 0; i < snapshot->program_count; ++i) {
            const ArgProgramView *program = &snapshot->programs[i];
            if (program->group != group)
                continue;
            screen_line(view, "%s: %s", program->label ? program->label : program->id,
                        program_status(program));
            screen_text(view, program_issue(program->issue));
            screen_text(view, program->detail);
        }
    }
    screens_setup_summary(ui, &snapshot->setup, view);
}

void screens_run_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                        const ArgTuiController *ctl, bool back)
{
    size_t choice = ui->nav[ui->page].choice;
    if (ui->page == SCREEN_RUN) {
        if (back || choice == 2)
            screen_open(ui, SCREEN_MAIN);
        else if (choice == 3 && screens_setup_visible(&snapshot->setup))
            screens_setup_progress(ui, SCREEN_RUN);
        else if (choice < 2)
            screen_open(ui, choice == 0 ? SCREEN_AGENT : SCREEN_APP);
        return;
    }
    if (ui->page == SCREEN_RUN_MANUAL) {
        screen_open(ui, install_back(ui, snapshot));
        return;
    }
    if (ui->page == SCREEN_RUN_INSTALL) {
        ScreenPage previous = install_back(ui, snapshot);
        if (back || choice == 0) {
            screen_open(ui, previous);
            return;
        }
        const ArgProgramView *program = screen_program(snapshot, ui->run_install);
        if (!program || program->presence != ARG_PROGRAM_ABSENT ||
            !installable(&snapshot->setup, program->id)) {
            ui->input_result = ARG_UNAVAILABLE;
            return;
        }
        if (screen_pending(&snapshot->setup.request, ui->setup_id)) {
            ui->input_result = ARG_BUSY;
            return;
        }
        ArgControllerRequest request = {
            .kind = ARG_CTL_INSTALL_ONE,
            .data.install = {
                .target = {.kind = ARG_INSTALL_TARGET_PROGRAM, .data.program = program->id},
                .run_after_ready = true,
            },
        };
        if (screen_submit(ui, ctl, request, &ui->setup_id)) {
            /* Install-and-run reserves both Setup and Run under this ID. */
            ui->run_id = ui->setup_id;
            screens_setup_progress(ui, previous);
        }
        return;
    }

    const ArgProgramView *program = program_at(snapshot, run_group(ui), choice);
    if (back || !program) {
        ArgGroupId group = run_group(ui);
        if (ui->run_at_back[group]) {
            ui->run_at_back[group] = false;
            ui->nav[ui->page].choice = 0;
        }
        screen_open(ui, SCREEN_RUN);
    } else if (program->presence == ARG_PROGRAM_ABSENT) {
        ui->run_install = program->id;
        ScreenPage page = installable(&snapshot->setup, program->id) ?
                          SCREEN_RUN_INSTALL : SCREEN_RUN_MANUAL;
        ui->nav[page] = (ScreenNav){0};
        screen_open(ui, page);
    } else if (!ready(program)) {
        ui->input_result = ARG_UNAVAILABLE;
    } else if (screen_pending(&snapshot->run_request, ui->run_id)) {
        ui->input_result = ARG_BUSY;
    } else {
        ArgControllerRequest request = {
            .kind = ARG_CTL_COMMAND,
            .data.command = {.type = ARG_COMMAND_RUN, .data.program = program->id},
        };
        screen_submit(ui, ctl, request, &ui->run_id);
    }
}
