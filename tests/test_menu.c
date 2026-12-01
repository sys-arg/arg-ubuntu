/* Standalone test of the internal screen state machine, with the same
 * automatic C test registration as the layout and logger tests. */
#include "../src/screens.c"
#include "../src/screens_exit.c"
#include "../src/screens_monitor.c"
#include "../src/screens_run.c"
#include "../src/screens_setup.c"
#include "../src/screens_stop.c"
#include "../src/screens_weight.c"
#include "../src/help.c"
#include "../src/menu.c"

#include <assert.h>

typedef struct {
    ArgControllerRequest request;
    ArgInstallResponse response;
    ArgInstallTarget targets[SETUP_TARGET_LIMIT];
    ArgRequestId submitted;
    size_t approvals;
} Recorder;

static ArgResult record(void *data, const ArgControllerRequest *request, ArgRequestId *id)
{
    Recorder *recorder = data;
    recorder->request = *request;
    if (request->kind == ARG_CTL_INSTALL_SELECTION) {
        size_t count = request->data.selection.count;
        assert(count <= SETUP_TARGET_LIMIT);
        memcpy(recorder->targets, request->data.selection.targets,
               count * sizeof(recorder->targets[0]));
        recorder->request.data.selection.targets = recorder->targets;
    }
    *id = ++recorder->submitted;
    return ARG_OK;
}

static ArgResult respond(void *data, const ArgInstallResponse *response)
{
    Recorder *recorder = data;
    recorder->response = *response;
    ++recorder->approvals;
    return ARG_OK;
}

static void press_at(Screens *ui, const ArgTuiSnapshot *snapshot, Recorder *recorder,
                     int key, size_t columns, size_t height)
{
    ArgTuiController ctl = {.context = recorder, .submit = record, .respond_install = respond};
    screens_key(ui, snapshot, &ctl, key, columns, height);
}

static void press(Screens *ui, const ArgTuiSnapshot *snapshot, Recorder *recorder, int key)
{
    press_at(ui, snapshot, recorder, key, 80, 22);
}

static void test_run(void)
{
    const ArgProgramView programs[] = {
        {.id = "codex", .group = ARG_GROUP_AGENT, .presence = ARG_PROGRAM_ABSENT},
        {.id = "claude", .group = ARG_GROUP_AGENT, .presence = ARG_PROGRAM_PRESENT,
         .executable = ARG_CHECK_PASSED, .runtime = ARG_CHECK_FAILED},
        {.id = "chrome", .group = ARG_GROUP_APP, .presence = ARG_PROGRAM_PRESENT,
         .executable = ARG_CHECK_PASSED, .runtime = ARG_CHECK_PASSED},
    };
    ArgTuiSnapshot snapshot = {.programs = programs, .program_count = 3};
    Screens ui = {0};
    Recorder recorder = {0};
    screens_open(&ui, MENU_RUN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_AGENT);
    screens_sync(&ui, &snapshot);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.input_result == ARG_UNAVAILABLE && !recorder.submitted);
    press(&ui, &snapshot, &recorder, KEY_END);
    press(&ui, &snapshot, &recorder, '\n');
    press(&ui, &snapshot, &recorder, '\n');
    screens_sync(&ui, &snapshot);
    assert(ui.page == SCREEN_AGENT && ui.nav[SCREEN_AGENT].choice == 1);
    press(&ui, &snapshot, &recorder, KEY_UP);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_RUN_INSTALL && !recorder.submitted);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_SETUP_PROGRESS && recorder.submitted == 1);
    assert(recorder.request.kind == ARG_CTL_INSTALL_ONE);
    assert(recorder.request.data.install.run_after_ready);
    assert(strcmp(recorder.request.data.install.target.data.program, "codex") == 0);
    snapshot.setup = (ArgSetupView){.phase = ARG_SETUP_SUCCEEDED,
                                  .request = {.id = 1, .state = ARG_REQUEST_SUCCEEDED}};
    screens_sync(&ui, &snapshot);
    assert(recorder.submitted == 1);
    press(&ui, &snapshot, &recorder, 27);
    press(&ui, &snapshot, &recorder, 27);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    screens_sync(&ui, &snapshot);
    assert(ui.page == SCREEN_APP);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.submitted == 2 && recorder.request.data.command.type == ARG_COMMAND_RUN);
    assert(strcmp(recorder.request.data.command.data.program, "chrome") == 0);
}

