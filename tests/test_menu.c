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
    ArgResult submit_result;
    size_t attempts;
    size_t approvals;
} Recorder;

static ArgResult record(void *data, const ArgControllerRequest *request, ArgRequestId *id)
{
    Recorder *recorder = data;
    ++recorder->attempts;
    recorder->request = *request;
    if (recorder->submit_result != ARG_OK)
        return recorder->submit_result;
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
                     int key, size_t columns, size_t height, bool separate_menu)
{
    ArgTuiController ctl = {.context = recorder, .submit = record, .respond_install = respond};
    screens_key(ui, snapshot, &ctl, key, columns, height, separate_menu);
}

static void press(Screens *ui, const ArgTuiSnapshot *snapshot, Recorder *recorder, int key)
{
    press_at(ui, snapshot, recorder, key, 76, 15, true);
}

static const ArgProgramView run_programs[] = {
    {.id = "codex", .group = ARG_GROUP_AGENT, .presence = ARG_PROGRAM_ABSENT,
     .issue = ARG_PROGRAM_ISSUE_NOT_FOUND},
    {.id = "claude", .group = ARG_GROUP_AGENT, .presence = ARG_PROGRAM_PRESENT,
     .executable = ARG_CHECK_PASSED, .runtime = ARG_CHECK_FAILED},
    {.id = "chrome", .group = ARG_GROUP_APP, .presence = ARG_PROGRAM_PRESENT,
     .executable = ARG_CHECK_PASSED, .runtime = ARG_CHECK_PASSED},
};

static const ArgSetupTargetView install_targets[] = {
    {.target = {.kind = ARG_INSTALL_TARGET_PROGRAM, .data.program = "codex"},
     .presence = ARG_PROGRAM_ABSENT, .selectable = true},
};

static ArgTuiSnapshot run_snapshot(void)
{
    return (ArgTuiSnapshot){.programs = run_programs,
                            .program_count = sizeof(run_programs) / sizeof(*run_programs),
                            .setup = {.targets = install_targets, .target_count = 1}};
}

static void publish_ready_program(ArgTuiSnapshot *snapshot, ArgProgramView *programs,
                                  ArgProgramId id)
{
    memcpy(programs, run_programs, sizeof(run_programs));
    for (size_t i = 0; i < snapshot->program_count; ++i) {
        ArgProgramView *program = &programs[i];
        if (strcmp(program->id, id) == 0) {
            program->presence = ARG_PROGRAM_PRESENT;
            program->executable = ARG_CHECK_PASSED;
            program->runtime = ARG_CHECK_PASSED;
            program->issue = ARG_PROGRAM_ISSUE_NONE;
            program->detail = NULL;
            snapshot->programs = programs;
            return;
        }
    }
    assert(!"Unknown installation target");
}

static void test_run(void)
{
    ArgTuiSnapshot snapshot = run_snapshot();
    Screens ui = {0};
    Recorder recorder = {0};
    screens_open(&ui, MENU_RUN, &snapshot);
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
    assert(ui.setup_id == 1 && ui.run_id == 1);
    ArgProgramView programs[sizeof(run_programs) / sizeof(*run_programs)];
    publish_ready_program(&snapshot, programs, recorder.request.data.install.target.data.program);
    snapshot.run_request = (ArgRequestStatus){.id = 1, .state = ARG_REQUEST_SUCCEEDED};
    snapshot.setup = (ArgSetupView){.phase = ARG_SETUP_SUCCEEDED,
                                  .request = snapshot.run_request,
                                  .resume = {.program = "codex", .state = ARG_RESUME_SUCCEEDED}};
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

static void choose_run_group(Screens *ui, const ArgTuiSnapshot *snapshot,
                             Recorder *recorder, ArgGroupId group)
{
    screens_open(ui, MENU_RUN, snapshot);
    press(ui, snapshot, recorder, KEY_HOME);
    if (group == ARG_GROUP_APP)
        press(ui, snapshot, recorder, KEY_DOWN);
    press(ui, snapshot, recorder, '\n');
    screens_sync(ui, snapshot);
    assert(ui->page == (group == ARG_GROUP_AGENT ? SCREEN_AGENT : SCREEN_APP));
}

static void expect_chrome_run(const Screens *ui, const Recorder *recorder, ArgRequestId id)
{
    assert(ui->run_id == id && recorder->submitted == id);
    assert(recorder->request.kind == ARG_CTL_COMMAND &&
           recorder->request.data.command.type == ARG_COMMAND_RUN);
    assert(strcmp(recorder->request.data.command.data.program, "chrome") == 0);
}

static void choose_codex_install(Screens *ui, const ArgTuiSnapshot *snapshot, Recorder *recorder)
{
    choose_run_group(ui, snapshot, recorder, ARG_GROUP_AGENT);
    press(ui, snapshot, recorder, '\n');
    assert(ui->page == SCREEN_RUN_INSTALL);
    press(ui, snapshot, recorder, KEY_DOWN);
}

static void test_installer_removed_before_confirmation(void)
{
    ArgTuiSnapshot snapshot = run_snapshot();
    Screens ui = {0};
    Recorder recorder = {0};
    choose_codex_install(&ui, &snapshot, &recorder);
    snapshot.setup.target_count = 0;

    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.input_result == ARG_UNAVAILABLE && !recorder.attempts);
    assert(screens_sync(&ui, &snapshot));
    assert(ui.page == SCREEN_RUN_MANUAL && ui.discard_input);

    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_AGENT && !recorder.attempts);
}

