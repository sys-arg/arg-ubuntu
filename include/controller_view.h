#ifndef ARG_CONTROLLER_VIEW_H
#define ARG_CONTROLLER_VIEW_H

#include <stddef.h>

#include "arg_types.h"
#include "monitor.h"

/* Commands from the original TUI and the ARG_CTL_COMMAND request kind. */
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

/* Counters are scoped to the Controller session and their own ID kind.
 * Zero denotes no ID. Issued IDs are never reused within that scope.
 */
typedef uint64_t ArgRequestId;
typedef uint64_t ArgInstallApprovalId;
typedef uint64_t ArgTerminalHandoffId;

typedef struct {
    ArgResult result;
    const char *detail;
} ArgStatusError;

typedef enum {
    ARG_REQUEST_NONE,
    ARG_REQUEST_PENDING,
    ARG_REQUEST_SUCCEEDED,
    ARG_REQUEST_PARTIAL,
    ARG_REQUEST_FAILED
} ArgRequestState;

typedef struct {
    ArgRequestId id; /* Zero only when state is ARG_REQUEST_NONE. */
    ArgRequestState state;
    ArgStatusError error;
} ArgRequestStatus;

typedef enum {
    ARG_PROGRAM_PRESENCE_UNKNOWN,
    ARG_PROGRAM_ABSENT,
    ARG_PROGRAM_PRESENT
} ArgProgramPresence;

typedef enum {
    ARG_CHECK_UNKNOWN,
    ARG_CHECK_PASSED,
    ARG_CHECK_FAILED
} ArgCheckState;

typedef enum {
    ARG_PROGRAM_ISSUE_NONE,
    ARG_PROGRAM_ISSUE_NOT_FOUND,
    ARG_PROGRAM_ISSUE_NO_EXEC_PERMISSION,
    ARG_PROGRAM_ISSUE_UNSUPPORTED_LAUNCHER,
    ARG_PROGRAM_ISSUE_MISSING_DEPENDENCY,
    ARG_PROGRAM_ISSUE_GUI_UNAVAILABLE,
    ARG_PROGRAM_ISSUE_DISCOVERY_FAILED
} ArgProgramIssue;

/* Ready requires PRESENT and both checks PASSED in a Registry result.
 * Presence alone includes installations that are currently unable to run.
 */
typedef struct {
    ArgProgramId id;
    ArgGroupId group;
    const char *label;
    ArgProgramPresence presence;
    ArgCheckState executable;
    ArgCheckState runtime;
    ArgProgramIssue issue;
    const char *detail;
} ArgProgramView;

typedef enum { ARG_DEPENDENCY_XTERM } ArgDependencyId;

typedef enum {
    ARG_INSTALL_TARGET_PROGRAM,
    ARG_INSTALL_TARGET_DEPENDENCY
} ArgInstallTargetKind;

typedef struct {
    ArgInstallTargetKind kind;
    union {
        ArgProgramId program;
        ArgDependencyId dependency;
    } data;
} ArgInstallTarget;

/* An installer publishes this envelope with the ID and target assigned when
 * its step started. For a program, event.program is the canonical target key.
 * For a dependency it is NULL. The queue copies the value and owns a copy of
 * non-NULL detail until delivery. The consumer copies any retained detail.
 *
 * Accept only the active installation's ID and a target with an active
 * corresponding step. Ignore events from retired jobs or steps. Retire a
 * step's producer and its pending events before restarting that same target
 * under the same ID. ARG_INSTALL_READY starts Registry verification.
 */
typedef struct {
    ArgRequestId install_id;
    ArgInstallTarget target;
    ArgInstallEvent event;
    const char *detail;
} ArgInstallWorkerEvent;

/* xterm is independently selectable when eligible. required_by lists the
 * affected Agent programs. Install planning includes each dependency once.
 */
