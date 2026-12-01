#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include <curses.h>
#include <locale.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wchar.h>

#include "layout.h"
#include "menu.h"
#include "screens.h"
#include "theme.h"
#include "tui.h"

typedef struct {
    int selected;
    bool in_menu_detail;
    int help_top;
    bool follow_log;
    uint64_t log_top;
} TuiState;

static const char *const mode_names[] = {
    "Full", "Standard", "Compact", "Narrow", "Scroll", "Minimal"
};

static const char *const help_lines[] = {
    "Arrow keys: move the menu selection",
    "Enter: open the selected menu",
    "Esc: return to the main menu",
    "Page Up: read an earlier page",
    "Page Down: read a later page",
    "Home / End: first / last item",
    "Activity Log follows new events at the bottom.",
    "Select Exit to restore the terminal.",
};

enum { HELP_COUNT = sizeof(help_lines) / sizeof(help_lines[0]) };

static int draw_text_n(int row, int column, int columns, const char *text, size_t length)
{
    mbstate_t state = {0};
    wchar_t buffer[4097];
    size_t count = 0;
    int used = 0;
    while (length && count + 1 < sizeof(buffer) / sizeof(buffer[0])) {
        wchar_t ch;
        size_t bytes = mbrtowc(&ch, text, length, &state);
        if (bytes == (size_t)-1 || bytes == (size_t)-2) {
            state = (mbstate_t){0};
            ch = L'?';
            bytes = 1;
        }
        int width = wcwidth(ch);
        if (width < 0) {
            ch = L' ';
            width = 1;
        }
        if (width > columns - used) {
            break;
        }
        if (width || count) {
            buffer[count++] = ch;
            used += width;
        }
        text += bytes;
        length -= bytes;
    }
    if (count) {
        buffer[count] = L'\0';
        mvaddnwstr(row, column, buffer, (int)count);
    }
    return used;
}

static int draw_text(int row, int column, int columns, const char *text)
{
    return draw_text_n(row, column, columns, text, strlen(text));
}

static void draw_menu(const ArgLayout *layout, const TuiState *state)
{
    if (layout->menu.height == 0) {
        return;
    }
    if (state->in_menu_detail) {
        arg_theme_row(layout->menu.row, layout->columns, 0);
        draw_text(layout->menu.row, 0, layout->columns, "Esc: Back");
        return;
    }

    int first = state->selected - layout->menu.height + 1;
    if (first < 0) {
        first = 0;
    }
    for (int i = 0; i < layout->menu.height; ++i) {
        int item = first + i;
        int row = layout->menu.row + i;
        bool selected = item == state->selected;
        arg_theme_row(row, layout->columns, selected);
        int used = draw_text(row, 0, layout->columns, arg_menu[item].name);
        if (used + 2 < layout->columns) {
            arg_theme_description(selected);
            draw_text(row, used + 2, layout->columns - used - 2,
                      arg_menu[item].description);
        }
    }
}

static int content_rows(const ArgLayout *layout)
{
    return layout->activity.height > 1 ? layout->activity.height - 1 :
           layout->activity.height;
}

static uint64_t last_log_page(const ArgActivityLog *log, int height)
{
    size_t count = arg_log_count(log);
    size_t visible = count < (size_t)height ? count : (size_t)height;
    return arg_log_sequence(log) - visible;
}

static uint64_t displayed_log_top(const TuiState *state,
                                  const ArgActivityLog *log, int height)
{
    uint64_t oldest = arg_log_sequence(log) - arg_log_count(log);
    if (state->follow_log) {
        return last_log_page(log, height);
    }
    return state->log_top < oldest ? oldest : state->log_top;
}

static void draw_log(const ArgLayout *layout, const TuiState *state,
                     const ArgActivityLog *log, int row)
{
    static const char *const levels[] = {"INFO", "WARN", "ERROR"};
    int height = content_rows(layout);
    uint64_t end = arg_log_sequence(log);
    uint64_t oldest = end - arg_log_count(log);
    uint64_t top = displayed_log_top(state, log, height);
    for (int i = 0; i < height && top < end; ++i, ++top) {
        ArgLogEntry entry;
        if (arg_log_read(log, top - oldest, &entry) != ARG_OK) {
            break;
        }
        int used = 0;
        if (layout->columns >= 32) {
            char stamp[9] = "--:--:--";
            char prefix[20];
            struct tm local;
            if (localtime_r(&entry.timestamp, &local)) {
                strftime(stamp, sizeof(stamp), "%H:%M:%S", &local);
            }
            snprintf(prefix, sizeof(prefix), "%s %-5s ", stamp, levels[entry.level]);
            used = draw_text(row + i, 0, layout->columns, prefix);
        }
        draw_text(row + i, used, layout->columns - used, entry.message);
    }
}

