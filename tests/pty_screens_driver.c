#include <assert.h>
#include <curses.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tui.h"

#define COUNT(array) (sizeof(array) / sizeof(*(array)))

static const ArgProgramView catalog[] = {
    {.id = "codex", .group = ARG_GROUP_AGENT, .label = "Codex CLI",
     .presence = ARG_PROGRAM_ABSENT, .issue = ARG_PROGRAM_ISSUE_NOT_FOUND},
    {.id = "claude", .group = ARG_GROUP_AGENT, .label = "Claude Code",
     .presence = ARG_PROGRAM_PRESENT, .executable = ARG_CHECK_PASSED,
     .runtime = ARG_CHECK_FAILED, .issue = ARG_PROGRAM_ISSUE_MISSING_DEPENDENCY,
     .detail = "xterm is required"},
    {.id = "chrome", .group = ARG_GROUP_APP, .label = "Google Chrome",
     .presence = ARG_PROGRAM_PRESENT, .executable = ARG_CHECK_PASSED, .runtime = ARG_CHECK_PASSED},
    {.id = "vscode", .group = ARG_GROUP_APP, .label = "Visual Studio Code",
     .presence = ARG_PROGRAM_ABSENT, .issue = ARG_PROGRAM_ISSUE_NOT_FOUND},
};

static const ArgProgramId agents[] = {"codex", "claude"};
static const ArgSetupTargetView targets[] = {
    {.target = {.data.program = "codex"}, .label = "Codex CLI",
     .presence = ARG_PROGRAM_ABSENT, .selectable = true},
    {.target = {.data.program = "vscode"}, .label = "Visual Studio Code",
     .presence = ARG_PROGRAM_ABSENT, .selectable = true},
    {.target = {.kind = ARG_INSTALL_TARGET_DEPENDENCY, .data.dependency = ARG_DEPENDENCY_XTERM},
     .label = "xterm", .presence = ARG_PROGRAM_ABSENT, .selectable = true,
     .required_by = agents, .required_by_count = COUNT(agents)},
    {.target = {.data.program = "chrome"}, .label = "Google Chrome",
     .presence = ARG_PROGRAM_PRESENT},
};

typedef struct {
    int commands;
    ArgTuiSnapshot view;
    ArgProgramView programs[COUNT(catalog)];
    ArgSetupTargetView setup_targets[COUNT(targets)];
    ArgInstanceView instances[2];
    ArgInstallProgress progress[2];
    ArgInstallApproval approval;
    ArgRequestId newest;
    ArgInstallApprovalId newest_approval;
    ArgRequestId install_run_id; /* Reserves Setup and Run before publication. */
    bool delay_install_and_run;
    ArgRequestId delayed_install_id;
    ArgInstallOne delayed_install;
    bool drop_on_enter;
    bool drop_ready;
    bool finish_install_on_enter;
    bool finish_install_ready;
    bool report_input_idle;
} Fixture;

static Fixture *active_fixture;

int __real_wgetch(WINDOW *window);
int __wrap_wgetch(WINDOW *window)
{
    int key = __real_wgetch(window);
    if (key == ERR && active_fixture->report_input_idle) {
        active_fixture->report_input_idle = false;
        fputs("INPUT IDLE\n", stderr);
    }
    if (key == '\n' || key == '\r' || key == KEY_ENTER) {
        if (active_fixture->drop_on_enter) {
            active_fixture->drop_on_enter = false;
            active_fixture->drop_ready = true;
        }
        if (active_fixture->finish_install_on_enter) {
            active_fixture->finish_install_on_enter = false;
            active_fixture->finish_install_ready = true;
        }
    }
    return key;
}

/* Capture the actual ncurses cells while still sending the rendering to an
 * xterm PTY. This avoids depending on terminal differential paint bytes. */
