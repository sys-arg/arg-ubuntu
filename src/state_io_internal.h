#ifndef ARG_STATE_IO_INTERNAL_H
#define ARG_STATE_IO_INTERNAL_H

#include "state_io.h"

/* Controller-lock scope, independent of HOME and XDG. The caller holds the
 * Controller lock and owns the returned close-on-exec directory descriptor. */
int arg_state_runtime_open(void);
ArgResult arg_state_read_at(int directory, const char *name, int *out_fd);
ArgResult arg_state_write_at(int directory, const char *name, const void *data, size_t size);

#endif
