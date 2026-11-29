/* Exercise the production ring buffer through the standalone C test rule. */
#include "../src/logger.c"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    ArgActivityLog *log = arg_log_create();
    assert(log);
    ArgLogEntry entry = {123, ARG_LOG_ERROR, "sentinel"};
    assert(arg_log_read(log, 0, &entry) == ARG_INVALID);
    assert(strcmp(entry.message, "sentinel") == 0);

    for (int i = 0; i < 260; ++i) {
        char message[16];
        snprintf(message, sizeof(message), "event %d", i);
        ArgLogEntry input = {i, ARG_LOG_WARNING, message};
        assert(arg_log_append(log, &input) == ARG_OK);
        memset(message, 'x', sizeof(message));
    }
    assert(arg_log_count(log) == 256);
    assert(arg_log_sequence(log) == 260);
    for (int i = 4; i < 260; ++i) {
        char expected[16];
        snprintf(expected, sizeof(expected), "event %d", i);
        assert(arg_log_read(log, i - 4, &entry) == ARG_OK);
        assert(entry.timestamp == i);
        assert(entry.level == ARG_LOG_WARNING);
        assert(strcmp(entry.message, expected) == 0);
    }

    /* Appending a borrowed entry can overwrite the very slot it came from. */
    assert(arg_log_read(log, 0, &entry) == ARG_OK);
    assert(arg_log_append(log, &entry) == ARG_OK);
    assert(arg_log_read(log, 255, &entry) == ARG_OK);
    assert(strcmp(entry.message, "event 4") == 0);

    char message[4098];
    memset(message, 'x', sizeof(message) - 1);
    message[sizeof(message) - 1] = '\0';
    ArgLogEntry oversize = {0, ARG_LOG_INFO, message};
    assert(arg_log_append(log, &oversize) == ARG_INVALID);
    assert(arg_log_sequence(log) == 261);
    assert(arg_log_read(log, 256, &entry) == ARG_INVALID);
    assert(strcmp(entry.message, "event 4") == 0);
    arg_log_destroy(log);
    return 0;
}