int __real_wrefresh(WINDOW *window);
int __wrap_wrefresh(WINDOW *window)
{
    int y, x, rows, columns;
    getyx(window, y, x);
    getmaxyx(window, rows, columns);
    fprintf(stderr, "FRAME %d %d\n", rows, columns);
    for (int row = 0; row < rows; ++row) {
        for (int col = 0; col < columns; ++col)
            fputc(mvwinch(window, row, col) & A_CHARTEXT, stderr);
        fputc('\n', stderr);
    }
    for (int row = 0; row < rows; ++row) {
        for (int col = 0; col + 1 < columns; ++col) {
            chtype start = mvwinch(window, row, col);
            if ((start & A_CHARTEXT) != '[')
                continue;
            chtype next = mvwinch(window, row, col + 1) & A_CHARTEXT;
            if (next == '=' || next == '|') {
                short foreground, background;
                assert(pair_content(PAIR_NUMBER(start), &foreground, &background) == OK);
                fprintf(stderr, "GAUGE %d %d %d\n", row, col, foreground);
            }
        }
    }
    fputs("END FRAME\n", stderr);
    wmove(window, y, x);
    return __real_wrefresh(window);
}

static const char *target_id(ArgInstallTarget target)
{
    return target.kind == ARG_INSTALL_TARGET_DEPENDENCY ? "xterm" : target.data.program;
}

static ArgProgramView *registry_program(Fixture *fixture, ArgProgramId id)
{
    for (size_t i = 0; i < COUNT(fixture->programs); ++i) {
        if (strcmp(fixture->programs[i].id, id) == 0)
            return &fixture->programs[i];
    }
    return NULL;
}

static bool registry_ready(const ArgProgramView *program)
{
    return program && program->presence == ARG_PROGRAM_PRESENT &&
           program->executable == ARG_CHECK_PASSED && program->runtime == ARG_CHECK_PASSED &&
           program->issue == ARG_PROGRAM_ISSUE_NONE;
}

static void start_install(Fixture *fixture, ArgRequestStatus request, ArgInstallTarget target)
{
    fixture->view.setup.phase = ARG_SETUP_INSTALLING;
    fixture->view.setup.request = request;
    fixture->view.setup.resume = (ArgRunResume){0};
    fixture->view.setup.approval = NULL;
    fixture->progress[0] = (ArgInstallProgress){
        .install_id = request.id, .target = target, .state = ARG_INSTALL_ITEM_IN_PROGRESS,
        .percent_known = true, .percent = 37,
    };
    fixture->view.setup.items = fixture->progress;
    fixture->view.setup.item_count = 1;
}

static void publish_install_one(Fixture *fixture, ArgRequestStatus status, ArgInstallOne install)
{
    start_install(fixture, status, install.target);
    if (install.run_after_ready) {
        assert(fixture->install_run_id == status.id);
        fixture->view.run_request = status;
        fixture->view.setup.resume = (ArgRunResume){.program = install.target.data.program,
                                                   .state = ARG_RESUME_WAITING};
    }
}

static bool request_conflicts(const Fixture *fixture, const ArgControllerRequest *request)
{
    const ArgTuiSnapshot *view = &fixture->view;
    /* Every request supported here needs an area reserved by install-and-run
     * or conflicts with the Run area. */
    if (fixture->install_run_id || view->exit.request.state == ARG_REQUEST_PENDING)
        return true;

    bool setup = view->setup.request.state == ARG_REQUEST_PENDING;
    bool run = view->run_request.state == ARG_REQUEST_PENDING;
    bool weight = view->weight_request.state == ARG_REQUEST_PENDING;
    bool stop = view->stop_request.state == ARG_REQUEST_PENDING;
    switch (request->kind) {
    case ARG_CTL_COMMAND:
        if (request->data.command.type == ARG_COMMAND_RUN)
            return setup || run || weight || stop;
        return run || stop;
    case ARG_CTL_INSTALL_ONE:
        return setup || run || (request->data.install.run_after_ready && (weight || stop));
    case ARG_CTL_INSTALL_ALL:
    case ARG_CTL_INSTALL_SELECTION:
    case ARG_CTL_RETRY_SETUP:
    case ARG_CTL_CONTINUE_SETUP:
        return setup || run;
    case ARG_CTL_APPLY_WEIGHT:
        return run || weight;
    case ARG_CTL_EXIT:
        return setup || run || weight || stop || view->setup.approval ||
               view->setup.terminal.phase != ARG_TTY_IDLE;
    }
    return false;
}

