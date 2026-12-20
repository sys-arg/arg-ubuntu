#ifndef ARG_SCREENS_H
#define ARG_SCREENS_H

#include "controller_view.h"
#include "theme.h"

typedef enum {
    SCREEN_MAIN, SCREEN_RUN, SCREEN_AGENT, SCREEN_APP, SCREEN_RUN_MANUAL, SCREEN_RUN_INSTALL,
    SCREEN_SETUP, SCREEN_SETUP_SELECT, SCREEN_SETUP_PROGRESS, SCREEN_APPROVAL,
    SCREEN_WEIGHT, SCREEN_CUSTOM, SCREEN_MONITOR, SCREEN_ALL_GROUPS,
    SCREEN_AGENT_GROUP, SCREEN_APP_GROUP, SCREEN_STOP, SCREEN_STOP_CONFIRM,
    SCREEN_HELP, SCREEN_HELP_TOPIC, SCREEN_EXIT, SCREEN_EXIT_WAIT, SCREEN_COUNT
} ScreenPage;

typedef struct {
    size_t line;
    size_t byte;
} ScreenAnchor;

typedef struct {
    size_t choice;
    size_t top;
    bool browsing;
    ScreenAnchor anchor;
} ScreenNav;

enum { SETUP_TARGET_LIMIT = 5 }; /* Four supported programs and xterm. */

typedef enum {
    SETUP_PROGRESS_BACK,
    SETUP_PROGRESS_RETRY,
    SETUP_PROGRESS_REVIEW,
    SETUP_PROGRESS_UNAVAILABLE,
} SetupProgressActionKind;

typedef struct {
    SetupProgressActionKind kind;
    ArgRequestId install_id;
    ArgInstallApprovalId approval_id;
} SetupProgressAction;

typedef struct {
    ScreenPage page;
    ScreenNav nav[SCREEN_COUNT];
    ArgResult input_result;
    bool initialized;

    ArgProgramId run_focus[2];
    bool run_at_back[2];
    ArgProgramId run_install;

    ScreenPage progress_back;
    ScreenPage approval_back;
    bool initial_setup;
    ArgInstallTarget selected_targets[SETUP_TARGET_LIMIT];
    size_t selected_count;
    ArgInstallTarget setup_focus;
    bool setup_focus_set;
    bool setup_at_back;
    ArgRequestId setup_id;
    SetupProgressAction progress_action;
    bool discard_input;
    ArgInstallResponse approval;
    ArgInstallApprovalId answered_approval;

    unsigned draft_agent;
    ArgRequestId weight_id;
    ArgRequestId run_id;

    ArgInstanceId stop_target;
    bool stop_target_set;
    bool stop_at_back;
    ArgRequestId stop_id;

    size_t help_topic;
    ScreenNav help_topic_nav[8];
    ArgRequestId exit_id;
    ArgExitMode exit_mode;
} Screens;

/* The view is streamed twice when drawing, once to locate the selection
 * and once to draw the viewport. It never retains Controller pointers. */
typedef struct {
    size_t rows;
    size_t choices;
    size_t selected_row;
    size_t selected;
    size_t columns;
    size_t lines;
    size_t anchored_row;
    bool capture;
    size_t capture_row;
    ScreenAnchor captured;
    ScreenAnchor anchor;
    bool separate_menu;
    bool request_busy;
    void (*draw)(void *context, size_t row, ThemeColor color, const char *text, size_t bytes);
    void (*draw_choice)(void *context, size_t index, bool selected,
                        const char *label, const char *description);
    void *context;
} ScreenView;

const char *screens_title(const Screens *ui, const ArgTuiSnapshot *snapshot);
const char *screens_exit_status(const Screens *ui, const ArgExitView *exit);
bool screens_sync(Screens *ui, const ArgTuiSnapshot *snapshot);
void screens_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view);
size_t screens_top(const Screens *ui, const ScreenView *view, size_t height);
bool screen_enter(int key);
void screens_open(Screens *ui, int menu, const ArgTuiSnapshot *snapshot);
void screens_key(Screens *ui, const ArgTuiSnapshot *snapshot,
                 const ArgTuiController *controller, int key, size_t columns,
                 size_t height, bool separate_menu);

#endif
