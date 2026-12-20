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
#include "screens_internal.h"
#include "theme.h"
#include "tui.h"

typedef struct {
    int selected;
    bool in_menu_detail;
    int help_top;
    bool follow_log;
    uint64_t log_top;
} TuiState;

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

static void put(const ArgLayout *layout, int row, ThemeColor color, const char *text)
{
    arg_theme_use(color);
    draw_text(row, layout->x, layout->width, text);
}

static void rule(const ArgLayout *layout, int row)
{
    arg_theme_use(THEME_RULE);
    mvhline(row, layout->x, ACS_HLINE, layout->width);
}

static void draw_choice(const ArgLayout *layout, size_t index, bool selected,
                        const char *label, const char *description)
{
    if (index < layout->first_choice || index - layout->first_choice >= layout->visible_choices)
        return;

    int row = layout->menu.row + (int)(index - layout->first_choice) * layout->row_height;
    arg_theme_use(selected ? THEME_SELECTED : THEME_NORMAL);
    if (selected) {
        for (int i = 0; i < layout->row_height; ++i)
            mvhline(row + i, layout->x, ' ', layout->width);
        if (layout->width > 2)
            draw_text(row, layout->x, layout->width, "> ");
    }
    int label_width = layout->width;
    if (layout->row_height == 1 && layout->description_x)
        label_width = layout->description_x - 1;
    int prefix = label_width > 2 ? 2 : 0;
    draw_text(row, layout->x + prefix, label_width - prefix, label);

    if (description && layout->description_x) {
        arg_theme_use(selected ? THEME_SELECTED_DIM : THEME_DIM);
        draw_text(row + layout->row_height - 1, layout->x + layout->description_x,
                  layout->width - layout->description_x, description);
    }
}

static void menu_frame(const ArgLayout *layout, const char *title)
{
    if (layout->minimal || !layout->visible_choices)
        return;

    char line[96];
    snprintf(line, sizeof(line), "%s%s", title, layout->first_choice ? "  [Up for more]" : "");
    rule(layout, layout->menu.row - 2);
    put(layout, layout->menu.row - 1, THEME_TITLE, line);
    if (layout->more_choices)
        put(layout, layout->footer - 1, THEME_DIM, "Down for more items");
}

static int content_rows(const ArgLayout *layout)
{
    return !layout->minimal && layout->activity.height > 0 ?
           layout->activity.height - 1 : layout->activity.height;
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
                     const ArgActivityLog *log, int row, int height)
{
    static const char *const levels[] = {"INFO", "WARN", "ERROR"};
    uint64_t end = arg_log_sequence(log);
    uint64_t oldest = end - arg_log_count(log);
    uint64_t top = displayed_log_top(state, log, height);
    for (int i = 0; i < height && top < end; ++i, ++top) {
        ArgLogEntry entry;
        if (arg_log_read(log, top - oldest, &entry) != ARG_OK)
            break;
        int used = 0;
        if (layout->width >= 32) {
            char stamp[9] = "--:--:--";
            char prefix[20];
            struct tm local;
            if (localtime_r(&entry.timestamp, &local))
                strftime(stamp, sizeof(stamp), "%H:%M:%S", &local);
            snprintf(prefix, sizeof(prefix), "%s %-5s ", stamp, levels[entry.level]);
            arg_theme_use(THEME_DIM);
            used = draw_text(row + i, layout->x, layout->width, prefix);
        }
        arg_theme_use(THEME_NORMAL);
        draw_text(row + i, layout->x + used, layout->width - used, entry.message);
    }
}

static void draw_header(const ArgLayout *layout, const Screens *screens,
                        const ArgTuiSnapshot *snapshot, const char *title)
{
    char text[128], bar[101];
    if (layout->minimal) {
        snprintf(text, sizeof(text), "ARG / %s", title);
        put(layout, 0, THEME_TITLE, text);
        return;
    }

    bool tall = layout->rows >= 22;
    put(layout, 0, THEME_TITLE, "ARG");
    if (tall)
        put(layout, 1, THEME_DIM, "Agent Resource Governor");
    if (snapshot) {
        const ArgPolicyWeightView *weight = &snapshot->weight;
        bool editing = screens->page == SCREEN_CUSTOM;
        bool short_editor = editing && layout->rows < 12;
        const char *policy = weight->desired_known ?
            screen_weight_name(weight->desired_selection.mode) : "Policy unknown";
        if (!short_editor) {
            snprintf(text, sizeof(text), "%s (%s) | Active Programs: %zu", policy,
                     screen_weight_verification(weight->verification), screen_active_instances(snapshot));
            put(layout, tall ? 3 : 1, THEME_NORMAL, text);
        }
        if (editing || (weight->desired_known && layout->rows >= 12)) {
            unsigned ratio = editing ? screens->draft_agent : screen_agent_ratio(weight);
            int ratio_row = tall ? 4 : short_editor ? 1 : 2;
            snprintf(text, sizeof(text), "Agent %u%% / App %u%%", ratio, 100 - ratio);
            put(layout, ratio_row, THEME_DIM, text);
            screen_ratio_bar(bar, layout->width, ratio);
            put(layout, ratio_row + 1, THEME_AGENT, bar);
        }
        if (tall)
            put(layout, 6, THEME_NORMAL, screens_exit_status(screens, &snapshot->exit));
    }
    rule(layout, layout->activity.row - 1);
}

typedef struct {
    const ArgLayout *layout;
    size_t top;
} ScreenViewport;