typedef struct {
    ArgInstallTarget target;
    const char *label;
    ArgProgramPresence presence;
    bool selectable;
    const ArgProgramId *required_by;
    size_t required_by_count;
    const char *detail;
} ArgSetupTargetView;

typedef enum {
    ARG_INSTALL_ITEM_QUEUED,
    ARG_INSTALL_ITEM_AWAITING_APPROVAL,
    ARG_INSTALL_ITEM_AUTHENTICATING,
    ARG_INSTALL_ITEM_IN_PROGRESS,
    ARG_INSTALL_ITEM_VERIFYING,
    ARG_INSTALL_ITEM_INSTALLED,
    ARG_INSTALL_ITEM_SKIPPED,
    ARG_INSTALL_ITEM_DECLINED,
    ARG_INSTALL_ITEM_FAILED
} ArgInstallItemState;

typedef enum {
    ARG_INSTALL_FAILURE_NONE,
    ARG_INSTALL_FAILURE_LICENSE_DECLINED,
    ARG_INSTALL_FAILURE_PERMISSION_DECLINED,
    ARG_INSTALL_FAILURE_AUTH,
    ARG_INSTALL_FAILURE_FALLBACK_DECLINED,
    ARG_INSTALL_FAILURE_TERMINAL,
    ARG_INSTALL_FAILURE_WORKER,
    ARG_INSTALL_FAILURE_REGISTRY
} ArgInstallFailure;

/* INSTALLED reflects the verified installation. Use ArgProgramView for
 * launch readiness. percent is in [0, 100] when percent_known is true.
 */
typedef struct {
    ArgRequestId install_id;
    ArgInstallTarget target;
    ArgInstallItemState state;
    ArgInstallFailure failure;
    bool percent_known;
    unsigned percent;
    ArgStatusError error;
} ArgInstallProgress;

typedef enum {
    ARG_APPROVAL_LICENSE,
    ARG_APPROVAL_SYSTEM_PACKAGE,
    ARG_APPROVAL_VSCODE_TAR_FALLBACK
} ArgInstallApprovalKind;

/* The notice identifies the concrete action and terms. document_url is optional.
 * Each action requires its own approval. Approval contains no credentials.
 */
typedef struct {
    ArgInstallApprovalId id;
    ArgRequestId install_id;
    ArgInstallTarget target;
    ArgInstallApprovalKind kind;
    const char *notice;
    const char *document_url;
} ArgInstallApproval;

typedef enum {
    ARG_APPROVAL_ACCEPT = 1,
    ARG_APPROVAL_DECLINE
} ArgInstallDecision;

typedef struct {
    ArgInstallApprovalId approval_id;
    ArgRequestId install_id;
    ArgInstallDecision decision;
} ArgInstallResponse;

/* RELEASE_REQUESTED gives the TUI a chance to return the terminal to shell
 * mode. After RELEASED, the Controller owns the handoff and may arrange
 * foreground access for the host sudo -v child. RESTORE_REQUESTED means it
 * reaped the child (if any) and returned foreground ownership to the TUI.
 * Only successful authentication followed by RESTORED permits sudo -n for
 * the approved step. A release, authentication or restoration failure
 * prevents that step. After processing RESTORED, publish IDLE before the
 * TUI resumes input and drawing. The Controller owns authorization and
 * child reaping.
 */
typedef enum {
    ARG_TTY_IDLE,
    ARG_TTY_RELEASE_REQUESTED,
    ARG_TTY_AUTH_RUNNING,
    ARG_TTY_RESTORE_REQUESTED
} ArgTerminalPhase;

typedef struct {
    ArgTerminalHandoffId id;
    ArgRequestId install_id;
    ArgTerminalPhase phase;
} ArgTerminalHandoff;

typedef enum {
    ARG_TTY_RELEASED = 1,
    ARG_TTY_RELEASE_FAILED,
    ARG_TTY_RESTORED,
    ARG_TTY_RESTORE_FAILED
} ArgTerminalAck;

