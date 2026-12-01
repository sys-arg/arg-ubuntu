#include <assert.h>
#include <curses.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tui.h"

typedef struct {
    int commands;
    ArgTuiSnapshot snapshot;
    unsigned released;
    unsigned restored;
    unsigned failed;
    unsigned restore_delay;
} Fixture;

static bool fail_restoration;
static bool terminal_released;

int __real_reset_prog_mode(void);
int __wrap_reset_prog_mode(void)
{
    return fail_restoration ? ERR : __real_reset_prog_mode();
}

int __real_wgetch(WINDOW *window);
int __wrap_wgetch(WINDOW *window)
{
    assert(!terminal_released);
    return __real_wgetch(window);
}

int __real_wrefresh(WINDOW *window);
int __wrap_wrefresh(WINDOW *window)
{
    assert(!terminal_released);
    return __real_wrefresh(window);
}

static ArgResult unused_submit(void *context, const ArgControllerRequest *request,
                               ArgRequestId *id)
{
    (void)context;
    (void)request;
    (void)id;
    abort(); /* The common shell leaves feature requests to #19. */
}

static ArgResult unused_approval(void *context, const ArgInstallResponse *response)
{
    (void)context;
    (void)response;
    abort();
}

static ArgResult ack_terminal(void *context, ArgTerminalHandoffId id, ArgTerminalAck ack)
{
    Fixture *fixture = context;
    ArgTerminalHandoff *terminal = &fixture->snapshot.setup.terminal;
    assert(id == 17 && id == terminal->id);
    switch (ack) {
    case ARG_TTY_RELEASED:
        assert(!terminal_released && isendwin());
        assert(terminal->phase == ARG_TTY_RELEASE_REQUESTED);
        terminal_released = true;
        terminal->phase = ARG_TTY_AUTH_RUNNING;
        ++fixture->released;
        break;
    case ARG_TTY_RESTORED:
        assert(terminal_released && !fail_restoration);
        assert(terminal->phase == ARG_TTY_RESTORE_REQUESTED);
        fixture->restore_delay = 2;
        ++fixture->restored;
        break;
    case ARG_TTY_RESTORE_FAILED:
        assert(terminal_released && fail_restoration);
        assert(terminal->phase == ARG_TTY_RESTORE_REQUESTED);
        ++fixture->failed;
        break;
    default:
        abort();
    }
    ++fixture->snapshot.revision;
    return ARG_OK;
}

static ArgResult pump(void *context)
{
    Fixture *fixture = context;
    ArgTuiSnapshot *snapshot = &fixture->snapshot;
    if (fixture->restore_delay && --fixture->restore_delay == 0) {
        terminal_released = false;
        snapshot->setup.terminal = (ArgTerminalHandoff){0};
        ++snapshot->revision;
    }
    char key;
    if (read(fixture->commands, &key, 1) != 1)
        return ARG_OK;

    switch (key) {
    case 'p':
        snapshot->exit = (ArgExitView){
            .mode = ARG_EXIT_STOP_ALL, .request = {.id = 1, .state = ARG_REQUEST_PENDING}
        };
        break;
    case 'f':
        snapshot->exit.request.state = ARG_REQUEST_PARTIAL;
        break;
    case 'c':
        /* Successful completion still waits for terminal-close permission. */
        snapshot->exit.mode = ARG_EXIT_STOP_ALL;
        snapshot->exit.request = (ArgRequestStatus){.id = 2, .state = ARG_REQUEST_SUCCEEDED};
        snapshot->exit.all_programs_stopped = true;
        break;
    case 'x':
        snapshot->exit.may_close_tui = true;
        break;
    case 'k':
        snapshot->exit = (ArgExitView){
            .mode = ARG_EXIT_KEEP_PROGRAMS,
            .request = {.id = 4, .state = ARG_REQUEST_SUCCEEDED},
            .may_close_tui = true
        };
        break;
    case 'h':
        snapshot->setup.terminal = (ArgTerminalHandoff){
            .id = 17, .install_id = 3, .phase = ARG_TTY_RELEASE_REQUESTED
        };
        break;
    case 'r':
        assert(terminal_released && snapshot->setup.terminal.phase == ARG_TTY_AUTH_RUNNING);
        snapshot->setup.terminal.phase = ARG_TTY_RESTORE_REQUESTED;
        break;
    default:
        abort();
    }
    ++snapshot->revision;
    return ARG_OK;
}

static const ArgTuiSnapshot *get_snapshot(const void *context)
{
    const Fixture *fixture = context;
    return &fixture->snapshot;
}

int main(int argc, char *argv[])
{
    assert(argc == 3);
    fail_restoration = strcmp(argv[2], "fail") == 0;
    Fixture fixture = {.commands = atoi(argv[1])};
    int flags = fcntl(fixture.commands, F_GETFL);
    assert(flags != -1 && fcntl(fixture.commands, F_SETFL, flags | O_NONBLOCK) == 0);
    const ArgGroupMetrics unavailable = {
        .cpu_percent.state = ARG_METRIC_UNAVAILABLE,
        .cpu_share.state = ARG_METRIC_UNAVAILABLE,
        .memory_mib.state = ARG_METRIC_UNAVAILABLE
    };
    fixture.snapshot.agent_metrics = unavailable;
    fixture.snapshot.app_metrics = unavailable;

    ArgActivityLog *log = arg_log_create();
    assert(log);
    const ArgTuiController incomplete = {0};
    assert(arg_tui_run_with_controller(log, &incomplete) == ARG_INVALID);
    const ArgTuiController controller = {
        .context = &fixture, .submit = unused_submit, .respond_install = unused_approval,
        .ack_terminal = ack_terminal, .pump = pump, .get_snapshot = get_snapshot
    };
    assert(arg_tui_run_with_controller(NULL, &controller) == ARG_INVALID);
    const ArgResult result = arg_tui_run_with_controller(log, &controller);
    assert(arg_log_sequence(log) == 0);
    arg_log_destroy(log);
    fprintf(stderr, "released=%u restored=%u failed=%u\n",
            fixture.released, fixture.restored, fixture.failed);
    return result == (fail_restoration ? ARG_FAILED : ARG_OK) ? 0 : 1;
}
