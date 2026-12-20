#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include <curses.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "menu.h"
#include "screens_internal.h"

static const char *const titles[SCREEN_COUNT] = {
    [SCREEN_MAIN] = "SELECT A FEATURE", [SCREEN_RUN] = "SELECT A GROUP",
    [SCREEN_AGENT] = "SELECT AN AGENT", [SCREEN_APP] = "SELECT AN APPLICATION",
    [SCREEN_RUN_MANUAL] = "MANUAL SETUP REQUIRED",
    [SCREEN_RUN_INSTALL] = "INSTALL REQUIRED PROGRAMS", [SCREEN_SETUP] = "INITIAL SETUP",
    [SCREEN_SETUP_SELECT] = "CHOOSE PROGRAMS", [SCREEN_SETUP_PROGRESS] = "INSTALLATION",
    [SCREEN_APPROVAL] = "INSTALLATION APPROVAL",
    [SCREEN_WEIGHT] = "CPU WEIGHT", [SCREEN_CUSTOM] = "CUSTOM CPU WEIGHT",
    [SCREEN_MONITOR] = "SELECT MONITORING TARGET", [SCREEN_ALL_GROUPS] = "RESOURCE MONITOR",
    [SCREEN_AGENT_GROUP] = "RESOURCE MONITOR", [SCREEN_APP_GROUP] = "RESOURCE MONITOR",
    [SCREEN_STOP] = "STOP A RUNNING PROGRAM", [SCREEN_STOP_CONFIRM] = "CONFIRM STOP",
    [SCREEN_HELP] = "HELP", [SCREEN_HELP_TOPIC] = "HELP",
    [SCREEN_EXIT] = "EXIT ARG", [SCREEN_EXIT_WAIT] = "EXIT ARG",
};

static const ScreenPage main_pages[MENU_COUNT] = {
    [MENU_RUN] = SCREEN_RUN, [MENU_WEIGHT] = SCREEN_WEIGHT,
    [MENU_MONITOR] = SCREEN_MONITOR, [MENU_STOP] = SCREEN_STOP,
    [MENU_HELP] = SCREEN_HELP, [MENU_EXIT] = SCREEN_EXIT,
};

const char *screens_title(const Screens *ui, const ArgTuiSnapshot *snapshot)
{
    if (ui->page == SCREEN_APPROVAL && snapshot->setup.approval) {
        static const char *const approval_titles[] = {
            "LICENSE APPROVAL", "SYSTEM PACKAGE INSTALLATION", "VS CODE FALLBACK APPROVAL",
        };
        return approval_titles[snapshot->setup.approval->kind];
    }
    return titles[ui->page];
}

static const ScreenNav *current_nav(const Screens *ui)
{
    return ui->page == SCREEN_HELP_TOPIC ? &ui->help_topic_nav[ui->help_topic] :
           &ui->nav[ui->page];
}

void screen_open(Screens *ui, ScreenPage page)
{
    ui->page = page;
    ui->input_result = ARG_OK;
}

void screens_open(Screens *ui, int menu, const ArgTuiSnapshot *snapshot)
{
    if (menu == MENU_EXIT) {
        ui->nav[SCREEN_EXIT] = (ScreenNav){
            .choice = screen_active_instances(snapshot) ? EXIT_CHOICE_CANCEL : EXIT_CHOICE_STOP_ALL,
        };
    }
    screen_open(ui, main_pages[menu]);
}

bool screens_sync(Screens *ui, const ArgTuiSnapshot *snapshot)
{
    ScreenPage before = ui->page;
    if (!ui->initialized) {
        ui->initialized = true;
        if (snapshot->setup.phase == ARG_SETUP_CHOOSING) {
            ui->initial_setup = true;
            screen_open(ui, SCREEN_SETUP);
        } else if (screens_setup_visible(&snapshot->setup) &&
                   snapshot->setup.phase != ARG_SETUP_CONTINUED) {
            ui->initial_setup = true;
            screens_setup_progress(ui, SCREEN_SETUP);
        }
    }
    bool setup_changed = screens_setup_sync(ui, &snapshot->setup);
    bool run_changed = screens_run_sync(ui, snapshot);
    bool stop_changed = screens_stop_sync(ui, snapshot);
    bool exit_changed = screens_exit_sync(ui, &snapshot->exit);
    return ui->page != before || setup_changed || run_changed || stop_changed || exit_changed;
}