static ArgResult submit(void *context, const ArgControllerRequest *request, ArgRequestId *id)
{
    Fixture *fixture = context;
    if (request_conflicts(fixture, request))
        return ARG_BUSY;
    ArgTuiSnapshot *view = &fixture->view;
    ArgRequestStatus status = {.id = ++fixture->newest, .state = ARG_REQUEST_PENDING};
    switch (request->kind) {
    case ARG_CTL_COMMAND:
        if (request->data.command.type == ARG_COMMAND_RUN) {
            fprintf(stderr, "REQUEST run %s\n", request->data.command.data.program);
            view->run_request = status;
            view->run_request.state = ARG_REQUEST_SUCCEEDED;
        } else {
            assert(request->data.command.type == ARG_COMMAND_STOP);
            fprintf(stderr, "REQUEST stop %" PRIu64 "\n", request->data.command.data.instance.words[1]);
            view->stop_request = status;
        }
        break;
    case ARG_CTL_INSTALL_ONE:
        fprintf(stderr, "REQUEST one %s resume=%d\n", target_id(request->data.install.target),
                request->data.install.run_after_ready);
        if (request->data.install.run_after_ready)
            fixture->install_run_id = status.id;
        if (request->data.install.run_after_ready && fixture->delay_install_and_run) {
            assert(!fixture->delayed_install_id);
            fixture->delayed_install_id = status.id;
            fixture->delayed_install = request->data.install;
            fixture->delay_install_and_run = false;
        } else {
            publish_install_one(fixture, status, request->data.install);
        }
        break;
    case ARG_CTL_INSTALL_ALL:
        fputs("REQUEST all\n", stderr);
        start_install(fixture, status, targets[0].target);
        break;
    case ARG_CTL_INSTALL_SELECTION:
        fputs("REQUEST selection", stderr);
        for (size_t i = 0; i < request->data.selection.count; ++i)
            fprintf(stderr, " %s", target_id(request->data.selection.targets[i]));
        fputc('\n', stderr);
        start_install(fixture, status, request->data.selection.targets[0]);
        break;
    case ARG_CTL_RETRY_SETUP:
        assert(request->data.retry_id == view->setup.request.id);
        fprintf(stderr, "REQUEST retry %" PRIu64 " -> %" PRIu64 "\n",
                request->data.retry_id, status.id);
        start_install(fixture, status, targets[1].target);
        break;
    case ARG_CTL_CONTINUE_SETUP:
        fputs("REQUEST continue\n", stderr);
        view->setup.phase = ARG_SETUP_CONTINUED;
        status.state = ARG_REQUEST_SUCCEEDED;
        view->setup.request = status;
        break;
    case ARG_CTL_APPLY_WEIGHT:
        fprintf(stderr, "REQUEST weight %d %u\n",
                request->data.weight.mode, request->data.weight.custom_agent_percent);
        status.state = ARG_REQUEST_SUCCEEDED;
        view->weight_request = status;
        break;
    case ARG_CTL_EXIT:
        fprintf(stderr, "REQUEST exit %d\n", request->data.exit);
        view->exit = (ArgExitView){.mode = request->data.exit, .request = status};
        break;
    }
    *id = status.id;
    ++view->revision;
    return ARG_OK;
}

static ArgResult respond_install(void *context, const ArgInstallResponse *response)
{
    Fixture *fixture = context;
    assert(fixture->view.setup.approval);
    assert(response->approval_id == fixture->approval.id);
    assert(response->install_id == fixture->view.setup.request.id);
    fprintf(stderr, "REQUEST approval %" PRIu64 " %" PRIu64 " %d\n",
            response->approval_id, response->install_id, response->decision);
    fixture->view.setup.approval = NULL;
    ++fixture->view.revision;
    return ARG_OK;
}

static ArgResult ack_terminal(void *context, ArgTerminalHandoffId id, ArgTerminalAck ack)
{
    (void)context;
    (void)id;
    (void)ack;
    abort(); /* The separate #37 fixture owns terminal handoff tests. */
}

static void publish_approval(Fixture *fixture, ArgInstallApprovalKind kind)
{
    fixture->approval = (ArgInstallApproval){
        .id = ++fixture->newest_approval, .install_id = fixture->view.setup.request.id,
        .target = fixture->progress[0].target, .kind = kind,
        .notice = "Review the official installation terms before approving this action.",
        .document_url = "https://example.invalid/install/terms",
    };
    fixture->view.setup.approval = &fixture->approval;
}