typedef enum {
    ARG_SETUP_INACTIVE,
    ARG_SETUP_CHOOSING,
    ARG_SETUP_INSTALLING,
    ARG_SETUP_SUCCEEDED,
    ARG_SETUP_PARTIAL,
    ARG_SETUP_FAILED,
    ARG_SETUP_CONTINUED
} ArgSetupPhase;

typedef enum {
    ARG_RESUME_NONE,
    ARG_RESUME_WAITING,
    ARG_RESUME_STARTING,
    ARG_RESUME_SUCCEEDED,
    ARG_RESUME_SKIPPED,
    ARG_RESUME_FAILED
} ArgRunResumeState;

typedef struct {
    ArgProgramId program;
    ArgRunResumeState state;
    ArgStatusError error;
} ArgRunResume;

/* phase describes Setup itself. For install-and-run, the response also
 * includes resume under the same request.id. Installation success followed
 * by skipped or failed launch is a PARTIAL request. Approval is NULL when
 * none is open. License refusal blocks that step. Permission refusal or APT
 * failure may lead to a separate VS Code fallback approval once the terminal
 * is available. Independent targets can still proceed.
 */
typedef struct {
    ArgSetupPhase phase;
    ArgRequestStatus request;
    ArgRunResume resume;
    const ArgSetupTargetView *targets;
    size_t target_count;
    const ArgInstallProgress *items;
    size_t item_count;
    const ArgInstallApproval *approval;
    ArgTerminalHandoff terminal;
} ArgSetupView;

typedef enum {
    ARG_WEIGHT_BALANCED,
    ARG_WEIGHT_TO_APP,
    ARG_WEIGHT_TO_AGENT,
    ARG_WEIGHT_CUSTOM
} ArgWeightMode;

/* Agent percentage is 1 through 99 for CUSTOM and zero for presets. Policy
 * converts Custom to 5*p / 5*(100-p) and presets to 100/100, 100/400 or
 * 400/100. Persist the explicit mode, including Custom with a preset pair.
 */
typedef struct {
    ArgWeightMode mode;
    unsigned custom_agent_percent;
} ArgWeightSelection;

typedef enum {
    ARG_WEIGHT_PENDING,
    ARG_WEIGHT_APPLIED,
    ARG_WEIGHT_MISMATCH
} ArgWeightVerification;

typedef enum {
    ARG_WEIGHT_UPDATE_NONE,
    ARG_WEIGHT_UPDATE_UNCHANGED,
    ARG_WEIGHT_UPDATE_REQUESTED,
    ARG_WEIGHT_UPDATE_CHANGED,
    ARG_WEIGHT_UPDATE_FAILED
} ArgWeightUpdate;

typedef enum {
    ARG_WEIGHT_ROLLBACK_NONE,
    ARG_WEIGHT_ROLLBACK_PENDING,
    ARG_WEIGHT_ROLLBACK_VERIFIED,
    ARG_WEIGHT_ROLLBACK_FAILED
} ArgWeightRollback;

/* applied is the reobserved kernel value when applied_known is true, also
 * after rollback. REQUESTED records a write request. CHANGED indicates an
 * observed change. The three errors describe independent stages of the last
 * attempt. ROLLBACK_NONE means no rollback was requested. If ENOENT repair
 * had no observed prior weight, publish ROLLBACK_NONE with ARG_UNAVAILABLE
 * and the reason in rollback_error. Controller and TUI must preserve and
 * surface this diagnostic even when rollback is ROLLBACK_NONE.
 */
typedef struct {
    bool applied_known;
    uint64_t applied;
    ArgWeightUpdate update;
    ArgWeightRollback rollback;
    ArgStatusError update_error;
    ArgStatusError verify_error;
    ArgStatusError rollback_error;
} ArgWeightSliceView;

