#ifndef ARG_TYPES_H
#define ARG_TYPES_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/* A/B/C review draft. Enum values and struct layouts are in-memory only. */
typedef enum {
    ARG_OK = 0,
    ARG_INVALID,
    ARG_UNAVAILABLE,
    ARG_UNSUPPORTED,
    ARG_BUSY,
    ARG_FAILED
} ArgResult;

typedef enum {
    ARG_GROUP_AGENT,
    ARG_GROUP_APP
} ArgGroupId;

/* Canonical catalog key with static lifetime, as assigned by the catalog. */
typedef const char *ArgProgramId;

/* Proposed opaque ID copied by value. Stable across recovery, never a PID. */
typedef struct {
    uint64_t words[2];
} ArgInstanceId;

typedef enum {
    ARG_INSTANCE_UNKNOWN,
    ARG_INSTANCE_STARTING,
    ARG_INSTANCE_RUNNING,
    ARG_INSTANCE_STOPPING,
    ARG_INSTANCE_EXITED,
    ARG_INSTANCE_FAILED,
    ARG_INSTANCE_CLEANUP_FAILED
} ArgInstanceState;

typedef enum {
    ARG_INSTALL_UNKNOWN,
    ARG_INSTALL_ABSENT,
    ARG_INSTALL_IN_PROGRESS,
    ARG_INSTALL_READY,
    ARG_INSTALL_FAILED
} ArgInstallState;

/* Legacy installer payload, delivered by value in ArgInstallWorkerEvent.
 * READY confirms the installer step. Registry verifies launch readiness.
 */
typedef struct {
    ArgProgramId program;
    ArgInstallState state;
    ArgResult result;
} ArgInstallEvent;

typedef struct {
    uint64_t agent;
    uint64_t app;
} ArgWeights;

/* UI owns draft; policy owns desired; applied holds observed kernel values.
 * A false applied flag means unknown for that group.
 */
typedef struct {
    ArgWeights draft;
    ArgWeights desired;
    ArgWeights applied;
    bool agent_applied_known;
    bool app_applied_known;
} ArgWeightState;

/* The module that owns a direct child is the sole waitpid() caller for its
 * PID. Ownership must be registered before observation or explicitly handed
 * off with no overlap. UI and Monitor consume published status only.
 */
#endif
