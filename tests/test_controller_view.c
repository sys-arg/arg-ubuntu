#include "controller_view.h"
#include "tui.h"

#include <assert.h>
#include <string.h>

static const char code[] = "code";
static const char codex[] = "codex";

typedef struct {
    ArgTuiSnapshot view;
    ArgRequestId last_id;
    ArgInstallApprovalId last_approval;
    ArgInstallTarget selected[2];
    size_t selected_count;
    ArgSetupTargetView targets[2];
    ArgInstallProgress item;
    ArgInstallApproval approval;
    ArgProgramView program;
    bool registry_rechecked;
} SetupFixture;

static bool same_target(ArgInstallTarget a, ArgInstallTarget b)
{
    if (a.kind != b.kind)
        return false;
    if (a.kind == ARG_INSTALL_TARGET_DEPENDENCY)
        return a.data.dependency == b.data.dependency;
    return a.data.program == b.data.program; /* The fixture uses canonical keys. */
}

static void fixture_prompt(SetupFixture *fixture)
{
    fixture->approval = (ArgInstallApproval){
        .id = ++fixture->last_approval, .install_id = fixture->item.install_id,
        .target = fixture->item.target, .kind = ARG_APPROVAL_SYSTEM_PACKAGE,
        .notice = "Install the selected package?"
    };
    fixture->item.state = ARG_INSTALL_ITEM_AWAITING_APPROVAL;
    fixture->view.setup.approval = &fixture->approval;
}

static ArgResult fixture_submit_setup(void *context, const ArgControllerRequest *request,
                                      ArgRequestId *out)
{
    SetupFixture *fixture = context;
    ArgSetupView *setup = &fixture->view.setup;
    if (setup->request.state == ARG_REQUEST_PENDING)
        return ARG_BUSY;
    switch (request->kind) {
    case ARG_CTL_INSTALL_SELECTION:
        assert(request->data.selection.count == 2);
        fixture->selected_count = request->data.selection.count;
        memcpy(fixture->selected, request->data.selection.targets,
               fixture->selected_count * sizeof fixture->selected[0]);
        break;
    case ARG_CTL_RETRY_SETUP:
        if (request->data.retry_id != setup->request.id ||
            setup->request.state != ARG_REQUEST_PARTIAL)
            return ARG_UNAVAILABLE;
        /* The simulated Registry still has the successful dependency. */
        fixture->registry_rechecked = true;
        fixture->selected_count = 1;
        break;
    default:
        return ARG_UNSUPPORTED;
    }
    *out = ++fixture->last_id;
    setup->request = (ArgRequestStatus){.id = *out, .state = ARG_REQUEST_PENDING};
    setup->phase = ARG_SETUP_INSTALLING;
    setup->resume = (ArgRunResume){0};
    fixture->item = (ArgInstallProgress){.install_id = *out, .target = fixture->selected[0]};
    fixture_prompt(fixture);
    ++fixture->view.revision;
    return ARG_OK;
}

static ArgResult fixture_respond(void *context, const ArgInstallResponse *response)
{
    SetupFixture *fixture = context;
    ArgSetupView *setup = &fixture->view.setup;
    const ArgInstallApproval *approval = setup->approval;
    if (!response->approval_id || !response->install_id ||
        (response->decision != ARG_APPROVAL_ACCEPT &&
         response->decision != ARG_APPROVAL_DECLINE))
        return ARG_INVALID;
    if (!approval || approval->id != response->approval_id ||
        approval->install_id != response->install_id)
        return ARG_UNAVAILABLE;

    setup->approval = NULL;
    if (response->decision == ARG_APPROVAL_ACCEPT) {
        fixture->item.state = ARG_INSTALL_ITEM_IN_PROGRESS;
    } else {
        fixture->item.state = ARG_INSTALL_ITEM_DECLINED;
        fixture->item.failure = ARG_INSTALL_FAILURE_PERMISSION_DECLINED;
        setup->request.state = ARG_REQUEST_PARTIAL;
        setup->phase = ARG_SETUP_PARTIAL;
    }
    ++fixture->view.revision;
    return ARG_OK;
}