/* desired is the validated, persisted selection and pair. A storage failure
 * leaves the prior desired and kernel values in place and fails the request.
 * Rollback preserves desired. The policy module supplies verification.
 * Controller and TUI carry that state through without deriving it from
 * applied_known or comparing the applied and desired values.
 *
 * An unsettled apply or rollback keeps verification PENDING even if both
 * applied values are known. Policy defers competing writes and rejects new
 * policy requests with ARG_BUSY while waiting. To settle a timed-out write,
 * observe its requested cpu.weight on the original Unit. A time limit or
 * Controller recreation is not evidence of cancellation or completion.
 * Observing the target is a kernel check and does not prove that D-Bus has
 * no outstanding requests.
 *
 * Once no write is unsettled, policy verifies both Unit identities and
 * kernel values. Report APPLIED if both values match desired, or MISMATCH
 * if either differs. Unknown desired, an unverified Unit, or a missing
 * measurement keeps verification PENDING.
 */
typedef struct {
    bool desired_known;
    ArgWeightSelection desired_selection;
    ArgWeights desired;
    ArgWeightVerification verification;
    ArgWeightSliceView agent;
    ArgWeightSliceView app;
} ArgPolicyWeightView;

/* main_pid is valid only if confirmed. stop_available is a UI hint: identity,
 * ownership and a safe target (including required PID reentry) must be
 * verified before control, also for FAILED, CLEANUP_FAILED and UNKNOWN.
 * An active stop or confirmed termination disables another Stop. PID lookup
 * failure alone cannot confirm termination. Confirm it only after actual
 * main exit, no live scope processes, inactive/removed Unit and required
 * direct-child reaping.
 */
typedef struct {
    ArgInstanceId id;
    ArgProgramId program;
    ArgGroupId group;
    ArgInstanceState state;
    bool main_pid_confirmed;
    pid_t main_pid;
    bool stop_available;
    bool termination_confirmed;
    ArgStatusError error;
} ArgInstanceView;

typedef enum {
    ARG_EXIT_NONE,
    ARG_EXIT_KEEP_PROGRAMS,
    ARG_EXIT_STOP_ALL
} ArgExitMode;

/* Exit acceptance does not authorize closing. Keep Programs closes after
 * safe handoff. Stop All closes after all_programs_stopped and safe cleanup.
 * A partial failure keeps may_close_tui false and reports per-instance
 * errors. On retry, rebuild from the latest managed instances: exclude only
 * confirmed terminations, retain unresolved targets, and revalidate before
 * control. An unresolved target prevents all_programs_stopped.
 */
typedef struct {
    ArgExitMode mode;
    ArgRequestStatus request;
    bool all_programs_stopped;
    bool may_close_tui;
} ArgExitView;

/* Publish an immutable view with a new revision for visible changes,
 * independent of keyboard input and the Activity Log. All Groups displays
 * both rows from the same #16 sample. A cross-group conflict makes both
 * rows' CPU, memory and Share unavailable. Start with unavailable metrics
 * until the first sample.
 *
 * Lifecycle supplies #16 with managed candidates only. Confirmed populated
 * scopes remain eligible in Failed, Cleanup Failed or Unknown. Temporarily
 * unverified candidates have owned_and_populated=false and omit a path
 * whose identity is unverified. This yields Unavailable for the candidate's
 * group. Stopping and confirmed terminations are excluded as before. Keep
 * the scope generation when only PID lookup fails and change it on scope
 * recreation.
 */
typedef struct {
    uint64_t revision;
    const ArgProgramView *programs;
    size_t program_count;
    ArgSetupView setup;
    ArgPolicyWeightView weight;
    ArgGroupMetrics agent_metrics;
    ArgGroupMetrics app_metrics;
    ArgWeightComparison comparison;
    const ArgInstanceView *instances;
    size_t instance_count;
    ArgRequestStatus run_request;
    ArgRequestStatus weight_request;
    ArgRequestStatus stop_request;
    ArgExitView exit;
} ArgTuiSnapshot;

typedef struct {
    ArgInstallTarget target;
    bool run_after_ready; /* Only valid for a single program, not a dependency. */
} ArgInstallOne;

