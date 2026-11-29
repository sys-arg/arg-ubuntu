#include <signal.h>
#include <stdio.h>

#include "tui.h"

static volatile sig_atomic_t event_pending;

typedef struct {
    ArgActivityLog *log;
    uint64_t expected_sequence;
} Fixture;

static void notify(int signal_number)
{
    (void)signal_number;
    event_pending = 1;
}

static void publish_event(void *context)
{
    Fixture *fixture = context;
    if (event_pending) {
        event_pending = 0;
        ArgLogEntry entry = {time(NULL), ARG_LOG_WARNING, "New event received"};
        ++fixture->expected_sequence;
        arg_log_append(fixture->log, &entry);
    }
}

int main(void)
{
    ArgActivityLog *log = arg_log_create();
    if (!log) {
        return 1;
    }
    char message[256];
    for (int i = 0; i < 80; ++i) {
        snprintf(message, sizeof(message),
                 "Event %02d 한글과 터미널의 너비를 확인하는 활동 로그입니다. 測試 Unicode clipping.",
                 i);
        ArgLogEntry entry = {time(NULL), ARG_LOG_INFO, message};
        if (arg_log_append(log, &entry) != ARG_OK) {
            arg_log_destroy(log);
            return 1;
        }
    }
    if (signal(SIGUSR1, notify) == SIG_ERR) {
        arg_log_destroy(log);
        return 1;
    }
    Fixture fixture = {log, arg_log_sequence(log)};
    ArgResult result = arg_tui_run(log, NULL, publish_event, &fixture);
    bool expected_events = arg_log_sequence(log) == fixture.expected_sequence;
    arg_log_destroy(log);
    return result != ARG_OK || !expected_events;
}
