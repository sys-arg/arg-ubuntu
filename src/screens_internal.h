#ifndef ARG_SCREENS_INTERNAL_H
#define ARG_SCREENS_INTERNAL_H

#include "screens.h"

void screen_open(Screens *ui, ScreenPage page);
void screen_text(ScreenView *view, const char *text);
void screen_heading(ScreenView *view, const char *text);
void screen_choice(ScreenView *view, const char *label, const char *description);
void screen_back(ScreenView *view, const char *description);
void screen_line(ScreenView *view, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
void screen_error(ScreenView *view, const char *label, ArgStatusError error);
void screen_request(ScreenView *view, const char *label, const ArgRequestStatus *status,
                    ArgRequestId accepted);
const char *screen_result(ArgResult result);
bool screen_pending(const ArgRequestStatus *status, ArgRequestId accepted);
bool screen_submit(Screens *ui, const ArgTuiController *ctl, ArgControllerRequest request,
                   ArgRequestId *accepted);
const ArgProgramView *screen_program(const ArgTuiSnapshot *snapshot, ArgProgramId id);
const char *screen_program_label(const ArgTuiSnapshot *snapshot, ArgProgramId id);
size_t screen_active_instances(const ArgTuiSnapshot *snapshot);

bool screens_run_sync(Screens *ui, const ArgTuiSnapshot *snapshot);
void screens_run_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view);
void screens_run_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                        const ArgTuiController *ctl, bool back);
void screens_run_focus(Screens *ui, const ArgTuiSnapshot *snapshot);

bool screens_setup_sync(Screens *ui, const ArgSetupView *setup);
void screens_setup_focus(Screens *ui, const ArgSetupView *setup);
void screens_setup_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view);
void screens_setup_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                          const ArgTuiController *ctl, bool back);
bool screens_setup_visible(const ArgSetupView *setup);
void screens_setup_progress(Screens *ui, ScreenPage back);
void screens_setup_summary(const Screens *ui, const ArgSetupView *setup, ScreenView *view);

void screens_weight_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view);
void screens_weight_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                           const ArgTuiController *ctl, int key);
const char *screen_weight_name(ArgWeightMode mode);
unsigned screen_agent_ratio(const ArgPolicyWeightView *weight);
const char *screen_weight_verification(ArgWeightVerification verification);
void screen_ratio_bar(char bar[101], int width, unsigned agent);

void screens_monitor_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view);
void screens_monitor_action(Screens *ui, bool back);

bool screens_stop_sync(Screens *ui, const ArgTuiSnapshot *snapshot);
void screens_stop_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view);
void screens_stop_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                         const ArgTuiController *ctl, bool back);
void screens_stop_focus(Screens *ui, const ArgTuiSnapshot *snapshot);
void screens_current_instance_errors(const ArgTuiSnapshot *snapshot, ScreenView *view);

void screens_help_view(const Screens *ui, ScreenView *view);
void screens_help_action(Screens *ui, bool back);

enum { EXIT_CHOICE_KEEP, EXIT_CHOICE_STOP_ALL, EXIT_CHOICE_CANCEL };

void screens_exit_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view);
bool screens_exit_sync(Screens *ui, const ArgExitView *exit);
void screens_exit_action(Screens *ui, const ArgTuiSnapshot *snapshot,
                         const ArgTuiController *ctl, bool back);

#endif
