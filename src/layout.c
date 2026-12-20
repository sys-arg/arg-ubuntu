#include "layout.h"

ArgLayout arg_layout_compute(int rows, int columns, size_t choices, size_t selected)
{
    ArgLayout layout = {.minimal = true, .footer = -1, .row_height = 1};
    if (rows <= 0 || columns <= 0)
        return layout;

    layout.rows = rows;
    layout.columns = columns;
    layout.minimal = rows < 8 || columns < 23;
    layout.x = !layout.minimal && columns >= 28 ? 2 : 0;
    layout.width = columns - 2 * layout.x;

    if (layout.minimal) {
        layout.activity.row = 1;
        if (choices && rows > 1) {
            layout.menu = (ArgRegion){rows - 1, 1};
            layout.first_choice = selected < choices ? selected : choices - 1;
            layout.visible_choices = 1;
        } else if (rows >= 4) {
            layout.footer = rows - 1;
        }
        layout.activity.height = rows - 1 - layout.menu.height - (layout.footer >= 0);
        return layout;
    }

    layout.footer = rows - 1;
    layout.activity.row = rows >= 22 ? 8 : rows >= 12 ? 5 : 2;
    if (!choices) {
        layout.activity.height = layout.footer - layout.activity.row;
        return layout;
    }

    int room = layout.footer - layout.activity.row - 3;
    if (layout.width < 54 && rows >= 14 && room >= 3)
        layout.row_height = 2;
    if (layout.row_height == 2)
        layout.description_x = 3;
    else if (layout.width >= 43)
        layout.description_x = layout.width >= 76 ? 26 : 22;

    int capacity = (room - 1) / layout.row_height;
    if (capacity < 1)
        capacity = 1;
    bool scroll = (size_t)capacity < choices && room >= 5;
    if (scroll)
        capacity = (room - 2) / layout.row_height;
    layout.visible_choices = (size_t)capacity < choices ? (size_t)capacity : choices;
    if (selected >= choices)
        selected = choices - 1;
    if (selected >= layout.visible_choices)
        layout.first_choice = selected - layout.visible_choices + 1;
    layout.more_choices = scroll && layout.first_choice + layout.visible_choices < choices;

    layout.menu.height = (int)layout.visible_choices * layout.row_height;
    layout.menu.row = layout.footer - layout.menu.height - scroll;
    layout.activity.height = layout.menu.row - 2 - layout.activity.row;
    return layout;
}
