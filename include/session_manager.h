#ifndef ARG_SESSION_MANAGER_H
#define ARG_SESSION_MANAGER_H

#include <stddef.h>
#include "arg_types.h"

#define ARG_SESSION_PATH_MAX 4096

typedef struct ArgSession ArgSession;

/* Worker-thread operations. A private per-instance directory is created under
 * the owned XDG_RUNTIME_DIR (or /run/user/<uid>). Never uses an existing browser
 * profile. release removes empty directories only; #21 owns later profile
 * cleanup after confirming that no process still uses it. */
ArgResult arg_session_create(ArgInstanceId id, ArgSession **out);
const char *arg_session_profile(const ArgSession *session);
void arg_session_release(ArgSession *session);

typedef struct {
    pid_t pid;
    pid_t parent;
    uid_t uid;
    uint64_t start_time; /* /proc/<pid>/stat field 22, clock ticks since boot. */
    dev_t executable_device;
    ino_t executable_inode;
    char cgroup[ARG_SESSION_PATH_MAX];
} ArgSessionPid;

/* Read-only identity observation, bracketed by start-time checks. Zombies and
 * missing processes return UNAVAILABLE; inaccessible/inconsistent observations
 * return FAILED. Neither result proves exit. Output changes only on success. */
ArgResult arg_session_inspect(pid_t pid, ArgSessionPid *out);

#endif
