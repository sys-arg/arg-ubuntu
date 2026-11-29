#ifndef ARG_TUI_H
#define ARG_TUI_H

#include "arg_types.h"
#include "logger.h"

/* A/B/C review draft. Commands are emitted from the UI on the main thread. */
typedef enum {
    ARG_COMMAND_RUN,
    ARG_COMMAND_APPLY_WEIGHTS,
    ARG_COMMAND_STOP,
    ARG_COMMAND_EXIT
} ArgCommandType;

typedef struct {
    ArgCommandType type;
    union {
        ArgProgramId program;
        ArgWeights weights;
        ArgInstanceId instance;
    } data;
} ArgCommand;

/* The command is borrowed for the call. ARG_OK means the controller accepted
 * the request. Completion comes from observed state and events. Unsupported
 * operations return ARG_UNSUPPORTED. Only the backend can mutate its state.
 */
typedef ArgResult (*ArgCommandHandler)(void *context, const ArgCommand *command);

/* Runs synchronously on the main thread. The caller owns log and context.
 * on_idle, when provided, drains backend events into the log on that thread.
 * The optional handler receives Exit. ARG_OK permits the UI to close.
 * Both callbacks are borrowed for the duration of this call.
 */
ArgResult arg_tui_run(ArgActivityLog *log, ArgCommandHandler handler,
                      void (*on_idle)(void *context), void *context);

#endif