static ArgGroupMetrics unavailable_metrics(void)
{
    return (ArgGroupMetrics){
        .cpu_percent.state = ARG_METRIC_UNAVAILABLE,
        .cpu_share.state = ARG_METRIC_UNAVAILABLE,
        .memory_mib.state = ARG_METRIC_UNAVAILABLE,
    };
}

static void verify_installed_target(Fixture *fixture, ArgInstallTarget target)
{
    if (target.kind == ARG_INSTALL_TARGET_PROGRAM) {
        ArgProgramView *program = registry_program(fixture, target.data.program);
        assert(program);
        program->presence = ARG_PROGRAM_PRESENT;
        program->executable = ARG_CHECK_PASSED;
        program->runtime = ARG_CHECK_PASSED;
        program->issue = ARG_PROGRAM_ISSUE_NONE;
        program->detail = NULL;
    }
    for (size_t i = 0; i < COUNT(fixture->setup_targets); ++i) {
        ArgSetupTargetView *row = &fixture->setup_targets[i];
        if (row->target.kind == target.kind && strcmp(target_id(row->target), target_id(target)) == 0) {
            row->presence = ARG_PROGRAM_PRESENT;
            row->selectable = false;
            row->detail = NULL;
            break;
        }
    }
}

static void finish_resume(Fixture *fixture, ArgRunResumeState resume, ArgRequestState run,
                           ArgStatusError error)
{
    ArgTuiSnapshot *view = &fixture->view;
    assert(fixture->install_run_id == view->setup.request.id &&
           fixture->install_run_id == view->run_request.id &&
           view->run_request.state == ARG_REQUEST_PENDING);
    view->setup.resume.state = resume;
    view->setup.resume.error = error;
    view->run_request.state = run;
    view->run_request.error = error;
    fixture->install_run_id = 0;
}

static void publish_install_success(Fixture *fixture)
{
    ArgSetupView *setup = &fixture->view.setup;
    ArgInstallProgress *item = &fixture->progress[0];
    assert(setup->request.state == ARG_REQUEST_PENDING && item->install_id == setup->request.id);
    verify_installed_target(fixture, item->target);
    item->state = ARG_INSTALL_ITEM_INSTALLED;
    item->percent_known = false;
    setup->phase = ARG_SETUP_SUCCEEDED;
    setup->request.state = ARG_REQUEST_SUCCEEDED;
    if (fixture->install_run_id) {
        assert(item->target.kind == ARG_INSTALL_TARGET_PROGRAM && setup->resume.program &&
               strcmp(setup->resume.program, item->target.data.program) == 0);
        assert(registry_ready(registry_program(fixture, setup->resume.program)));
        finish_resume(fixture, ARG_RESUME_SUCCEEDED, ARG_REQUEST_SUCCEEDED, (ArgStatusError){0});
    }
}

static void publish_partial_install(Fixture *fixture)
{
    ArgSetupView *setup = &fixture->view.setup;
    setup->approval = NULL;
    if (fixture->install_run_id) {
        ArgStatusError error = {ARG_FAILED, "Host authorization failed"};
        setup->request.state = ARG_REQUEST_FAILED;
        setup->request.error = error;
        setup->phase = ARG_SETUP_FAILED;
        fixture->progress[0].state = ARG_INSTALL_ITEM_FAILED;
        fixture->progress[0].percent_known = false;
        fixture->progress[0].failure = ARG_INSTALL_FAILURE_AUTH;
        fixture->progress[0].error = error;
        finish_resume(fixture, ARG_RESUME_SKIPPED, ARG_REQUEST_FAILED, error);
        return;
    }
    setup->request.state = ARG_REQUEST_PARTIAL;
    setup->phase = ARG_SETUP_PARTIAL;
    verify_installed_target(fixture, fixture->progress[0].target);
    fixture->progress[0].state = ARG_INSTALL_ITEM_INSTALLED;
    fixture->progress[0].percent_known = false;
    fixture->progress[1] = (ArgInstallProgress){
        .install_id = setup->request.id, .target = targets[1].target,
        .state = ARG_INSTALL_ITEM_FAILED, .failure = ARG_INSTALL_FAILURE_AUTH,
        .error = {ARG_FAILED, "Host authorization failed"},
    };
    setup->item_count = 2;
}