static void fixture_worker_event(SetupFixture *fixture, ArgInstallWorkerEvent event)
{
    if (event.install_id != fixture->item.install_id ||
        !same_target(event.target, fixture->item.target) ||
        fixture->item.state != ARG_INSTALL_ITEM_IN_PROGRESS)
        return;
    assert(event.event.state == ARG_INSTALL_READY);
    fixture->item.state = ARG_INSTALL_ITEM_VERIFYING;
    ++fixture->view.revision;
}

static void fixture_registry_result(SetupFixture *fixture, ArgCheckState runtime)
{
    assert(fixture->item.state == ARG_INSTALL_ITEM_VERIFYING);
    fixture->program = (ArgProgramView){
        .id = code, .presence = ARG_PROGRAM_PRESENT,
        .executable = ARG_CHECK_PASSED, .runtime = runtime
    };
    fixture->item.state = ARG_INSTALL_ITEM_INSTALLED;
    ArgSetupView *setup = &fixture->view.setup;
    setup->phase = ARG_SETUP_SUCCEEDED;
    if (setup->resume.state != ARG_RESUME_WAITING)
        setup->request.state = ARG_REQUEST_SUCCEEDED;
    else if (runtime == ARG_CHECK_PASSED)
        setup->resume.state = ARG_RESUME_STARTING;
    else {
        setup->resume.state = ARG_RESUME_SKIPPED;
        setup->request.state = ARG_REQUEST_PARTIAL;
    }
    ++fixture->view.revision;
}

static const ArgTuiSnapshot *fixture_snapshot(const void *context)
{
    const SetupFixture *fixture = context;
    return &fixture->view;
}