bool screen_enter(int key)
{
    return key == KEY_ENTER || key == '\n' || key == '\r';
}

static void emit(ScreenView *view, const char *text, size_t bytes, size_t offset,
                 ThemeColor color)
{
    if (view->lines < view->anchor.line ||
        (view->lines == view->anchor.line && offset <= view->anchor.byte))
        view->anchored_row = view->rows;
    if (view->capture && view->rows == view->capture_row)
        view->captured = (ScreenAnchor){view->lines, offset};
    if (view->draw)
        view->draw(view->context, view->rows, color, text, bytes);
    ++view->rows;
}

/* Wrap descriptive text on word boundaries, or at a character boundary
 * for long tokens such as URLs. The common TUI still clips terminal output. */
static void text_rows(ScreenView *view, const char *text, ThemeColor color)
{
    if (!text || !*text)
        return;
    const char *start = text;
    size_t columns = view->columns ? view->columns : 1;
    while (*text) {
        const char *end = text;
        const char *space = NULL;
        size_t used = 0;
        mbstate_t state = {0};
        while (*end && *end != '\n') {
            wchar_t ch;
            size_t bytes = mbrtowc(&ch, end, MB_CUR_MAX, &state);
            int width = 1;
            if (bytes == (size_t)-1 || bytes == (size_t)-2) {
                bytes = 1;
                state = (mbstate_t){0};
            } else {
                int cells = wcwidth(ch);
                width = cells >= 0 ? cells : 1;
            }
            if (used + (size_t)width > columns && end != text)
                break;
            if (*end == ' ' && end != text)
                space = end;
            used += (size_t)width;
            end += bytes;
        }
        if (*end && *end != '\n' && *end != ' ' && space)
            end = space;
        emit(view, text, (size_t)(end - text), (size_t)(text - start), color);
        text = end;
        while (*text == ' ')
            ++text;
        if (*text == '\n')
            ++text;
    }
    ++view->lines;
}

void screen_text(ScreenView *view, const char *text)
{
    text_rows(view, text, THEME_NORMAL);
}

void screen_heading(ScreenView *view, const char *text)
{
    text_rows(view, text, THEME_TITLE);
}

