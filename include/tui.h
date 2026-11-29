#ifndef ARG_TUI_H
#define ARG_TUI_H

#include "arg_types.h"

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

#endif