static void test_installation_contract(void)
{
    const ArgInstallTarget program = {.kind = ARG_INSTALL_TARGET_PROGRAM,
                                      .data.program = code};
    const ArgInstallTarget dependency = {.kind = ARG_INSTALL_TARGET_DEPENDENCY,
                                         .data.dependency = ARG_DEPENDENCY_XTERM};
    const ArgProgramId required_by[] = {codex};
    SetupFixture fixture = {
        .targets = {{.target = program, .presence = ARG_PROGRAM_ABSENT, .selectable = true},
                    {.target = dependency, .presence = ARG_PROGRAM_PRESENT, .selectable = true,
                     .required_by = required_by, .required_by_count = 1}}
    };
    fixture.view.setup.targets = fixture.targets;
    fixture.view.setup.target_count = 2;
    fixture.view.setup.items = &fixture.item;
    fixture.view.setup.item_count = 1;
    const ArgTuiController controller = {
        .context = &fixture, .submit = fixture_submit_setup,
        .respond_install = fixture_respond, .get_snapshot = fixture_snapshot
    };
    ArgInstallTarget selection[] = {program, dependency};
    ArgControllerRequest request = {.kind = ARG_CTL_INSTALL_SELECTION,
                                   .data.selection = {selection, 2}};
    ArgRequestId first_id = 0;
    assert(controller.submit(controller.context, &request, &first_id) == ARG_OK);
    selection[0] = dependency;
    assert(first_id != 0 && same_target(fixture.selected[0], program));
    ArgRequestId out = 99;
    assert(controller.submit(controller.context, &request, &out) == ARG_BUSY && out == 99);

    const ArgTuiSnapshot *view = controller.get_snapshot(controller.context);
    assert(view->setup.request.id == first_id);
    assert(view->setup.request.state == ARG_REQUEST_PENDING);
    assert(view->setup.targets[1].required_by[0] == codex);
    ArgInstallResponse declined = {view->setup.approval->id, first_id, ARG_APPROVAL_DECLINE};
    assert(controller.respond_install(controller.context, &declined) == ARG_OK);
    assert(controller.respond_install(controller.context, &declined) == ARG_UNAVAILABLE);
    view = controller.get_snapshot(controller.context);
    assert(!view->setup.approval && view->setup.phase == ARG_SETUP_PARTIAL);
    assert(view->setup.items[0].failure == ARG_INSTALL_FAILURE_PERMISSION_DECLINED);

    request = (ArgControllerRequest){.kind = ARG_CTL_RETRY_SETUP, .data.retry_id = first_id + 1};
    assert(controller.submit(controller.context, &request, &out) == ARG_UNAVAILABLE && out == 99);
    view = controller.get_snapshot(controller.context);
    assert(view->setup.request.id == first_id && view->setup.request.state == ARG_REQUEST_PARTIAL);
    request.data.retry_id = first_id;
    assert(controller.submit(controller.context, &request, &out) == ARG_OK);
    assert(out != first_id && fixture.registry_rechecked && fixture.selected_count == 1);
    view = controller.get_snapshot(controller.context);
    assert(view->setup.resume.state == ARG_RESUME_NONE);
    ArgInstallResponse accepted = {view->setup.approval->id, out, ARG_APPROVAL_ACCEPT};
    assert(accepted.approval_id != declined.approval_id);
    assert(controller.respond_install(controller.context, &declined) == ARG_UNAVAILABLE);
    assert(controller.respond_install(controller.context, &accepted) == ARG_OK);

    const ArgInstallWorkerEvent done = {
        .install_id = out, .target = program, .event = {code, ARG_INSTALL_READY, ARG_OK}
    };
    ArgInstallWorkerEvent stale = done;
    stale.install_id = first_id;
    fixture_worker_event(&fixture, stale);
    stale = done;
    stale.target = dependency;
    stale.event.program = NULL;
    fixture_worker_event(&fixture, stale);
    assert(fixture.item.state == ARG_INSTALL_ITEM_IN_PROGRESS);
    fixture_worker_event(&fixture, done);
    view = controller.get_snapshot(controller.context);
    assert(view->setup.items[0].state == ARG_INSTALL_ITEM_VERIFYING);
    assert(view->setup.request.state == ARG_REQUEST_PENDING);
    fixture_registry_result(&fixture, ARG_CHECK_PASSED);
    view = controller.get_snapshot(controller.context);
    assert(view->setup.items[0].state == ARG_INSTALL_ITEM_INSTALLED);
    assert(view->setup.request.state == ARG_REQUEST_SUCCEEDED);
    assert(view->setup.resume.state == ARG_RESUME_NONE);
}

static void test_install_and_run_contract(void)
{
    const ArgInstallTarget target = {.kind = ARG_INSTALL_TARGET_PROGRAM, .data.program = code};
    const ArgInstallWorkerEvent done = {
        .install_id = 5, .target = target, .event = {code, ARG_INSTALL_READY, ARG_OK}
    };
    const ArgCheckState checks[] = {ARG_CHECK_FAILED, ARG_CHECK_PASSED};
    for (size_t i = 0; i < sizeof checks / sizeof checks[0]; ++i) {
        SetupFixture fixture = {
            .view.setup = {
                .request = {.id = 5, .state = ARG_REQUEST_PENDING},
                .resume = {.program = code, .state = ARG_RESUME_WAITING}
            },
            .item = {.install_id = 5, .target = target, .state = ARG_INSTALL_ITEM_IN_PROGRESS}
        };
        fixture.view.programs = &fixture.program;
        fixture.view.program_count = 1;
        fixture_worker_event(&fixture, done);
        assert(fixture.view.setup.resume.state == ARG_RESUME_WAITING);
        fixture_registry_result(&fixture, checks[i]);
        const ArgTuiSnapshot *view = fixture_snapshot(&fixture);
        assert(view->programs[0].presence == ARG_PROGRAM_PRESENT);
        assert(view->setup.phase == ARG_SETUP_SUCCEEDED && view->setup.request.id == done.install_id);
        if (checks[i] == ARG_CHECK_PASSED) {
            assert(view->setup.resume.state == ARG_RESUME_STARTING);
            assert(view->setup.request.state == ARG_REQUEST_PENDING);
        } else {
            assert(view->setup.resume.state == ARG_RESUME_SKIPPED);
            assert(view->setup.request.state == ARG_REQUEST_PARTIAL);
        }
    }
}