static ArgResult pump(void *context)
{
    Fixture *fixture = context;
    ArgTuiSnapshot *view = &fixture->view;
    if (fixture->drop_ready) {
        assert(fixture->instances[1].id.words[1] == 101);
        fixture->drop_ready = false;
        view->instance_count = 1;
        ++view->revision;
    }
    if (fixture->finish_install_ready) {
        fixture->finish_install_ready = false;
        fixture->report_input_idle = true;
        publish_partial_install(fixture);
        ++view->revision;
    }
    char action;
    if (read(fixture->commands, &action, 1) != 1)
        return ARG_OK;
    switch (action) {
    case 'm':
        view->comparison = (ArgWeightComparison){
            .state = ARG_COMPARE_READY, .previous = {100, 100}, .current = {100, 400},
            .before = {.agent_share = 55, .seconds = 10.1}, .after = {.agent_share = 22, .seconds = 10.2}
        };
        view->agent_metrics = (ArgGroupMetrics){
            .running = 0, .monitored = 2, .cpu_percent = {ARG_METRIC_VALID, 125.5},
            .cpu_share = {ARG_METRIC_VALID, 86.0}, .memory_mib = {ARG_METRIC_VALID, 31.0},
        };
        break;
    case 'u':
        view->agent_metrics = unavailable_metrics();
        view->app_metrics = unavailable_metrics();
        break;
    case 'l': publish_approval(fixture, ARG_APPROVAL_LICENSE); break;
    case 'a': publish_approval(fixture, ARG_APPROVAL_SYSTEM_PACKAGE); break;
    case 'f': publish_approval(fixture, ARG_APPROVAL_VSCODE_TAR_FALLBACK); break;
    case 'i': publish_partial_install(fixture); break;
    case 'j': fixture->finish_install_on_enter = true; break;
    case 'h': fixture->delay_install_and_run = true; break;
    case 'p':
        assert(fixture->delayed_install_id);
        publish_install_one(fixture, (ArgRequestStatus){.id = fixture->delayed_install_id,
                                                       .state = ARG_REQUEST_PENDING},
                            fixture->delayed_install);
        fixture->delayed_install_id = 0;
        break;
    case 'v': publish_install_success(fixture); break;
    case 'b':
        verify_installed_target(fixture,
            (ArgInstallTarget){.kind = ARG_INSTALL_TARGET_PROGRAM, .data.program = "chrome"});
        break;
    case 'o': {
        ArgInstanceView temp = fixture->instances[0];
        fixture->instances[0] = fixture->instances[1];
        fixture->instances[1] = temp;
        break;
    }
    case 'g': fixture->drop_on_enter = true; break;
    case 'd':
        fixture->instances[0].stop_available = false;
        fixture->instances[0].state = ARG_INSTANCE_UNKNOWN;
        break;
    case 't':
        fixture->instances[0].termination_confirmed = true;
        view->stop_request.state = ARG_REQUEST_SUCCEEDED;
        break;
    case 'e':
        view->exit.request.state = ARG_REQUEST_PARTIAL;
        view->exit.request.error = (ArgStatusError){ARG_FAILED,
            "One scope is still running\nCodex CLI: Lifecycle Stop (result 5, errno 110)"};
        fixture->instances[0].error = (ArgStatusError){ARG_FAILED, "Scope stop failed"};
        break;
    case 'c':
        view->exit.request.state = ARG_REQUEST_SUCCEEDED;
        view->exit.all_programs_stopped = true;
        break;
    case 's': view->exit.request.state = ARG_REQUEST_SUCCEEDED; break;
    case 'x': view->exit.may_close_tui = true; break;
    case 'k':
        view->exit = (ArgExitView){.mode = ARG_EXIT_KEEP_PROGRAMS, .may_close_tui = true,
                                  .request = {.id = ++fixture->newest, .state = ARG_REQUEST_SUCCEEDED}};
        break;
    default: abort();
    }
    ++view->revision;
    return ARG_OK;
}

static const ArgTuiSnapshot *get_snapshot(const void *context)
{
    return &((const Fixture *)context)->view;
}

