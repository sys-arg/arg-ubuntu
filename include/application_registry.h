#ifndef ARG_APPLICATION_REGISTRY_H
#define ARG_APPLICATION_REGISTRY_H

#include "controller_view.h"
#include "state_io.h"

typedef struct ArgRegistry ArgRegistry;
typedef struct ArgRegistryScan ArgRegistryScan;

typedef enum {
    ARG_REGISTRY_NOT_SCANNED,
    ARG_REGISTRY_SCANNING,
    ARG_REGISTRY_CURRENT,
    ARG_REGISTRY_FAILED
} ArgRegistryState;

typedef enum {
    ARG_REGISTRY_REASON_NONE,
    ARG_REGISTRY_NOT_FOUND,
    ARG_REGISTRY_PERMISSION,
    ARG_REGISTRY_FILE_TYPE,
    ARG_REGISTRY_FORMAT,
    ARG_REGISTRY_ARCHITECTURE,
    ARG_REGISTRY_WINDOWS_EXE,
    ARG_REGISTRY_WINDOWS_NPM,
    ARG_REGISTRY_VSCODE_WSL,
    ARG_REGISTRY_VSCODE_REMOTE,
    ARG_REGISTRY_OUTSIDE_ROOT,
    ARG_REGISTRY_LINK_LOOP,
    ARG_REGISTRY_BROKEN_LINK,
    ARG_REGISTRY_REPLACED,
    ARG_REGISTRY_UNVERIFIED_PRODUCT,
    ARG_REGISTRY_INSPECTION_FAILED,
    ARG_REGISTRY_DEPENDENCY_MISSING,
    ARG_REGISTRY_GUI_UNAVAILABLE,
    ARG_REGISTRY_UNCONFIRMED,
    ARG_REGISTRY_ROOT_FAILED,
    ARG_REGISTRY_RESOURCES,
    ARG_REGISTRY_CANCELLED,
    ARG_REGISTRY_MANAGED_ALIAS
} ArgRegistryReason;

typedef struct {
    ArgRegistryState state;
    uint64_t attempt;     /* Advances when a scan is started. */
    uint64_t generation;  /* Last successful publication. Zero before the first. */
    ArgResult result;
    ArgRegistryReason reason;
} ArgRegistryStatus;

typedef enum {
    ARG_REGISTRY_SOURCE_NONE,
    ARG_REGISTRY_SOURCE_MANAGED,
    ARG_REGISTRY_SOURCE_PATH,
    ARG_REGISTRY_SOURCE_OFFICIAL
} ArgRegistrySource;

typedef enum {
    ARG_REGISTRY_XTERM,
    ARG_REGISTRY_SYSTEMD_RUN,
    ARG_REGISTRY_USER_MANAGER,
    ARG_REGISTRY_X11,
    ARG_REGISTRY_WAYLAND,
    ARG_REGISTRY_NODE,
    ARG_REGISTRY_INTERPRETER
} ArgRegistryDependencyId;

typedef struct {
    ArgRegistryDependencyId id;
    ArgCheckState state;
    ArgRegistryReason reason;
    const char *detail;
    /* xterm installation presence for Setup, independent of state (usability).
     * Other dependencies currently leave this Unknown. */
    ArgProgramPresence presence;
} ArgRegistryDependency;

typedef struct {
    const char *path; /* Absolute name as encountered, including any link. */
    ArgRegistrySource source;
    ArgRegistryReason reason; /* NONE for the selected candidate. */
} ArgRegistryCandidate;

typedef struct {
    ArgProgramView view;
    ArgRegistrySource source;
    ArgRegistryReason reason;
    const char *path;    /* Verified entry to use, or NULL. */
    const char *target;  /* Verified native payload, or NULL. */
    const char *version; /* NULL when unconfirmed. */
    const ArgRegistryCandidate *candidates;
    size_t candidate_count;
    const ArgRegistryDependency *dependencies;
    size_t dependency_count;
} ArgRegistryProgram;

/* The owner serializes all Registry calls. A scan belongs to the caller after
 * begin; only collect runs on a worker. Transfer it with synchronization
 * (e.g. thread join or a synchronized queue). Keep io live until collect returns.
 * Environment and cwd must be stable during begin. Relative or empty PATH
 * elements use the directory pinned at begin. Collect checks those entries
 * as needed. An earlier candidate without a verifiable absolute path can
 * leave that lookup Unknown. No external probes or traversal in begin/publish.
 * Absent optional environment is valid.
 * The collecting thread reaps its own probe children. Keep normal waitpid
 * semantics and do not reap those children from a process-wide handler.
 */
ArgResult arg_registry_create(ArgRegistry **out);
void arg_registry_destroy(ArgRegistry *registry);
ArgResult arg_registry_begin(ArgRegistry *registry, ArgRegistryScan **out);
ArgResult arg_registry_collect(ArgRegistryScan *scan, const ArgStateIo *io);

/* On a matching pending scan, publish consumes *scan and clears the pointer,
 * including after failure. A late result for the same Registry is consumed
 * and returns ARG_UNAVAILABLE. A foreign scan is rejected without consuming it.
 * Publishing an uncollected scan reports failed dispatch. To cancel before a
 * worker returns, retire the attempt by number. Publish the returned late scan
 * to release it. All scans must be returned before destroying the Registry.
 */
ArgResult arg_registry_publish(ArgRegistry *registry, ArgRegistryScan **scan);
ArgResult arg_registry_cancel(ArgRegistry *registry, uint64_t attempt);
ArgRegistryStatus arg_registry_status(const ArgRegistry *registry);

/* These lookups borrow the last successfully published data, even after
 * failure. Before the first publication the static catalog is available with
 * Unknown checks. Records, arrays and text remain valid until successful
 * publication or destruction. Use current_view for Controller publication.
 */
ArgResult arg_registry_find(const ArgRegistry *registry, ArgProgramId id,
                            const ArgRegistryProgram **out);
ArgResult arg_registry_group(const ArgRegistry *registry, ArgGroupId group,
                             const ArgRegistryProgram **out, size_t *count);
ArgResult arg_registry_dependencies(const ArgRegistry *registry, ArgProgramId id,
                                    const ArgRegistryDependency **out,
                                    size_t *count);
ArgResult arg_registry_current_view(const ArgRegistry *registry, ArgProgramId id,
                                    ArgProgramView *out);

/* verified_path needs a current validated executable; ready_path also needs
 * current successful runtime checks. Both reset out on failure. Copy the
 * path and argv before an asynchronous handoff and check generation before
 * delegation. These paths represent observations, so the execution owner must
 * revalidate the path and launch environment when it uses them. Launchers
 * with PATH dependencies require the same PATH and relative lookup base.
 */
ArgResult arg_registry_verified_path(const ArgRegistry *registry, ArgProgramId id,
                                     const char **out);
ArgResult arg_registry_ready_path(const ArgRegistry *registry, ArgProgramId id,
                                  const char **out);
const char *arg_registry_reason_text(ArgRegistryReason reason);

#endif