static void test_stop(void)
{
    ArgInstanceView rows[] = {
        {.id = {{10, 20}}, .program = "codex", .state = ARG_INSTANCE_FAILED, .stop_available = true},
        {.id = {{10, 21}}, .program = "codex", .state = ARG_INSTANCE_CLEANUP_FAILED,
         .stop_available = true},
    };
    ArgTuiSnapshot snapshot = {.instances = rows, .instance_count = 2};
    Recorder recorder = {0};
    Screens ui = {0};
    screens_open(&ui, MENU_STOP);
    screens_sync(&ui, &snapshot);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_STOP_CONFIRM && ui.nav[SCREEN_STOP_CONFIRM].choice == 0);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_STOP && !recorder.submitted);
    press(&ui, &snapshot, &recorder, '\n');
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    ArgInstanceView tmp = rows[0];
    rows[0] = rows[1];
    rows[1] = tmp;
    screens_sync(&ui, &snapshot);
    assert(ui.page == SCREEN_STOP_CONFIRM && ui.nav[SCREEN_STOP].choice == 1);
    rows[1].stop_available = false;
    rows[1].state = ARG_INSTANCE_UNKNOWN;
    press(&ui, &snapshot, &recorder, '\n');
    assert(!recorder.submitted && ui.input_result == ARG_UNAVAILABLE);
    rows[1].termination_confirmed = true;
    assert(screens_sync(&ui, &snapshot) && ui.page == SCREEN_STOP);
    assert(!recorder.submitted);

    press(&ui, &snapshot, &recorder, KEY_HOME);
    press(&ui, &snapshot, &recorder, '\n');
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.submitted == 1 && recorder.request.data.command.type == ARG_COMMAND_STOP);
    assert(same_id(recorder.request.data.command.data.instance, rows[0].id));
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.submitted == 1 && !rows[0].termination_confirmed);
    snapshot.stop_request = (ArgRequestStatus){.id = 1, .state = ARG_REQUEST_PENDING};
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.submitted == 1);
}

static void test_setup(void)
{
    ArgSetupTargetView targets[] = {
        {.target = {.kind = ARG_INSTALL_TARGET_PROGRAM, .data.program = "claude"},
         .selectable = true},
        {.target = {.kind = ARG_INSTALL_TARGET_DEPENDENCY, .data.dependency = ARG_DEPENDENCY_XTERM},
         .selectable = true},
    };
    ArgTuiSnapshot snapshot = {.setup = {.phase = ARG_SETUP_CHOOSING, .targets = targets,
                                        .target_count = 2}};
    ArgInstallApproval approval = {.id = 40, .install_id = 2, .target = targets[0].target};
    Recorder recorder = {0};
    Screens ui = {0};
    screens_sync(&ui, &snapshot);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    targets[0].selectable = false;
    assert(screens_sync(&ui, &snapshot) && ui.selected_count == 1);
    assert(same_target(ui.selected_targets[0], targets[1].target));
    targets[0].selectable = true;
    press(&ui, &snapshot, &recorder, KEY_UP);
    press(&ui, &snapshot, &recorder, '\n');
    press(&ui, &snapshot, &recorder, KEY_HOME);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.kind == ARG_CTL_INSTALL_SELECTION);
    assert(recorder.request.data.selection.count == 2);
    assert(same_target(recorder.targets[0], targets[1].target));
    assert(same_target(recorder.targets[1], targets[0].target));
    snapshot.setup.request = (ArgRequestStatus){.id = 1, .state = ARG_REQUEST_PARTIAL};
    snapshot.setup.phase = ARG_SETUP_PARTIAL;
    screens_sync(&ui, &snapshot);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.kind == ARG_CTL_RETRY_SETUP && recorder.request.data.retry_id == 1);
    snapshot.setup.request = (ArgRequestStatus){.id = 2, .state = ARG_REQUEST_PENDING};
    snapshot.setup.phase = ARG_SETUP_INSTALLING;
    snapshot.setup.approval = &approval;
    assert(screens_sync(&ui, &snapshot) && ui.page == SCREEN_APPROVAL);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    approval.id = 41;
    press(&ui, &snapshot, &recorder, '\n');
    assert(!recorder.approvals);
    assert(screens_sync(&ui, &snapshot) && ui.nav[SCREEN_APPROVAL].choice == 0);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.approvals == 1 && recorder.response.approval_id == 41 &&
           recorder.response.install_id == 2 && recorder.response.decision == ARG_APPROVAL_ACCEPT);
    screens_sync(&ui, &snapshot);
    assert(ui.page == SCREEN_SETUP_PROGRESS && recorder.approvals == 1);
}

static void test_weight_exit_help(void)
{
    Screens ui = {0};
    ArgTuiSnapshot snapshot = {0};
    Recorder recorder = {0};
    screens_open(&ui, MENU_WEIGHT);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.kind == ARG_CTL_APPLY_WEIGHT &&
           recorder.request.data.weight.mode == ARG_WEIGHT_TO_APP);
    snapshot.weight_request = (ArgRequestStatus){.id = 1, .state = ARG_REQUEST_SUCCEEDED};
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.data.weight.mode == ARG_WEIGHT_TO_AGENT);
    snapshot.weight_request.id = 2;
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.data.weight.mode == ARG_WEIGHT_BALANCED);
    snapshot.weight_request.id = 3;
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    for (int i = 0; i < 110; ++i)
        press(&ui, &snapshot, &recorder, KEY_RIGHT);
    assert(ui.draft_agent == 99);
    press(&ui, &snapshot, &recorder, 27);
    assert(recorder.submitted == 3);
    press(&ui, &snapshot, &recorder, '\n');
    for (int i = 0; i < 110; ++i)
        press(&ui, &snapshot, &recorder, KEY_LEFT);
    assert(ui.draft_agent == 1);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.data.weight.mode == ARG_WEIGHT_CUSTOM);
    assert(recorder.request.data.weight.custom_agent_percent == 1);
    screens_open(&ui, MENU_HELP);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_HELP_TOPIC && ui.help_topic == 1 && recorder.submitted == 4);
    screens_open(&ui, MENU_EXIT);
    press(&ui, &snapshot, &recorder, KEY_END);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_MAIN && recorder.submitted == 4);
    screens_open(&ui, MENU_EXIT);
    press(&ui, &snapshot, &recorder, KEY_HOME);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.kind == ARG_CTL_EXIT && recorder.request.data.exit == ARG_EXIT_KEEP_PROGRAMS);
}