static void init_install_views(Fixture *fixture)
{
    memcpy(fixture->programs, catalog, sizeof(catalog));
    memcpy(fixture->setup_targets, targets, sizeof(targets));
    fixture->view.programs = fixture->programs;
    fixture->view.program_count = COUNT(fixture->programs);
    fixture->view.setup.targets = fixture->setup_targets;
    fixture->view.setup.target_count = COUNT(fixture->setup_targets);
}

static void check_busy_without_changes(Fixture *fixture, const ArgControllerRequest *request)
{
    unsigned char before[sizeof(*fixture)];
    memcpy(before, fixture, sizeof(before));
    ArgRequestId id = 99;
    assert(submit(fixture, request, &id) == ARG_BUSY);
    assert(id == 99 && memcmp(before, fixture, sizeof(before)) == 0);
}

static void fixture_event(Fixture *fixture, int writer, char event)
{
    assert(write(writer, &event, 1) == 1);
    assert(pump(fixture) == ARG_OK);
}

static void check_install_and_run_contract(ArgProgramId program_id)
{
    int commands[2];
    assert(pipe(commands) == 0);
    Fixture fixture = {.commands = commands[0]};
    init_install_views(&fixture);
    const ArgControllerRequest chrome = {.kind = ARG_CTL_COMMAND,
        .data.command = {.type = ARG_COMMAND_RUN, .data.program = "chrome"}};
    const ArgControllerRequest install = {.kind = ARG_CTL_INSTALL_ONE,
        .data.install = {.target = {.data.program = program_id}, .run_after_ready = true}};
    ArgRequestId id;
    assert(submit(&fixture, &chrome, &id) == ARG_OK && id == 1);
    fixture_event(&fixture, commands[1], 'h');
    assert(submit(&fixture, &install, &id) == ARG_OK && id == 2);
    assert(fixture.install_run_id == 2 && fixture.view.setup.request.state == ARG_REQUEST_NONE);
    assert(fixture.view.run_request.id == 1 && fixture.view.run_request.state == ARG_REQUEST_SUCCEEDED);
    check_busy_without_changes(&fixture, &chrome);

    fixture_event(&fixture, commands[1], 'p');
    assert(fixture.install_run_id == 2 && fixture.view.setup.request.id == 2 &&
           fixture.view.setup.request.state == ARG_REQUEST_PENDING &&
           fixture.view.run_request.id == 2 && fixture.view.run_request.state == ARG_REQUEST_PENDING);
    assert(registry_program(&fixture, program_id)->presence == ARG_PROGRAM_ABSENT);
    check_busy_without_changes(&fixture, &chrome);

    unsigned char before[sizeof(fixture.programs)];
    memcpy(before, fixture.programs, sizeof(before));
    fixture_event(&fixture, commands[1], 'v');
    assert(fixture.install_run_id == 0 && fixture.view.setup.request.id == 2 &&
           fixture.view.setup.request.state == ARG_REQUEST_SUCCEEDED &&
           fixture.view.run_request.id == 2 && fixture.view.run_request.state == ARG_REQUEST_SUCCEEDED);
    assert(fixture.view.setup.resume.state == ARG_RESUME_SUCCEEDED &&
           strcmp(fixture.view.setup.resume.program, program_id) == 0);
    assert(fixture.progress[0].state == ARG_INSTALL_ITEM_INSTALLED &&
           strcmp(target_id(fixture.progress[0].target), program_id) == 0);
    const ArgProgramView *installed = registry_program(&fixture, program_id);
    assert(registry_ready(installed) && installed->detail == NULL);
    for (size_t i = 0; i < COUNT(fixture.programs); ++i) {
        if (&fixture.programs[i] != installed)
            assert(memcmp(before + i * sizeof(*installed), &fixture.programs[i], sizeof(*installed)) == 0);
    }
    assert(submit(&fixture, &chrome, &id) == ARG_OK && id == 3);
    assert(fixture.view.run_request.id == 3 && fixture.view.run_request.state == ARG_REQUEST_SUCCEEDED);
    close(commands[0]);
    close(commands[1]);
}