static void test_install_and_run_reserves_both_request_ids(void)
{
    ArgTuiSnapshot snapshot = run_snapshot();
    Screens ui = {0};
    Recorder recorder = {0};
    choose_run_group(&ui, &snapshot, &recorder, ARG_GROUP_APP);
    press(&ui, &snapshot, &recorder, '\n');
    expect_chrome_run(&ui, &recorder, 1);
    snapshot.run_request = (ArgRequestStatus){.id = 1, .state = ARG_REQUEST_SUCCEEDED};

    choose_codex_install(&ui, &snapshot, &recorder);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_SETUP_PROGRESS && recorder.submitted == 2);
    assert(recorder.request.kind == ARG_CTL_INSTALL_ONE && recorder.request.data.install.run_after_ready);
    assert(strcmp(recorder.request.data.install.target.data.program, "codex") == 0);
    assert(ui.setup_id == 2 && ui.run_id == 2);

    /* The previous completed Run remains published until the new request is visible. */
    choose_run_group(&ui, &snapshot, &recorder, ARG_GROUP_APP);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.input_result == ARG_BUSY && recorder.attempts == 2);

    snapshot.run_request = (ArgRequestStatus){.id = 2, .state = ARG_REQUEST_PENDING};
    snapshot.setup = (ArgSetupView){.phase = ARG_SETUP_INSTALLING, .request = snapshot.run_request,
                                  .resume = {.program = "codex", .state = ARG_RESUME_WAITING}};
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.input_result == ARG_BUSY && recorder.attempts == 2);

    ArgProgramView programs[sizeof(run_programs) / sizeof(*run_programs)];
    publish_ready_program(&snapshot, programs, snapshot.setup.resume.program);
    snapshot.run_request.state = ARG_REQUEST_SUCCEEDED;
    snapshot.setup.request.state = ARG_REQUEST_SUCCEEDED;
    snapshot.setup.phase = ARG_SETUP_SUCCEEDED;
    snapshot.setup.resume.state = ARG_RESUME_SUCCEEDED;
    screens_sync(&ui, &snapshot);
    assert(!screen_pending(&snapshot.run_request, ui.run_id) && recorder.attempts == 2);
    press(&ui, &snapshot, &recorder, '\n');
    expect_chrome_run(&ui, &recorder, 3);
    assert(recorder.attempts == 3 && ui.setup_id == 2);
}

