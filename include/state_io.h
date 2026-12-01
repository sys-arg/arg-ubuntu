#ifndef ARG_STATE_IO_H
#define ARG_STATE_IO_H

#include <stddef.h>

#include "arg_types.h"

typedef struct ArgStateIo ArgStateIo;

typedef enum {
    ARG_STATE_ROOT,
    ARG_STATE_INSTANCES,
    ARG_STATE_APPS
} ArgStateDirectory;

/* Opens or creates the state, state/instances and data/arg/apps directories.
 * Unset, empty or relative XDG bases use the defaults under absolute HOME.
 * Managed directories must be private and owned by the effective user.
 * Newly created directories are published with mode 0700.
 * The caller owns *out on success. Environment changes require synchronization.
 */
ArgResult arg_state_io_open(ArgStateIo **out);

/* Close after all operations on io finish. Outstanding file FDs are independent. */
void arg_state_io_close(ArgStateIo *io);

/* Query the installation root selected at initialization, regardless of later
 * HOME or XDG changes. Requires a live io and both output pointers. On ARG_OK,
 * *out_path is an owned absolute path (free) and *out_dir_fd is an owned
 * close-on-exec directory FD (close). Both resources outlive io independently.
 * Success means the path and FD identified the same directory when checked.
 * The path can change during the lookup or after return, while the FD stays
 * pinned. Child traversal, read and write permissions are checked by the
 * corresponding filesystem operations.
 * Returns ARG_INVALID for NULL arguments and ARG_FAILED for validation or
 * resource failures. On failure, supplied outputs are set to NULL and -1.
 * Calls may share a live io with separate outputs. Close io after they finish.
 */
ArgResult arg_state_apps_root(const ArgStateIo *io, char **out_path,
                              int *out_dir_fd);

/* name is a single filename in directory. The lock and temp names are reserved.
 * Opens a user-owned regular file. ARG_UNAVAILABLE indicates a missing file.
 * On success the caller owns a close-on-exec read FD.
 */
ArgResult arg_state_open_read(const ArgStateIo *io, ArgStateDirectory directory,
                              const char *name, int *out_fd);

/* Replaces name atomically after setting mode 0600, writing and syncing.
 * A reader holding the previous FD can still read the previous contents.
 * The caller supplies serialized bytes and owns serialization and recovery.
 * The directory entry has no power-loss durability guarantee.
 */
ArgResult arg_state_write(const ArgStateIo *io, ArgStateDirectory directory,
                          const char *name, const void *data, size_t size);

/* Acquire a nonblocking exclusive lock for the effective UID at
 * /run/user/<uid>/arg/controller.lock, independent of HOME and XDG settings.
 * Requires a live io handle. ARG_BUSY indicates a competing holder.
 * Missing or unsafe runtime paths return ARG_FAILED. Callers must abort
 * Controller startup on lock failure. Other state I/O remains available.
 * Keep the close-on-exec FD open for the Controller lifetime. Close it to release
 * the lock, including in any fork-only child that doesn't need the descriptor.
 * The lock file remains in place so contenders always use the same inode.
 * A safe existing lock lacking owner read/write is repaired on that inode.
 */
ArgResult arg_state_lock(const ArgStateIo *io, int *out_fd);

/* Invalid arguments or invalid path components return ARG_INVALID. Other I/O
 * or safety check failures return ARG_FAILED. Output pointers/FDs are reset to
 * NULL/-1 on failure when supplied. Operations can share a live io handle.
 */

#endif
