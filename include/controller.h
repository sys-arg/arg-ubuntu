#ifndef ARG_CONTROLLER_H
#define ARG_CONTROLLER_H

#include "tui.h"

typedef struct ArgController ArgController;

/* Main-thread lifecycle. The Controller borrows log until destroy and holds
 * the per-user lock for its lifetime. On startup failure, error receives a
 * diagnostic. The worker initializes systemd on the first pump.
 */
ArgResult arg_controller_create(ArgActivityLog *log, ArgController **out,
                                char *error, size_t error_size);
ArgTuiController arg_controller_tui(ArgController *controller);
const char *arg_controller_error(const ArgController *controller);
/* Call after the TUI returns. Joins the worker before releasing state/lock. */
void arg_controller_destroy(ArgController *controller);

#endif