static void test_setup_drops_enter_when_selected_action_changes(void)
{
    const ArgInstallApproval approval = {
        .id = 40, .install_id = 11, .target = {.data.program = "vscode"},
    };
    ArgTuiSnapshot snapshot = {.setup = {
        .phase = ARG_SETUP_INSTALLING, .request = {.id = 11, .state = ARG_REQUEST_PENDING},
        .approval = &approval,
    }};
    Recorder recorder = {0};
    Screens ui = {0};
    assert(screens_sync(&ui, &snapshot) && ui.page == SCREEN_APPROVAL);
    press(&ui, &snapshot, &recorder, 27);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    assert(ui.page == SCREEN_SETUP_PROGRESS && ui.nav[ui.page].choice == 1);
    assert(ui.progress_action.kind == SETUP_PROGRESS_REVIEW);
    assert(ui.progress_action.install_id == 11 && ui.progress_action.approval_id == 40);
    Screens before_sync = ui;
    int pending_key = '\n';
    snapshot.setup.request.state = ARG_REQUEST_PARTIAL;
    snapshot.setup.phase = ARG_SETUP_PARTIAL;
    snapshot.setup.approval = NULL;
    if (screens_sync(&ui, &snapshot))
        pending_key = ERR;
    assert(pending_key == ERR && ui.discard_input && ui.nav[ui.page].choice == 0);

    /* Dispatch also rechecks the identity if a caller supplies a changed view. */
    press(&before_sync, &snapshot, &recorder, '\n');
    assert(before_sync.nav[before_sync.page].choice == 0);
    assert(!recorder.submitted && !recorder.approvals);

    press(&ui, &snapshot, &recorder, KEY_DOWN);
    assert(ui.progress_action.kind == SETUP_PROGRESS_RETRY && !recorder.submitted);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.submitted == 1 && recorder.request.kind == ARG_CTL_RETRY_SETUP);
    assert(recorder.request.data.retry_id == 11);
}

static void test_offscreen_approval_needs_visible_selection(void)
{
    const ArgInstallApproval approval = {
        .id = 40, .install_id = 11, .target = {.data.program = "vscode"},
        .notice = "Review the official installation terms before approving this action.",
    };
    const ArgTuiSnapshot snapshot = {.setup = {
        .phase = ARG_SETUP_INSTALLING, .request = {.id = 11, .state = ARG_REQUEST_PENDING},
        .approval = &approval,
    }};
    Recorder recorder = {0};
    Screens ui = {0};
    assert(screens_sync(&ui, &snapshot) && ui.page == SCREEN_APPROVAL);
    press_at(&ui, &snapshot, &recorder, KEY_DOWN, 40, 4);
    press_at(&ui, &snapshot, &recorder, KEY_NPAGE, 40, 4);
    ScreenView hidden = {.columns = 40};
    screens_view(&ui, &snapshot, &hidden);
    assert(screens_top(&ui, &hidden, 4) > hidden.selected_row);
    press_at(&ui, &snapshot, &recorder, '\n', 40, 4);
    assert(!recorder.approvals && ui.page == SCREEN_APPROVAL && ui.nav[ui.page].choice == 1);
    ScreenView visible = {.columns = 40};
    screens_view(&ui, &snapshot, &visible);
    size_t top = screens_top(&ui, &visible, 4);
    assert(visible.selected_row >= top && visible.selected_row - top < 4);
    press_at(&ui, &snapshot, &recorder, '\n', 40, 4);
    assert(recorder.approvals == 1 && recorder.response.decision == ARG_APPROVAL_ACCEPT);
}

int main(void)
{
    const char *names[] = {"Run", "Weight", "Monitor", "Stop", "Help", "Exit"};
    assert(MENU_COUNT == sizeof(names) / sizeof(*names));
    for (size_t i = 0; i < MENU_COUNT; ++i)
        assert(strcmp(arg_menu[i].name, names[i]) == 0);
    test_run();
    test_stop();
    test_setup();
    test_setup_drops_enter_when_selected_action_changes();
    test_offscreen_approval_needs_visible_selection();
    test_weight_exit_help();
    return 0;
}
