#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <string.h>

#include "logger.h"

enum { LOG_CAPACITY = 256, LOG_MESSAGE_LIMIT = 4096 };

struct ArgActivityLog {
    ArgLogEntry entries[LOG_CAPACITY];
    uint64_t sequence;
    size_t count;
};

ArgActivityLog *arg_log_create(void)
{
    return calloc(1, sizeof(ArgActivityLog));
}

void arg_log_destroy(ArgActivityLog *log)
{
    if (log) {
        for (size_t i = 0; i < log->count; ++i) {
            free((void *)log->entries[i].message);
        }
        free(log);
    }
}

size_t arg_log_count(const ArgActivityLog *log)
{
    return log ? log->count : 0;
}

uint64_t arg_log_sequence(const ArgActivityLog *log)
{
    return log ? log->sequence : 0;
}

ArgResult arg_log_append(ArgActivityLog *log, const ArgLogEntry *entry)
{
    if (!log || !entry || !entry->message ||
        entry->level < ARG_LOG_INFO || entry->level > ARG_LOG_ERROR) {
        return ARG_INVALID;
    }

    size_t length = strnlen(entry->message, LOG_MESSAGE_LIMIT + 1);
    if (length > LOG_MESSAGE_LIMIT) {
        return ARG_INVALID;
    }
    char *message = malloc(length + 1);
    if (!message) {
        return ARG_FAILED;
    }
    memcpy(message, entry->message, length + 1);

    size_t slot = log->sequence % LOG_CAPACITY;
    ArgLogEntry copy = *entry;
    copy.message = message;
    free((void *)log->entries[slot].message);
    log->entries[slot] = copy;
    ++log->sequence;
    if (log->count < LOG_CAPACITY) {
        ++log->count;
    }
    return ARG_OK;
}

ArgResult arg_log_read(const ArgActivityLog *log, size_t index, ArgLogEntry *entry)
{
    if (!log || !entry || index >= log->count) {
        return ARG_INVALID;
    }
    *entry = log->entries[(log->sequence - log->count + index) % LOG_CAPACITY];
    return ARG_OK;
}