int main(int argc, char *argv[])
{
    if (argc == 2 && strcmp(argv[1], "check-contract") == 0) {
        check_install_and_run_contract("codex");
        check_install_and_run_contract("vscode");
        return EXIT_SUCCESS;
    }
    assert(argc == 3);
    Fixture fixture = {.commands = atoi(argv[1]), .newest_approval = 100};
    active_fixture = &fixture;
    int flags = fcntl(fixture.commands, F_GETFL);
    assert(flags != -1 && fcntl(fixture.commands, F_SETFL, flags | O_NONBLOCK) == 0);
    fixture.instances[0] = (ArgInstanceView){.id = {{0, 101}}, .program = "codex",
                                            .state = ARG_INSTANCE_FAILED, .stop_available = true};
    fixture.instances[1] = (ArgInstanceView){.id = {{0, 202}}, .program = "codex",
                                            .state = ARG_INSTANCE_CLEANUP_FAILED, .stop_available = true};
    fixture.view = (ArgTuiSnapshot){
        .instances = fixture.instances, .instance_count = COUNT(fixture.instances),
        .setup = {.phase = strcmp(argv[2], "setup") == 0 ? ARG_SETUP_CHOOSING : ARG_SETUP_INACTIVE},
        .weight = {
            .desired_known = true, .desired = {250, 250},
            .desired_selection = {.mode = ARG_WEIGHT_CUSTOM, .custom_agent_percent = 50},
            .verification = ARG_WEIGHT_PENDING,
            .agent = {.applied_known = true, .applied = 100,
                      .rollback_error = {ARG_UNAVAILABLE, "Previous weight was unreadable"}},
            .app = {.applied_known = true, .applied = 250},
        },
        .agent_metrics = {.running = 0, .monitored = 2, .cpu_percent.state = ARG_METRIC_SAMPLING,
                          .cpu_share.state = ARG_METRIC_UNAVAILABLE, .memory_mib = {ARG_METRIC_VALID, 20}},
        .app_metrics = {.running = 1, .monitored = 1, .cpu_percent = {ARG_METRIC_VALID, 0},
                        .cpu_share.state = ARG_METRIC_IDLE, .memory_mib.state = ARG_METRIC_UNAVAILABLE},
    };
    init_install_views(&fixture);
    if (!strcmp(argv[2], "manual-setup")) {
        fixture.view.setup.targets = NULL;
        fixture.view.setup.target_count = 0;
        for (size_t i = 0; i < COUNT(fixture.programs); ++i) {
            fixture.programs[i].presence = ARG_PROGRAM_ABSENT;
            fixture.programs[i].executable = fixture.programs[i].runtime = ARG_CHECK_UNKNOWN;
            fixture.programs[i].issue = ARG_PROGRAM_ISSUE_NOT_FOUND;
            fixture.programs[i].detail = NULL;
        }
    } else if (!strcmp(argv[2], "run-diagnostics")) {
        fixture.programs[0] = (ArgProgramView){.id = "codex", .label = "Codex CLI",
            .group = ARG_GROUP_AGENT, .presence = ARG_PROGRAM_PRESENT,
            .executable = ARG_CHECK_PASSED, .runtime = ARG_CHECK_FAILED,
            .issue = ARG_PROGRAM_ISSUE_GUI_UNAVAILABLE,
            .detail = "No X11 display (DISPLAY is unset). Open ARG from a GUI terminal.\n"
                      "Detected executable: /fixture/codex"};
        fixture.programs[1].presence = ARG_PROGRAM_PRESENCE_UNKNOWN;
        fixture.programs[1].executable = fixture.programs[1].runtime = ARG_CHECK_UNKNOWN;
        fixture.programs[1].detail = "Installation could not be confirmed";
    }
    ArgActivityLog *log = arg_log_create();
    ArgLogEntry entry = {.level = ARG_LOG_INFO, .message = "Screen fixture started"};
    assert(log && arg_log_append(log, &entry) == ARG_OK);
    const ArgTuiController controller = {
        .context = &fixture, .submit = submit, .respond_install = respond_install,
        .ack_terminal = ack_terminal, .pump = pump, .get_snapshot = get_snapshot,
    };
    ArgResult result = arg_tui_run_with_controller(log, &controller);
    assert(arg_log_sequence(log) == 1);
    arg_log_destroy(log);
    return result == ARG_OK ? 0 : 1;
}
