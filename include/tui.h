#ifndef ARG_TUI_H
#define ARG_TUI_H

#include "controller_view.h"
#include "logger.h"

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

/* Runs the common shell synchronously on the main thread. The caller owns log,
 * controller and context until return. The complete callback table is required.
 * Feature screens supply user requests and approval responses.
 *
 * The Controller starts with the terminal available to the TUI. On release,
 * the TUI stops reading and rendering until the Controller returns foreground
 * ownership and the TUI successfully restores its modes. The Controller owns
 * the host child and any outstanding terminal handoff on an error return.
 *
 * ARG_OK means a completed Exit authorized closing and terminal cleanup.
 * Invalid or missing arguments return ARG_INVALID, an unavailable terminal
 * returns ARG_UNAVAILABLE, and a loop or terminal handoff failure returns
 * ARG_FAILED. A failed restoration ends the loop without resuming ncurses.
 */
ArgResult arg_tui_run_with_controller(ArgActivityLog *log,
                                      const ArgTuiController *controller);

#endif
