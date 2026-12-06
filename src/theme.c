#include <curses.h>

#include "theme.h"

static bool colors;

void arg_theme_init(void)
{
    colors = has_colors() && start_color() == OK && COLOR_PAIRS > THEME_APP;
    if (colors) {
        bool extended = COLORS >= 256;
        short background = extended ? 233 : COLOR_BLACK;
        short selection = extended ? 237 : COLOR_BLUE;
        colors = init_pair(THEME_NORMAL, extended ? 254 : COLOR_WHITE, background) == OK &&
                 init_pair(THEME_DIM, extended ? 248 : COLOR_WHITE, background) == OK &&
                 init_pair(THEME_TITLE, extended ? 189 : COLOR_CYAN, background) == OK &&
                 init_pair(THEME_RULE, extended ? 239 : COLOR_BLUE, background) == OK &&
                 init_pair(THEME_SELECTED, extended ? 255 : COLOR_WHITE, selection) == OK &&
                 init_pair(THEME_SELECTED_DIM, extended ? 250 : COLOR_WHITE, selection) == OK &&
                 init_pair(THEME_AGENT, extended ? 105 : COLOR_MAGENTA, background) == OK &&
                 init_pair(THEME_APP, extended ? 72 : COLOR_GREEN, background) == OK;
    }
    wbkgdset(stdscr, ' ' | (colors ? COLOR_PAIR(THEME_NORMAL) : A_NORMAL));
}

void arg_theme_use(ThemeColor color)
{
    if (colors) {
        attrset(COLOR_PAIR(color) | (color == THEME_TITLE ? A_BOLD : A_NORMAL));
        return;
    }
    switch (color) {
    case THEME_SELECTED: attrset(A_REVERSE); break;
    case THEME_SELECTED_DIM: attrset(A_REVERSE | A_DIM); break;
    case THEME_TITLE: attrset(A_BOLD); break;
    case THEME_DIM: case THEME_RULE: attrset(A_DIM); break;
    default: attrset(A_NORMAL); break;
    }
}