static void test_weight_contract(void)
{
    const ArgCommand legacy = {ARG_COMMAND_APPLY_WEIGHTS, {.weights = {100, 400}}};
    const ArgWeightState original = {{100, 400}, {100, 100}, {100, 100}, true, true};
    const ArgControllerRequest preset = {.kind = ARG_CTL_APPLY_WEIGHT,
                                         .data.weight = {ARG_WEIGHT_TO_APP, 0}};
    const ArgControllerRequest custom = {.kind = ARG_CTL_APPLY_WEIGHT,
                                         .data.weight = {ARG_WEIGHT_CUSTOM, 20}};
    ArgTuiSnapshot view = {
        .weight = {
            .desired_known = true, .desired_selection = preset.data.weight,
            .desired = {100, 400}, .verification = ARG_WEIGHT_APPLIED,
            .agent = {.applied_known = true, .applied = 100},
            .app = {.applied_known = true, .applied = 400}
        }
    };
    assert(legacy.data.weights.app == original.draft.app);
    assert(view.weight.desired_selection.mode != custom.data.weight.mode);
    assert(view.weight.desired.agent == 5 * custom.data.weight.custom_agent_percent);
    assert(view.weight.desired.app == 5 * (100 - custom.data.weight.custom_agent_percent));

    /* Saved explicit mode is independent of the observed pair. */
    view.weight.desired_selection = custom.data.weight;
    assert(view.weight.desired_selection.mode == ARG_WEIGHT_CUSTOM);
    const ArgPolicyWeightView saved = view.weight;

    /* Simulated persistence failure leaves the prior policy and readings intact. */
    view.weight_request = (ArgRequestStatus){
        .id = 1, .state = ARG_REQUEST_FAILED, .error = {ARG_FAILED, "Unable to save desired"}
    };
    assert(view.weight.desired_selection.mode == saved.desired_selection.mode);
    assert(view.weight.desired.agent == saved.desired.agent);
    assert(view.weight.desired.app == saved.desired.app);
    assert(view.weight.agent.update == ARG_WEIGHT_UPDATE_NONE);
    assert(view.weight.app.update == ARG_WEIGHT_UPDATE_NONE);
    assert(view.weight.verification == ARG_WEIGHT_APPLIED); /* Prior policy is still applied. */

    /* Simulated write failure and unconfirmed rollback after a saved request. */
    view.weight_request = (ArgRequestStatus){.id = 2, .state = ARG_REQUEST_FAILED};
    view.weight.desired_selection = (ArgWeightSelection){ARG_WEIGHT_CUSTOM, 50};
    view.weight.desired = (ArgWeights){250, 250};
    view.weight.verification = ARG_WEIGHT_PENDING;
    view.weight.agent = (ArgWeightSliceView){
        .update = ARG_WEIGHT_UPDATE_CHANGED, .rollback = ARG_WEIGHT_ROLLBACK_FAILED,
        .verify_error = {ARG_UNAVAILABLE, "Read failed"},
        .rollback_error = {ARG_FAILED, "Rollback failed"}
    };
    view.weight.app.update = ARG_WEIGHT_UPDATE_FAILED;
    view.weight.app.update_error = (ArgStatusError){ARG_FAILED, "Write failed"};
    assert(view.weight.desired_selection.mode == ARG_WEIGHT_CUSTOM && view.weight.desired.app == 250);
    assert(!view.weight.agent.applied_known && view.weight.app.applied == 400);
    assert(view.weight.agent.rollback_error.result == ARG_FAILED);
    assert(view.weight.agent.verify_error.result == ARG_UNAVAILABLE);
    assert(view.weight.app.update_error.result == ARG_FAILED);
}

