#include "screens_internal.h"

static ArgExitMode exit_mode(const Screens *ui, const ArgExitView *exit)
{
    return ui->exit_id && ui->exit_id != exit->request.id ? ui->exit_mode : exit->mode;
}

static bool exit_waiting(const Screens *ui, const ArgExitView *exit)
{
    return screen_pending(&exit->request, ui->exit_id) ||
           exit->request.state == ARG_REQUEST_SUCCEEDED;
}

const char *screens_exit_status(const Screens *ui, const ArgExitView *exit)
{
    if (exit_waiting(ui, exit))
        return exit_mode(ui, exit) == ARG_EXIT_STOP_ALL ?
               "Exit pending (Stop All continues)" : "Exit pending";
    if (exit->request.state == ARG_REQUEST_PARTIAL)
        return "Exit partially complete";
    if (exit->request.state == ARG_REQUEST_FAILED)
        return "Exit failed";
    return "";
}

bool screens_exit_sync(Screens *ui, const ArgExitView *exit)
{
    if (ui->page != SCREEN_EXIT && ui->page != SCREEN_EXIT_WAIT)
        return false;
    ScreenPage page = exit_waiting(ui, exit) ? SCREEN_EXIT_WAIT : SCREEN_EXIT;
    if (page == ui->page)
        return false;
    ui->nav[SCREEN_EXIT_WAIT] = (ScreenNav){0};
    screen_open(ui, page);
    ui->discard_input = true;
    return true;
}

void screens_exit_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    const ArgExitView *exit = &snapshot->exit;
    screen_line(view, "Active programs: %zu", screen_active_instances(snapshot));
    if (ui->page == SCREEN_EXIT_WAIT) {
        bool stop_all = exit_mode(ui, exit) == ARG_EXIT_STOP_ALL;
        screen_choice(view, "Return to Main",
                      stop_all ? "Stop All continues" : "Exit continues");
        screen_request(view, "Exit request", &exit->request, ui->exit_id);
        if (stop_all) {
            screen_text(view, "Stop All continues if you return to Main.");
            screen_text(view, exit->all_programs_stopped ? "Waiting for terminal cleanup." :
                        "Waiting for confirmation that all programs have stopped.");
        } else {
            screen_text(view, "Exit continues if you return to Main. Waiting for terminal cleanup.");
        }
        return;
    }
    screen_choice(view, "Keep Programs", "Requires Keep Programs support");
    screen_choice(view, "Stop All and Exit", "Stop managed programs, then exit");
    screen_choice(view, "Cancel", "Return to main menu");
    screen_request(view, "Exit request", &exit->request, ui->exit_id);
    if (exit->request.state == ARG_REQUEST_PARTIAL || exit->request.state == ARG_REQUEST_FAILED) {
        screen_text(view, "Choose an exit mode again to retry, or Cancel to return to Main.");
        screens_current_instance_errors(snapshot, view);
    } else {
        screen_text(view, "Save work before stopping programs.");
    }
}

void screens_exit_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                         const ArgTuiController *ctl, bool back)
{
    size_t choice = ui->nav[SCREEN_EXIT].choice;
    if (ui->page == SCREEN_EXIT_WAIT || back || choice == EXIT_CHOICE_CANCEL) {
        screen_open(ui, SCREEN_MAIN);
    } else if (exit_waiting(ui, &snapshot->exit)) {
        ui->input_result = ARG_BUSY;
    } else {
        ArgControllerRequest request = {
            .kind = ARG_CTL_EXIT,
            .data.exit = choice == EXIT_CHOICE_KEEP ? ARG_EXIT_KEEP_PROGRAMS : ARG_EXIT_STOP_ALL,
        };
        if (screen_submit(ui, ctl, request, &ui->exit_id))
            ui->exit_mode = request.data.exit;
    }
}