typedef struct {
    int row;
    int columns;
    size_t top;
    size_t height;
} ScreenViewport;

static size_t feature_height(const ArgLayout *layout)
{
    int height = layout->activity.height + layout->menu.height;
    return height > 1 ? (size_t)(height - 1) : (size_t)height;
}

static void draw_feature_row(void *context, size_t row, bool selected, bool description,
                             const char *text, size_t bytes)
{
    const ScreenViewport *viewport = context;
    if (row < viewport->top || row - viewport->top >= viewport->height)
        return;
    int y = viewport->row + (int)(row - viewport->top);
    arg_theme_row(y, viewport->columns, selected);
    if (description)
        arg_theme_description(selected);
    draw_text_n(y, 0, viewport->columns, text, bytes);
}

static void draw_feature(const ArgLayout *layout, const Screens *screens,
                         const ArgTuiSnapshot *snapshot)
{
    ScreenView measured = {.columns = (size_t)layout->columns};
    screens_view(screens, snapshot, &measured);
    size_t height = feature_height(layout);
    ScreenViewport viewport = {
        .row = layout->activity.row, .columns = layout->columns,
        .top = screens_top(screens, &measured, height), .height = height,
    };
    ScreenView rendered = {.columns = measured.columns, .draw = draw_feature_row,
                           .context = &viewport};
    screens_view(screens, snapshot, &rendered);
    if (layout->activity.height + layout->menu.height > 1) {
        int footer = viewport.row + (int)height;
        arg_theme_row(footer, layout->columns, 0);
        draw_text(footer, 0, layout->columns, screens->page == SCREEN_SETUP ?
                  "Enter: Choose  PgUp/PgDn: Scroll" : "Esc: Back  PgUp/PgDn: Scroll");
    }
}

static void draw_screen(const ArgLayout *layout, const TuiState *state,
                        const ArgActivityLog *log, const ArgTuiSnapshot *snapshot,
                        const Screens *screens)
{
    erase();
    char status[96];
    snprintf(status, sizeof(status), "ARG / %s / %s",
             snapshot ? screens_title(screens, snapshot) :
             (state->in_menu_detail ? arg_menu[state->selected].name : "Main"),
             mode_names[layout->mode]);
    arg_theme_row(0, layout->columns, 0);
    int used = draw_text(0, 0, layout->columns, status);
    if (snapshot)
        draw_text(0, used, layout->columns - used, screens_exit_status(screens, &snapshot->exit));

    if (snapshot && screens->page != SCREEN_MAIN) {
        draw_feature(layout, screens, snapshot);
        refresh();
        return;
    }

    int row = layout->activity.row;
    if (layout->activity.height > 1) {
        draw_text(row++, 0, layout->columns, state->in_menu_detail ?
                  arg_menu[state->selected].name : "Activity Log");
    }
    if (!state->in_menu_detail) {
        draw_log(layout, state, log, row);
    } else if (state->selected == MENU_HELP) {
        for (int i = 0; i < content_rows(layout) && state->help_top + i < HELP_COUNT; ++i) {
            draw_text(row + i, 0, layout->columns, help_lines[state->help_top + i]);
        }
    } else if (content_rows(layout) > 0) {
        draw_text(row, 0, layout->columns, "Feature unavailable");
    }
    draw_menu(layout, state);
    refresh();
}

static void scroll_log(TuiState *state, const ArgActivityLog *log,
                       int height, int key)
{
    if (!height || arg_log_count(log) == 0) {
        return;
    }
    uint64_t oldest = arg_log_sequence(log) - arg_log_count(log);
    uint64_t top = displayed_log_top(state, log, height);
    uint64_t last = last_log_page(log, height);
    if (key == KEY_PPAGE) {
        state->log_top = top - oldest > (uint64_t)height ? top - height : oldest;
        state->follow_log = state->log_top >= last;
    } else if (last <= top || last - top <= (uint64_t)height) {
        state->follow_log = true;
    } else {
        state->log_top = top + height;
    }
}