static void test_install_and_run_rejection_preserves_request_ids(void)
{
    ArgTuiSnapshot snapshot = run_snapshot();
    snapshot.setup.phase = ARG_SETUP_CONTINUED;
    snapshot.setup.request = (ArgRequestStatus){.id = 1, .state = ARG_REQUEST_SUCCEEDED};
    snapshot.run_request = (ArgRequestStatus){.id = 2, .state = ARG_REQUEST_SUCCEEDED};
    Screens ui = {.setup_id = 1, .run_id = 2};
    Recorder recorder = {.submitted = 2, .attempts = 2, .submit_result = ARG_UNAVAILABLE};

    choose_codex_install(&ui, &snapshot, &recorder);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_RUN_INSTALL && ui.input_result == ARG_UNAVAILABLE);
    assert(recorder.attempts == 3 && recorder.submitted == 2);
    assert(recorder.request.kind == ARG_CTL_INSTALL_ONE && recorder.request.data.install.run_after_ready);
    assert(ui.setup_id == 1 && ui.run_id == 2);

    recorder.submit_result = ARG_OK;
    choose_run_group(&ui, &snapshot, &recorder, ARG_GROUP_APP);
    press(&ui, &snapshot, &recorder, '\n');
    expect_chrome_run(&ui, &recorder, 3);
    assert(recorder.attempts == 4 && ui.setup_id == 1);
}

static void test_install_and_run_terminal_results_survive_retry(void)
{
    const struct {
        ArgSetupPhase phase;
        ArgRequestState setup_state;
        ArgRunResumeState resume;
    } outcomes[] = {
        {ARG_SETUP_FAILED, ARG_REQUEST_FAILED, ARG_RESUME_SKIPPED},
        {ARG_SETUP_SUCCEEDED, ARG_REQUEST_PARTIAL, ARG_RESUME_FAILED},
        {ARG_SETUP_SUCCEEDED, ARG_REQUEST_PARTIAL, ARG_RESUME_SKIPPED},
    };

    for (size_t i = 0; i < sizeof(outcomes) / sizeof(*outcomes); ++i) {
        ArgTuiSnapshot snapshot = run_snapshot();
        snapshot.run_request = (ArgRequestStatus){.id = 1, .state = ARG_REQUEST_SUCCEEDED};
        Screens ui = {.run_id = 1};
        Recorder recorder = {.submitted = 1, .attempts = 1};
        choose_codex_install(&ui, &snapshot, &recorder);
        press(&ui, &snapshot, &recorder, '\n');
        assert(recorder.submitted == 2 && ui.page == SCREEN_SETUP_PROGRESS);
        snapshot.run_request = (ArgRequestStatus){.id = 2, .state = ARG_REQUEST_FAILED};
        snapshot.setup = (ArgSetupView){
            .phase = outcomes[i].phase, .request = {.id = 2, .state = outcomes[i].setup_state},
            .resume = {.program = "codex", .state = outcomes[i].resume},
        };
        screens_sync(&ui, &snapshot);
        assert(!screen_pending(&snapshot.run_request, ui.run_id) && recorder.attempts == 2);

        press(&ui, &snapshot, &recorder, KEY_DOWN);
        press(&ui, &snapshot, &recorder, '\n');
        assert(recorder.request.kind == ARG_CTL_RETRY_SETUP && recorder.request.data.retry_id == 2);
        assert(recorder.submitted == 3 && ui.setup_id == 3 && ui.run_id == 2);
        snapshot.setup = (ArgSetupView){.phase = ARG_SETUP_SUCCEEDED,
                                      .request = {.id = 3, .state = ARG_REQUEST_SUCCEEDED}};
        screens_sync(&ui, &snapshot);
        assert(recorder.attempts == 3);
        choose_run_group(&ui, &snapshot, &recorder, ARG_GROUP_APP);
        press(&ui, &snapshot, &recorder, '\n');
        expect_chrome_run(&ui, &recorder, 4);
        assert(recorder.attempts == 4 && ui.setup_id == 3);
    }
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
    screens_open(&ui, MENU_STOP, &snapshot);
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
                                        .target_count = 2},
                               .run_request = {.id = 1, .state = ARG_REQUEST_SUCCEEDED}};
    ArgInstallApproval approval = {.id = 40, .install_id = 3, .target = targets[0].target};
    Recorder recorder = {.submitted = 1, .attempts = 1};
    Screens ui = {.run_id = 1};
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
    assert(ui.setup_id == 2 && ui.run_id == 1);
    assert(recorder.request.data.selection.count == 2);
    assert(same_target(recorder.targets[0], targets[1].target));
    assert(same_target(recorder.targets[1], targets[0].target));
    snapshot.setup.request = (ArgRequestStatus){.id = 2, .state = ARG_REQUEST_PARTIAL};
    snapshot.setup.phase = ARG_SETUP_PARTIAL;
    screens_sync(&ui, &snapshot);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.kind == ARG_CTL_RETRY_SETUP && recorder.request.data.retry_id == 2);
    assert(ui.setup_id == 3 && ui.run_id == 1);
    snapshot.setup.request = (ArgRequestStatus){.id = 3, .state = ARG_REQUEST_PENDING};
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
           recorder.response.install_id == 3 && recorder.response.decision == ARG_APPROVAL_ACCEPT);
    screens_sync(&ui, &snapshot);
    assert(ui.page == SCREEN_SETUP_PROGRESS && recorder.approvals == 1);
    snapshot.setup.approval = NULL;
    snapshot.setup.phase = ARG_SETUP_SUCCEEDED;
    snapshot.setup.request.state = ARG_REQUEST_SUCCEEDED;
    press(&ui, &snapshot, &recorder, 27);
    assert(ui.page == SCREEN_SETUP);
    press(&ui, &snapshot, &recorder, KEY_HOME);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(recorder.request.kind == ARG_CTL_CONTINUE_SETUP);
    assert(recorder.submitted == 4 && ui.setup_id == 4 && ui.run_id == 1);
}