static const ArgTuiSnapshot *weight_fixture_snapshot(const void *context)
{
    return context;
}

/* The policy fixture supplies the verdict. The snapshot publishes it to
 * the TUI independently of the observed values and their validity flags.
 */
static const ArgPolicyWeightView *publish_weight_fixture(ArgTuiSnapshot *snapshot,
                                                         ArgPolicyWeightView reported)
{
    const ArgTuiController controller = {
        .context = snapshot, .get_snapshot = weight_fixture_snapshot
    };
    snapshot->weight = reported;
    ++snapshot->revision;
    return &controller.get_snapshot(controller.context)->weight;
}

static void test_weight_verification_contract(void)
{
    ArgTuiSnapshot snapshot = {0};
    ArgPolicyWeightView reported = {
        .desired_known = true,
        .desired_selection = {ARG_WEIGHT_CUSTOM, 65},
        .desired = {325, 175},
        .verification = ARG_WEIGHT_PENDING,
        .agent = {.applied_known = true, .applied = 100,
                  .update = ARG_WEIGHT_UPDATE_REQUESTED,
                  .update_error = {ARG_BUSY, "Awaiting apply target"}},
        .app = {.applied_known = true, .applied = 175}
    };

    const ArgPolicyWeightView *view = publish_weight_fixture(&snapshot, reported);
    assert(view->agent.applied_known && view->app.applied_known);
    assert(view->agent.applied != view->desired.agent);
    assert(view->agent.update == ARG_WEIGHT_UPDATE_REQUESTED);
    assert(view->verification == ARG_WEIGHT_PENDING);

    /* The policy has observed the apply target on the original Unit. */
    reported.agent.applied = 325;
    reported.agent.update = ARG_WEIGHT_UPDATE_CHANGED;
    reported.agent.update_error = (ArgStatusError){0};
    reported.verification = ARG_WEIGHT_APPLIED;
    view = publish_weight_fixture(&snapshot, reported);
    assert(view->verification == ARG_WEIGHT_APPLIED);
    assert(view->agent.applied == view->desired.agent);

    /* A delayed rollback keeps the same matching readings Pending. */
    reported.agent.rollback = ARG_WEIGHT_ROLLBACK_PENDING;
    reported.agent.rollback_error = (ArgStatusError){ARG_BUSY, "Awaiting rollback target"};
    reported.verification = ARG_WEIGHT_PENDING;
    view = publish_weight_fixture(&snapshot, reported);
    assert(view->agent.applied_known && view->app.applied_known);
    assert(view->agent.applied == view->desired.agent && view->app.applied == view->desired.app);
    assert(view->agent.rollback == ARG_WEIGHT_ROLLBACK_PENDING);
    assert(view->verification == ARG_WEIGHT_PENDING);

    /* The rollback target has been observed. Both original Units are known. */
    reported.agent.applied = 100;
    reported.agent.rollback = ARG_WEIGHT_ROLLBACK_VERIFIED;
    reported.agent.rollback_error = (ArgStatusError){0};
    reported.verification = ARG_WEIGHT_MISMATCH;
    view = publish_weight_fixture(&snapshot, reported);
    assert(view->agent.applied_known && view->app.applied_known);
    assert(view->agent.applied != view->desired.agent);
    assert(view->verification == ARG_WEIGHT_MISMATCH);

    reported.verification = ARG_WEIGHT_PENDING;
    reported.app.applied_known = false;
    reported.app.verify_error = (ArgStatusError){ARG_UNAVAILABLE, "Original Unit unverified"};
    view = publish_weight_fixture(&snapshot, reported);
    assert(!view->app.applied_known && view->app.verify_error.result == ARG_UNAVAILABLE);
    assert(view->verification == ARG_WEIGHT_PENDING);

    reported.app.verify_error = (ArgStatusError){ARG_FAILED, "Unable to read cpu.weight"};
    view = publish_weight_fixture(&snapshot, reported);
    assert(!view->app.applied_known && view->app.verify_error.result == ARG_FAILED);
    assert(view->verification == ARG_WEIGHT_PENDING);

    /* An ENOENT repair had no old weight to restore. No rollback was sent. */
    const char *reason = "Previous cpu.weight unknown before ENOENT repair";
    reported.agent.applied = 325;
    reported.agent.rollback = ARG_WEIGHT_ROLLBACK_NONE;
    reported.agent.rollback_error = (ArgStatusError){ARG_UNAVAILABLE, reason};
    reported.app = (ArgWeightSliceView){.applied_known = true, .applied = 100};
    reported.verification = ARG_WEIGHT_MISMATCH;
    view = publish_weight_fixture(&snapshot, reported);
    assert(view->agent.rollback == ARG_WEIGHT_ROLLBACK_NONE);
    assert(view->agent.rollback_error.result == ARG_UNAVAILABLE);
    assert(view->agent.rollback_error.detail && strcmp(view->agent.rollback_error.detail, reason) == 0);
    assert(view->verification == ARG_WEIGHT_MISMATCH);

    /* The same rollback state can also carry a result with no rollback issue. */
    reported.agent.update = ARG_WEIGHT_UPDATE_UNCHANGED;
    reported.agent.rollback_error = (ArgStatusError){0};
    view = publish_weight_fixture(&snapshot, reported);
    assert(view->agent.rollback == ARG_WEIGHT_ROLLBACK_NONE);
    assert(view->agent.rollback_error.result == ARG_OK && !view->agent.rollback_error.detail);
}