void screen_line(ScreenView *view, const char *format, ...)
{
    char text[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    screen_text(view, text);
}

void screen_choice(ScreenView *view, const char *label, const char *description)
{
    size_t index = view->choices++;
    bool selected = index == view->selected;
    if (view->separate_menu) {
        if (view->draw_choice)
            view->draw_choice(view->context, index, selected, label, description);
    } else {
        if (selected)
            view->selected_row = view->rows;
        emit(view, label, strlen(label), 0, selected ? THEME_SELECTED : THEME_NORMAL);
    }
    ++view->lines;
}

void screen_back(ScreenView *view, const char *description)
{
    screen_choice(view, "Back", description);
}

const char *screen_result(ArgResult result)
{
    switch (result) {
    case ARG_OK: return "OK";
    case ARG_INVALID: return "Invalid request";
    case ARG_UNAVAILABLE: return "Unavailable";
    case ARG_UNSUPPORTED: return "Unsupported";
    case ARG_BUSY: return "Busy";
    case ARG_FAILED: return "Failed";
    }
    return "Unknown";
}

void screen_error(ScreenView *view, const char *label, ArgStatusError error)
{
    if (error.result != ARG_OK || error.detail) {
        screen_line(view, "%s: %s", label, screen_result(error.result));
        screen_text(view, error.detail);
    }
}

bool screen_pending(const ArgRequestStatus *status, ArgRequestId accepted)
{
    return status->state == ARG_REQUEST_PENDING || (accepted && accepted != status->id);
}

void screen_request(ScreenView *view, const char *label,
                    const ArgRequestStatus *status, ArgRequestId accepted)
{
    static const char *const names[] = {
        [ARG_REQUEST_PENDING] = "Pending",
        [ARG_REQUEST_SUCCEEDED] = "Succeeded",
        [ARG_REQUEST_PARTIAL] = "Partially complete",
        [ARG_REQUEST_FAILED] = "Failed",
    };
    const char *prefix = view->request_busy ? "Last accepted - " : "";
    if (accepted && status->id != accepted) {
        screen_line(view, "%s%s: Accepted, awaiting status", prefix, label);
    } else if (status->state != ARG_REQUEST_NONE) {
        screen_line(view, "%s%s: %s", prefix, label, names[status->state]);
        screen_error(view, "Reason", status->error);
    }
}

bool screen_submit(Screens *ui, const ArgTuiController *ctl, ArgControllerRequest request,
                   ArgRequestId *accepted)
{
    ArgRequestId id = 0;
    ui->input_result = ctl->submit(ctl->context, &request, &id);
    if (ui->input_result == ARG_OK) {
        *accepted = id;
        return true;
    }
    return false;
}

const ArgProgramView *screen_program(const ArgTuiSnapshot *snapshot, ArgProgramId id)
{
    for (size_t i = 0; id && i < snapshot->program_count; ++i) {
        if (strcmp(snapshot->programs[i].id, id) == 0)
            return &snapshot->programs[i];
    }
    return NULL;
}

const char *screen_program_label(const ArgTuiSnapshot *snapshot, ArgProgramId id)
{
    const ArgProgramView *program = screen_program(snapshot, id);
    return program && program->label ? program->label : (id ? id : "Unknown program");
}

size_t screen_active_instances(const ArgTuiSnapshot *snapshot)
{
    size_t active = 0;
    for (size_t i = 0; i < snapshot->instance_count; ++i)
        active += !snapshot->instances[i].termination_confirmed;
    return active;
}

void screens_view(const Screens *ui, const ArgTuiSnapshot *snapshot, ScreenView *view)
{
    const ScreenNav *nav = current_nav(ui);
    view->selected = nav->choice;
    view->anchor = nav->anchor;
    view->request_busy = ui->input_result == ARG_BUSY;
    if (view->request_busy)
        screen_text(view, "Request: Busy. Request not accepted. Try again shortly.");
    else if (ui->input_result != ARG_OK)
        screen_line(view, "Request: %s", screen_result(ui->input_result));
    switch (ui->page) {
    case SCREEN_RUN: case SCREEN_AGENT: case SCREEN_APP:
    case SCREEN_RUN_MANUAL: case SCREEN_RUN_INSTALL:
        screens_run_view(ui, snapshot, view);
        break;
    case SCREEN_SETUP: case SCREEN_SETUP_SELECT: case SCREEN_SETUP_PROGRESS: case SCREEN_APPROVAL:
        screens_setup_view(ui, snapshot, view);
        break;
    case SCREEN_WEIGHT: case SCREEN_CUSTOM:
        screens_weight_view(ui, snapshot, view);
        break;
    case SCREEN_MONITOR: case SCREEN_ALL_GROUPS: case SCREEN_AGENT_GROUP: case SCREEN_APP_GROUP:
        screens_monitor_view(ui, snapshot, view);
        break;
    case SCREEN_STOP: case SCREEN_STOP_CONFIRM:
        screens_stop_view(ui, snapshot, view);
        break;
    case SCREEN_HELP: case SCREEN_HELP_TOPIC:
        screens_help_view(ui, view);
        break;
    case SCREEN_EXIT: case SCREEN_EXIT_WAIT:
        screens_exit_view(ui, snapshot, view);
        break;
    default:
        break;
    }
}

size_t screens_top(const Screens *ui, const ScreenView *view, size_t height)
{
    const ScreenNav *nav = current_nav(ui);
    if (nav->browsing)
        return view->anchored_row;
    size_t top = nav->top < view->rows ? nav->top : (view->rows ? view->rows - 1 : 0);
    if (!view->separate_menu && view->choices && height) {
        size_t row = view->selected_row;
        if (row < top)
            top = row;
        else if (row - top >= height)
            top = row - height + 1;
    }
    return top;
}

static void navigate(Screens *ui, ScreenNav *nav, const ArgTuiSnapshot *snapshot,
                     const ScreenView *view, int key, size_t height)
{
    size_t top = screens_top(ui, view, height);
    if (key == KEY_PPAGE || key == KEY_NPAGE || (view->choices <= 1 &&
        (key == KEY_HOME || key == KEY_END))) {
        if (!height || !view->rows)
            return;
        size_t last = view->rows > height ? view->rows - height : 0;
        if (key == KEY_HOME)
            top = 0;
        else if (key == KEY_END)
            top = last;
        else if (key == KEY_PPAGE)
            top = top > height ? top - height : 0;
        else if (top < last)
            top = last - top < height ? last : top + height;
        else
            return;
        ScreenView probe = {.columns = view->columns, .separate_menu = view->separate_menu,
                            .capture = true, .capture_row = top};
        screens_view(ui, snapshot, &probe);
        nav->anchor = probe.captured;
        nav->browsing = true;
        return;
    }
    if (!view->choices)
        return;
    size_t choice = nav->choice;
    switch (key) {
    case KEY_UP: case KEY_LEFT:
        if (choice)
            --choice;
        break;
    case KEY_DOWN: case KEY_RIGHT:
        if (choice + 1 < view->choices)
            ++choice;
        break;
    case KEY_HOME: choice = 0; break;
    case KEY_END: choice = view->choices - 1; break;
    default: return;
    }
    nav->top = nav->browsing ? nav->top : top;
    nav->choice = choice;
    nav->browsing = false;
    if (ui->page == SCREEN_STOP)
        screens_stop_focus(ui, snapshot);
    if (ui->page == SCREEN_AGENT || ui->page == SCREEN_APP)
        screens_run_focus(ui, snapshot);
    if (ui->page == SCREEN_SETUP_SELECT || ui->page == SCREEN_SETUP_PROGRESS)
        screens_setup_focus(ui, &snapshot->setup);
}

void screens_key(Screens *ui, const ArgTuiSnapshot *snapshot,
                 const ArgTuiController *ctl, int key, size_t columns,
                 size_t height, bool separate_menu)
{
    bool back = key == 27;
    bool enter = screen_enter(key);
    if (enter && !height && !separate_menu)
        return;
    if (ui->page == SCREEN_CUSTOM) {
        if (key == KEY_LEFT || key == KEY_RIGHT) {
            screens_weight_action(ui, snapshot, ctl, key);
            return;
        }
        if (key == KEY_HOME || key == KEY_END)
            return;
    }
    if (!back) {
        ScreenView view = {.columns = columns, .separate_menu = separate_menu};
        screens_view(ui, snapshot, &view);
        ScreenNav *nav = ui->page == SCREEN_HELP_TOPIC ? &ui->help_topic_nav[ui->help_topic] :
                         &ui->nav[ui->page];
        if (!enter) {
            navigate(ui, nav, snapshot, &view, key, height);
            return;
        }
        if (view.choices) {
            size_t top = screens_top(ui, &view, height);
            if (nav->choice >= view.choices)
                return;
            if (!separate_menu &&
                (view.selected_row < top || view.selected_row - top >= height)) {
                nav->browsing = false;
                return;
            }
        }
    }
    ui->input_result = ARG_OK;
    switch (ui->page) {
    case SCREEN_RUN: case SCREEN_AGENT: case SCREEN_APP:
    case SCREEN_RUN_MANUAL: case SCREEN_RUN_INSTALL:
        screens_run_action(ui, snapshot, ctl, back);
        break;
    case SCREEN_SETUP: case SCREEN_SETUP_SELECT: case SCREEN_SETUP_PROGRESS: case SCREEN_APPROVAL:
        screens_setup_action(ui, snapshot, ctl, back);
        break;
    case SCREEN_WEIGHT: case SCREEN_CUSTOM:
        screens_weight_action(ui, snapshot, ctl, key);
        break;
    case SCREEN_MONITOR: case SCREEN_ALL_GROUPS: case SCREEN_AGENT_GROUP: case SCREEN_APP_GROUP:
        screens_monitor_action(ui, back);
        break;
    case SCREEN_STOP: case SCREEN_STOP_CONFIRM:
        screens_stop_action(ui, snapshot, ctl, back);
        break;
    case SCREEN_HELP: case SCREEN_HELP_TOPIC:
        screens_help_action(ui, back);
        break;
    case SCREEN_EXIT: case SCREEN_EXIT_WAIT:
        screens_exit_action(ui, snapshot, ctl, back);
        break;
    default:
        break;
    }
}
