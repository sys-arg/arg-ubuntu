#ifndef ARG_LOGGER_H
#define ARG_LOGGER_H

#include <stddef.h>
#include <time.h>

#include "arg_types.h"

/* A/B/C review draft. Calls and ownership stay on the main thread. */
typedef struct ArgActivityLog ArgActivityLog;

typedef enum {
    ARG_LOG_INFO,
    ARG_LOG_WARNING,
    ARG_LOG_ERROR
} ArgLogLevel;

typedef struct {
    time_t timestamp;
    ArgLogLevel level;
    const char *message;
} ArgLogEntry;

/* Main-thread lifecycle. A successful append advances the sequence by one.
 * The retained entries occupy [sequence - count, sequence).
 */
ArgActivityLog *arg_log_create(void);
void arg_log_destroy(ArgActivityLog *log);
size_t arg_log_count(const ArgActivityLog *log);
uint64_t arg_log_sequence(const ArgActivityLog *log);

/* Copies entry and message into the bounded log on success. */
ArgResult arg_log_append(ArgActivityLog *log, const ArgLogEntry *entry);

/* Index 0 is the oldest retained entry. The returned message is borrowed
 * until the next mutation or destruction. Returns ARG_INVALID for an
 * invalid index or NULL argument and writes output only on success.
 */
ArgResult arg_log_read(const ArgActivityLog *log, size_t index, ArgLogEntry *entry);

#endif