static void test_exit_contract(void)
{
    ArgInstanceView rows[] = {
        {.id = {{1, 0}}, .state = ARG_INSTANCE_FAILED, .stop_available = true},
        {.id = {{2, 0}}, .state = ARG_INSTANCE_CLEANUP_FAILED,
         .error = {ARG_FAILED, "Cleanup failed"}, .stop_available = true},
        {.id = {{3, 0}}, .state = ARG_INSTANCE_UNKNOWN,
         .error = {ARG_UNAVAILABLE, "Ownership unconfirmed"}}
    };
    ArgTuiSnapshot view = {
        .instances = rows, .instance_count = 3,
        .exit = {.mode = ARG_EXIT_STOP_ALL,
                 .request = {.id = 40, .state = ARG_REQUEST_PARTIAL}}
    };
    assert(!view.exit.may_close_tui && !view.exit.all_programs_stopped);
    assert(rows[0].stop_available && !rows[0].termination_confirmed);
    assert(rows[1].stop_available && !rows[1].termination_confirmed);
    assert(!rows[2].main_pid_confirmed && !rows[2].stop_available && !rows[2].termination_confirmed);
    /* Revalidated scope ownership may enable safe Stop with PID still unknown. */
    rows[2].stop_available = true;
    assert(rows[2].stop_available && !rows[2].main_pid_confirmed && !rows[2].termination_confirmed);

    /* New observations between requests can change the target set. */
    rows[0] = (ArgInstanceView){.id = {{1, 0}}, .state = ARG_INSTANCE_EXITED,
                                .termination_confirmed = true};
    ArgInstanceId retry[3];
    size_t count = 0;
    for (size_t i = 0; i < view.instance_count; ++i)
        if (!view.instances[i].termination_confirmed)
            retry[count++] = view.instances[i].id;
    const ArgRequestId previous = view.exit.request.id;
    view.exit.request = (ArgRequestStatus){.id = 41, .state = ARG_REQUEST_PENDING};
    assert(view.exit.request.id != previous);
    assert(count == 2 && retry[0].words[0] == 2 && retry[1].words[0] == 3);
    assert(!view.exit.may_close_tui && !view.exit.all_programs_stopped);
}

int main(void)
{
    test_installation_contract();
    test_install_and_run_contract();
    test_weight_contract();
    test_weight_verification_contract();
    test_exit_contract();
    return 0;
}