static void scroll_help(TuiState *state, int height, int key)
{
    if (height == 0) {
        return;
    }
    int last = height < HELP_COUNT ? HELP_COUNT - height : 0;
    switch (key) {
    case KEY_HOME:
        state->help_top = 0;
        break;
    case KEY_END:
        state->help_top = last;
        break;
    case KEY_PPAGE:
        state->help_top = state->help_top > height ? state->help_top - height : 0;
        break;
    case KEY_NPAGE:
        if (state->help_top < last) {
            int remaining = last - state->help_top;
            state->help_top += height < remaining ? height : remaining;
        }
        break;
    }
}

static void move_main(TuiState *state, const ArgLayout *layout,
                      ArgActivityLog *log, int key)
{
    if (key == KEY_PPAGE || key == KEY_NPAGE)
        scroll_log(state, log, content_rows(layout), key);
    else
        state->selected = arg_menu_move(state->selected, key);
}

static bool handle_legacy_key(TuiState *state, const ArgLayout *layout,
                              ArgActivityLog *log, int key, ArgCommandHandler handler,
                              void *context)
{
    if (key == 27) {
        state->in_menu_detail = false;
    } else if (!state->in_menu_detail) {
        if (screen_enter(key)) {
            if (state->selected == MENU_EXIT) {
                ArgCommand command = {.type = ARG_COMMAND_EXIT};
                if (!handler || handler(context, &command) == ARG_OK) {
                    return true;
                }
            } else {
                state->in_menu_detail = true;
                state->help_top = 0;
            }
        } else {
            move_main(state, layout, log, key);
        }
    } else if (state->selected == MENU_HELP) {
        scroll_help(state, content_rows(layout), key);
    }
    return false;
}

enum { INPUT_INTERVAL_MS = 100 };

static bool terminal_lost(int timeout_ms)
{
    struct pollfd terminal = {.fd = STDIN_FILENO};
    return poll(&terminal, 1, timeout_ms) > 0 &&
           (terminal.revents & (POLLHUP | POLLERR | POLLNVAL));
}

static ArgResult release_terminal(const ArgTuiController *controller,
                                  ArgTerminalHandoffId id,
                                  ArgTerminalHandoffId *released)
{
    if (!id)
        return ARG_FAILED;
    if (def_prog_mode() == ERR || endwin() == ERR || fflush(stdout) == EOF) {
        controller->ack_terminal(controller->context, id, ARG_TTY_RELEASE_FAILED);
        return ARG_FAILED;
    }
    *released = id;
    return controller->ack_terminal(controller->context, id, ARG_TTY_RELEASED);
}

static ArgResult restore_terminal(const ArgTuiController *controller,
                                  ArgTerminalHandoffId id)
{
    if (reset_prog_mode() == ERR) {
        controller->ack_terminal(controller->context, id, ARG_TTY_RESTORE_FAILED);
        reset_shell_mode();
        return ARG_FAILED;
    }
    ArgResult result = controller->ack_terminal(controller->context, id,
                                                ARG_TTY_RESTORED);
    if (result != ARG_OK) {
        reset_shell_mode();
        return result;
    }
    struct winsize size;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row && size.ws_col &&
        is_term_resized(size.ws_row, size.ws_col))
        resizeterm(size.ws_row, size.ws_col);
    clearok(stdscr, TRUE);
    return ARG_OK;
}

static bool exit_ready(const ArgExitView *exit)
{
    return exit->may_close_tui && exit->request.state == ARG_REQUEST_SUCCEEDED &&
           (exit->mode == ARG_EXIT_KEEP_PROGRAMS ||
            (exit->mode == ARG_EXIT_STOP_ALL && exit->all_programs_stopped));
}