typedef struct {
    const ArgInstallTarget *targets;
    size_t count;
} ArgInstallSelection;

typedef enum {
    ARG_CTL_COMMAND,
    ARG_CTL_INSTALL_ONE,
    ARG_CTL_INSTALL_ALL,
    ARG_CTL_INSTALL_SELECTION,
    ARG_CTL_RETRY_SETUP,
    ARG_CTL_CONTINUE_SETUP,
    ARG_CTL_APPLY_WEIGHT,
    ARG_CTL_EXIT
} ArgControllerRequestKind;

typedef struct {
    ArgControllerRequestKind kind;
    union {
        ArgCommand command;
        ArgInstallOne install;
        ArgInstallSelection selection;
        ArgRequestId retry_id;
        ArgWeightSelection weight;
        ArgExitMode exit;
    } data;
} ArgControllerRequest;

/* All callbacks run on the main thread. submit, respond_install and
 * ack_terminal only validate, copy and register intent or an acknowledgement.
 * pump advances bounded ready work without waiting for external commands,
 * authentication, network I/O, D-Bus replies or child exit. It returns ARG_OK
 * for a usable loop (including no work), ARG_FAILED for a fatal loop error.
 * Report operation failures through the view.
 *
 * The Controller owns the view and all borrowed arrays and strings until
 * the next mutating callback begins or the Controller is destroyed. Count
 * zero permits a NULL array. get_snapshot returns the current non-NULL
 * view. TUI retains value IDs and copies text if needed later. Canonical
 * ArgProgramId keys have static lifetime.
 *
 * submit borrows inputs for the call and copies retained values and arrays.
 * Only ARG_OK writes out_id, denoting acceptance. Malformed input returns
 * ARG_INVALID. Stale targets or unmet preconditions return ARG_UNAVAILABLE.
 * Unsupported operations return ARG_UNSUPPORTED. Active conflicts return
 * ARG_BUSY. Registration failures return ARG_FAILED. Rejection leaves the
 * previous published result intact.
 *
 * Keep one active request and one visible result per area. Replace the
 * result only when the next request in that area is accepted. Ordinary
 * Setup, Weight and selected Stop may overlap. Run conflicts with those
 * three. An install-and-run reserves Setup and Run together. Exit conflicts
 * with all active work, including approval/authentication, and blocks new
 * work while pending. Following a failed Exit, return to normal requests
 * once safe, or issue a fresh Exit. UI Cancel submits no request.
 *
 * COMMAND carries legacy Run, Stop and raw Weight. The policy owner matches
 * raw weights against exact presets first, then exact Custom pairs. Legacy
 * Exit is unsupported here. EXIT requires an explicit Keep or Stop All
 * mode. Setup eligibility and deduplication belong to the Controller.
 * Retry references the retained failed/partial Setup ID. It issues a fresh
 * ID, checks Registry again, skips verified successful items, and requests
 * fresh approvals/authentication. Neither approvals nor deferred Run carry
 * over. Continue requires no pending installation. Launch resumes only
 * after successful installation and a fresh Ready result.
 *
 * respond_install consumes the first valid response for the open install
 * and approval IDs. ack_terminal accepts each matching handoff phase once.
 * Both return ARG_OK on acceptance without an additional request ID,
 * ARG_INVALID for malformed values, ARG_UNAVAILABLE for stale or duplicate
 * responses, and ARG_FAILED if unable to register the response.
 */
typedef struct {
    void *context;
    ArgResult (*submit)(void *context, const ArgControllerRequest *request,
                        ArgRequestId *out_id);
    ArgResult (*respond_install)(void *context, const ArgInstallResponse *response);
    ArgResult (*ack_terminal)(void *context, ArgTerminalHandoffId id,
                              ArgTerminalAck ack);
    ArgResult (*pump)(void *context);
    const ArgTuiSnapshot *(*get_snapshot)(const void *context);
} ArgTuiController;

#endif
