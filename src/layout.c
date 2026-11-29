#include "layout.h"

ArgLayout arg_layout_compute(int rows, int columns)
{
    ArgLayout layout = {0};
    layout.columns = columns > 0 ? columns : 0;
    layout.mode = ARG_LAYOUT_MINIMAL;
    if (rows <= 0 || columns <= 0) {
        return layout;
    }

    if (columns >= 120 && rows >= 35) {
        layout.mode = ARG_LAYOUT_FULL;
    } else if (columns >= 80 && rows >= 24) {
        layout.mode = ARG_LAYOUT_STANDARD;
    } else if (columns >= 60 && rows >= 20) {
        layout.mode = ARG_LAYOUT_COMPACT;
    } else if (columns >= 40 && rows >= 15) {
        layout.mode = ARG_LAYOUT_NARROW;
    } else if (columns >= 32 && rows >= 11) {
        layout.mode = ARG_LAYOUT_SCROLL;
    }

    layout.status.height = 1;
    layout.menu.height = layout.mode < ARG_LAYOUT_SCROLL ? 6 : 1;
    if (rows == 1) {
        layout.menu.height = 0;
    } else if (layout.mode == ARG_LAYOUT_SCROLL) {
        layout.menu.height = 3;
    }
    layout.activity.row = layout.status.height;
    layout.activity.height = rows - layout.status.height - layout.menu.height;
    layout.menu.row = layout.activity.row + layout.activity.height;
    return layout;
}