static ArgResult run_tui(ArgActivityLog *log, ArgCommandHandler handler,
                         void (*on_idle)(void *context), void *context,
                         const ArgTuiController *controller)
{
    if (!log) {
        return ARG_INVALID;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        return ARG_UNAVAILABLE;
    }
    setlocale(LC_CTYPE, "");
    use_tioctl(TRUE);
    SCREEN *screen = newterm(NULL, stdout, stdin);
    if (!screen) {
        return ARG_UNAVAILABLE;
    }
    ArgResult result = ARG_FAILED;
    ArgTerminalHandoffId released = 0;
    bool restored = false;
    if (cbreak() == OK && noecho() == OK && keypad(stdscr, TRUE) == OK) {
        curs_set(0);
        timeout(INPUT_INTERVAL_MS);
        arg_theme_init();
        TuiState state = {.follow_log = true};
        Screens screens = {0};
        bool redraw = true;
        int pending_key = ERR;
        uint64_t rendered_sequence = 0;
        uint64_t rendered_revision = 0;
        ArgLayout layout = {0};
        for (;;) {
            const ArgTuiSnapshot *snapshot = NULL;
            if (on_idle) {
                on_idle(context);
            }
            if (controller) {
                if (controller->pump(controller->context) != ARG_OK)
                    break;
                snapshot = controller->get_snapshot(controller->context);
                if (!snapshot)
                    break;
                ArgTerminalHandoff handoff = snapshot->setup.terminal;
                if (restored && handoff.phase == ARG_TTY_IDLE) {
                    released = 0;
                    restored = false;
                    redraw = true;
                }
                if (released) {
                    pending_key = ERR;
                    if (handoff.id != released || handoff.phase == ARG_TTY_IDLE)
                        break;
                    if (!restored && handoff.phase == ARG_TTY_RESTORE_REQUESTED) {
                        if (restore_terminal(controller, released) != ARG_OK)
                            break;
                        restored = true;
                    } else if (terminal_lost(INPUT_INTERVAL_MS)) {
                        break;
                    }
                    continue;
                }
                if (handoff.phase == ARG_TTY_RELEASE_REQUESTED) {
                    pending_key = ERR;
                    if (release_terminal(controller, handoff.id, &released) != ARG_OK)
                        break;
                    continue;
                }
                if (handoff.phase != ARG_TTY_IDLE)
                    break;
                if (exit_ready(&snapshot->exit)) {
                    result = ARG_OK;
                    break;
                }
                if (screens_sync(&screens, snapshot)) {
                    /* A queued confirmation belongs to the previous view. */
                    pending_key = ERR;
                    redraw = true;
                }
                if (screens.discard_input) {
                    /* Discard buffered keys for the old choices before showing the new ones. */
                    flushinp();
                    screens.discard_input = false;
                }
            }
            uint64_t revision = snapshot ? snapshot->revision : 0;
            if (redraw || rendered_sequence != arg_log_sequence(log) ||
                rendered_revision != revision) {
                int rows, columns;
                getmaxyx(stdscr, rows, columns);
                layout = arg_layout_compute(rows, columns);
                draw_screen(&layout, &state, log, snapshot, &screens);
                rendered_sequence = arg_log_sequence(log);
                rendered_revision = revision;
            }
            if (snapshot && pending_key != ERR) {
                int key = pending_key;
                pending_key = ERR;
                if (screens.page != SCREEN_MAIN)
                    screens_key(&screens, snapshot, controller, key, (size_t)layout.columns,
                                feature_height(&layout));
                else if (screen_enter(key))
                    screens_open(&screens, state.selected);
                else
                    move_main(&state, &layout, log, key);
                /* A mutating callback may have invalidated the snapshot. */
                redraw = true;
                continue;
            }
            int key = getch();
            if (key == ERR) {
                if (terminal_lost(0)) {
                    break;
                }
            } else if (key != KEY_RESIZE) {
                if (snapshot) {
                    /* Pump again before dispatching a key that waited in getch. */
                    pending_key = key;
                    redraw = false;
                    continue;
                }
                if (handle_legacy_key(&state, &layout, log, key, handler, context)) {
                    result = ARG_OK;
                    break;
                }
            }
            redraw = key != ERR;
        }
    }
    if (!released || restored) {
        int cleanup = isendwin() ? reset_shell_mode() : endwin();
        if (controller && cleanup == ERR)
            result = ARG_FAILED;
    }
    delscreen(screen);
    return result;
}

ArgResult arg_tui_run(ArgActivityLog *log, ArgCommandHandler handler,
                      void (*on_idle)(void *context), void *context)
{
    return run_tui(log, handler, on_idle, context, NULL);
}

ArgResult arg_tui_run_with_controller(ArgActivityLog *log,
                                      const ArgTuiController *controller)
{
    if (!controller || !controller->submit || !controller->respond_install ||
        !controller->ack_terminal || !controller->pump || !controller->get_snapshot)
        return ARG_INVALID;
    return run_tui(log, NULL, NULL, NULL, controller);
}