static void draw_feature_row(void *context, size_t row, ThemeColor color,
                             const char *text, size_t bytes)
{
    const ScreenViewport *viewport = context;
    const ArgLayout *layout = viewport->layout;
    if (row < viewport->top || row - viewport->top >= (size_t)layout->activity.height)
        return;
    int y = layout->activity.row + (int)(row - viewport->top);
    arg_theme_use(color);
    int prefix = 0;
    if (color == THEME_SELECTED) {
        mvhline(y, layout->x, ' ', layout->width);
        prefix = draw_text(y, layout->x, layout->width, "> ");
    }
    draw_text_n(y, layout->x + prefix, layout->width - prefix, text, bytes);
}

static void draw_feature_choice(void *context, size_t index, bool selected,
                                const char *label, const char *description)
{
    const ScreenViewport *viewport = context;
    draw_choice(viewport->layout, index, selected, label, description);
}

static bool feature_has_log(ScreenPage page)
{
    switch (page) {
    case SCREEN_RUN: case SCREEN_AGENT: case SCREEN_APP: case SCREEN_WEIGHT:
    case SCREEN_MONITOR: case SCREEN_STOP: case SCREEN_HELP:
        return true;
    default:
        return false;
    }
}

static ArgLayout draw_screen(int rows, int columns, const TuiState *state,
                             const ArgActivityLog *log, const ArgTuiSnapshot *snapshot,
                             const Screens *screens)
{
    bool feature = snapshot && screens->page != SCREEN_MAIN;
    const char *title = state->in_menu_detail ? arg_menu[state->selected].name :
                        screens_title(screens, snapshot);
    ArgLayout layout = arg_layout_compute(rows, columns, 0, 0);
    ScreenView measured = {.columns = (size_t)layout.width, .separate_menu = !layout.minimal};
    if (feature) {
        screens_view(screens, snapshot, &measured);
        if (measured.separate_menu) {
            layout = arg_layout_compute(rows, columns, measured.choices, measured.selected);
            if (screens->page == SCREEN_CUSTOM && rows < 12) {
                /* Keep the ratio and gauge above the divider in short terminals. */
                layout.activity.row += 2;
                layout.activity.height -= 2;
            }
        }
    } else if (!state->in_menu_detail) {
        layout = arg_layout_compute(rows, columns, MENU_COUNT, (size_t)state->selected);
    }

    erase();
    draw_header(&layout, screens, snapshot, title);
    if (snapshot && layout.rows < 22 && layout.activity.height > 1) {
        const char *status = screens_exit_status(screens, &snapshot->exit);
        if (*status) {
            put(&layout, layout.activity.row++, THEME_NORMAL, status);
            --layout.activity.height;
        }
    }
    const char *footer = "Up/Down: Navigate | Enter: Select | Esc: Back | PgUp/PgDn: Scroll";
    if (feature) {
        ScreenViewport viewport = {.layout = &layout,
            .top = screens_top(screens, &measured, (size_t)layout.activity.height)};
        ScreenView rendered = {.columns = measured.columns, .separate_menu = measured.separate_menu,
            .draw = draw_feature_row, .draw_choice = draw_feature_choice, .context = &viewport};
        screens_view(screens, snapshot, &rendered);
        if (!layout.minimal && feature_has_log(screens->page) && viewport.top == 0 &&
            measured.rows < (size_t)layout.activity.height) {
            int row = layout.activity.row + (int)measured.rows;
            put(&layout, row++, THEME_TITLE, "ACTIVITY LOG");
            TuiState tail = {.follow_log = true};
            draw_log(&layout, &tail, log, row, layout.activity.height - (int)measured.rows - 1);
        }
        if (screens->page == SCREEN_CUSTOM) {
            static const char custom_footer[] =
                "Left/Right: Adjust | Up/Down: Select | Enter: Confirm | Esc: Cancel";
            footer = layout.width >= (int)sizeof(custom_footer) - 1 ? custom_footer :
                "←→ Edit  ↑↓ Select  Enter OK  Esc Cancel";
        }
    } else if (!state->in_menu_detail) {
        int row = layout.activity.row;
        if (!layout.minimal && layout.activity.height)
            put(&layout, row++, THEME_TITLE, "ACTIVITY LOG");
        draw_log(&layout, state, log, row, content_rows(&layout));
        for (int i = 0; i < MENU_COUNT; ++i)
            draw_choice(&layout, (size_t)i, state->selected == i,
                        arg_menu[i].name, arg_menu[i].description);
        footer = "Up/Down: Navigate | Enter: Select | PgUp/PgDn: Scroll Log";
    } else if (state->selected == MENU_HELP) {
        for (int i = 0; i < layout.activity.height && state->help_top + i < HELP_COUNT; ++i)
            put(&layout, layout.activity.row + i, THEME_NORMAL, help_lines[state->help_top + i]);
        footer = "Esc: Back | PgUp/PgDn: Scroll";
    } else if (layout.activity.height) {
        put(&layout, layout.activity.row, THEME_NORMAL, "Feature unavailable");
        footer = "Esc: Back";
    }
    menu_frame(&layout, title);
    if (layout.footer >= 0)
        put(&layout, layout.footer, THEME_DIM, footer);
    refresh();
    return layout;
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
        scroll_help(state, layout->activity.height, key);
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
                layout = draw_screen(rows, columns, &state, log, snapshot, &screens);
                rendered_sequence = arg_log_sequence(log);
                rendered_revision = revision;
            }
            if (snapshot && pending_key != ERR) {
                int key = pending_key;
                pending_key = ERR;
                if (screens.page != SCREEN_MAIN)
                    screens_key(&screens, snapshot, controller, key, (size_t)layout.width,
                                (size_t)layout.activity.height, !layout.minimal);
                else if (screen_enter(key))
                    screens_open(&screens, state.selected, snapshot);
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
