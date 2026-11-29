#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include <curses.h>
#include <locale.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

#include "layout.h"
#include "menu.h"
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

static int draw_text(int row, int column, int columns, const char *text)
{
    mbstate_t state = {0};
    wchar_t buffer[4097];
    size_t count = 0;
    int used = 0;
    while (*text && count + 1 < sizeof(buffer) / sizeof(buffer[0])) {
        wchar_t ch;
        size_t bytes = mbrtowc(&ch, text, MB_CUR_MAX, &state);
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
    }
    if (count) {
        buffer[count] = L'\0';
        mvaddnwstr(row, column, buffer, (int)count);
    }
    return used;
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

static void draw_screen(const ArgLayout *layout, const TuiState *state,
                        const ArgActivityLog *log)
{
    erase();
    char status[64];
    snprintf(status, sizeof(status), "ARG / %s / %s",
             state->in_menu_detail ? arg_menu[state->selected].name : "Main",
             mode_names[layout->mode]);
    arg_theme_row(0, layout->columns, 0);
    draw_text(0, 0, layout->columns, status);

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

static bool handle_key(TuiState *state, const ArgLayout *layout,
                       ArgActivityLog *log, int key, ArgCommandHandler handler,
                       void *context)
{
    if (key == 27) {
        state->in_menu_detail = false;
    } else if (!state->in_menu_detail) {
        if (key == KEY_ENTER || key == '\n' || key == '\r') {
            if (state->selected == MENU_EXIT) {
                ArgCommand command = {.type = ARG_COMMAND_EXIT};
                if (!handler || handler(context, &command) == ARG_OK) {
                    return true;
                }
            } else {
                state->in_menu_detail = true;
                state->help_top = 0;
            }
        } else if (key == KEY_PPAGE || key == KEY_NPAGE) {
            scroll_log(state, log, content_rows(layout), key);
        } else {
            state->selected = arg_menu_move(state->selected, key);
        }
    } else if (state->selected == MENU_HELP) {
        scroll_help(state, content_rows(layout), key);
    }
    return false;
}

ArgResult arg_tui_run(ArgActivityLog *log, ArgCommandHandler handler,
                      void (*on_idle)(void *context), void *context)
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
    if (cbreak() == OK && noecho() == OK && keypad(stdscr, TRUE) == OK) {
        curs_set(0);
        timeout(100);
        arg_theme_init();
        TuiState state = {.follow_log = true};
        bool redraw = true;
        uint64_t rendered_sequence = 0;
        ArgLayout layout = {0};
        for (;;) {
            if (on_idle) {
                on_idle(context);
            }
            if (redraw || rendered_sequence != arg_log_sequence(log)) {
                int rows, columns;
                getmaxyx(stdscr, rows, columns);
                layout = arg_layout_compute(rows, columns);
                draw_screen(&layout, &state, log);
                rendered_sequence = arg_log_sequence(log);
            }
            int key = getch();
            if (key == ERR) {
                struct pollfd terminal = {.fd = STDIN_FILENO, .events = POLLIN};
                if (poll(&terminal, 1, 0) > 0 &&
                    (terminal.revents & (POLLHUP | POLLERR | POLLNVAL))) {
                    break;
                }
            } else if (key != KEY_RESIZE &&
                       handle_key(&state, &layout, log, key, handler, context)) {
                result = ARG_OK;
                break;
            }
            redraw = key != ERR;
        }
    }
    endwin();
    delscreen(screen);
    return result;
}