static void test_weight_exit_help(void)
{
    Screens ui = {0};
    ArgTuiSnapshot snapshot = {0};
    Recorder recorder = {0};
    screens_open(&ui, MENU_WEIGHT, &snapshot);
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
    screens_open(&ui, MENU_HELP, &snapshot);
    press(&ui, &snapshot, &recorder, KEY_DOWN);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_HELP_TOPIC && ui.help_topic == 1 && recorder.submitted == 4);
    screens_open(&ui, MENU_EXIT, &snapshot);
    assert(ui.nav[SCREEN_EXIT].choice == EXIT_CHOICE_STOP_ALL);
    press(&ui, &snapshot, &recorder, KEY_END);
    press(&ui, &snapshot, &recorder, '\n');
    assert(ui.page == SCREEN_MAIN && recorder.submitted == 4);
    screens_open(&ui, MENU_EXIT, &snapshot);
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
    press_at(&ui, &snapshot, &recorder, KEY_DOWN, 40, 4, false);
    press_at(&ui, &snapshot, &recorder, KEY_NPAGE, 40, 4, false);
    ScreenView hidden = {.columns = 40};
    screens_view(&ui, &snapshot, &hidden);
    assert(screens_top(&ui, &hidden, 4) > hidden.selected_row);
    press_at(&ui, &snapshot, &recorder, '\n', 40, 4, false);
    assert(!recorder.approvals && ui.page == SCREEN_APPROVAL && ui.nav[ui.page].choice == 1);
    ScreenView visible = {.columns = 40};
    screens_view(&ui, &snapshot, &visible);
    size_t top = screens_top(&ui, &visible, 4);
    assert(visible.selected_row >= top && visible.selected_row - top < 4);
    press_at(&ui, &snapshot, &recorder, '\n', 40, 4, false);
    assert(recorder.approvals == 1 && recorder.response.decision == ARG_APPROVAL_ACCEPT);
}

int main(void)
{
    const char *names[] = {"Run", "Weight", "Monitor", "Stop", "Help", "Exit"};
    assert(MENU_COUNT == sizeof(names) / sizeof(*names));
    for (size_t i = 0; i < MENU_COUNT; ++i)
        assert(strcmp(arg_menu[i].name, names[i]) == 0);
    test_installer_removed_before_confirmation();
    test_install_and_run_reserves_both_request_ids();
    test_run();
    test_install_and_run_rejection_preserves_request_ids();
    test_install_and_run_terminal_results_survive_retry();
    test_stop();
    test_setup();
    test_setup_drops_enter_when_selected_action_changes();
    test_offscreen_approval_needs_visible_selection();
    test_weight_exit_help();
    return 0;
}
