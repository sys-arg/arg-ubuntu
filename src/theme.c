#include <curses.h>

#include "theme.h"

enum { NORMAL = 1, SELECTED, DESCRIPTION, SELECTED_DESCRIPTION };

static int colors;

void arg_theme_init(void)
{
    colors = has_colors() && start_color() == OK && COLOR_PAIRS > SELECTED_DESCRIPTION;
    if (colors) {
        short background = COLOR_BLACK;
        short selection = COLORS >= 256 ? 24 : COLOR_BLUE;
        short gray = COLORS >= 256 ? 250 : COLOR_WHITE;
        colors = init_pair(NORMAL, COLOR_WHITE, background) == OK &&
                 init_pair(SELECTED, COLOR_WHITE, selection) == OK &&
                 init_pair(DESCRIPTION, gray, background) == OK &&
                 init_pair(SELECTED_DESCRIPTION, gray, selection) == OK;
    }
    wbkgdset(stdscr, ' ' | (colors ? COLOR_PAIR(NORMAL) : A_NORMAL));
}

void arg_theme_row(int row, int columns, int selected)
{
    attrset(colors ? COLOR_PAIR(selected ? SELECTED : NORMAL) :
            (selected ? A_REVERSE : A_NORMAL));
    mvhline(row, 0, ' ', columns);
}

void arg_theme_description(int selected)
{
    attrset(colors ? (COLOR_PAIR(selected ? SELECTED_DESCRIPTION : DESCRIPTION) |
                     (COLORS >= 256 ? A_NORMAL : A_DIM)) :
            (selected ? A_REVERSE : A_DIM));
}
