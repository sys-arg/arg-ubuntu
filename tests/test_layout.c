#include <assert.h>

/* Standalone test registered by filename. */
#include "../src/layout.c"

int main(void)
{
    ArgLayout full = arg_layout_compute(34, 104, 6, 0);
    assert(!full.minimal && full.x == 2 && full.width == 100);
    assert(full.activity.row == 8 && full.menu.row == 27 && full.footer == 33);
    assert(full.visible_choices == 6 && full.description_x == 26);

    ArgLayout compact = arg_layout_compute(15, 48, 6, 0);
    assert(!compact.minimal && compact.x == 2 && compact.width == 44);
    assert(compact.activity.row == 5 && compact.row_height == 2);
    assert(compact.description_x == 3 && compact.visible_choices == 2);
    assert(compact.first_choice == 0 && compact.more_choices);

    ArgLayout end = arg_layout_compute(15, 48, 6, 5);
    assert(end.first_choice == 4 && !end.more_choices);
    assert(arg_layout_compute(6, 40, 6, 0).minimal);
    assert(arg_layout_compute(22, 22, 6, 0).minimal);
    assert(arg_layout_compute(0, 10, 6, 0).activity.height == 0);
    assert(arg_layout_compute(10, 0, 6, 0).menu.height == 0);

    for (int rows = 1; rows <= 55; ++rows) {
        for (int columns = 1; columns <= 170; ++columns) {
            for (size_t choices = 0; choices <= 9; ++choices) {
                size_t selected = choices ? choices - 1 : 0;
                ArgLayout layout = arg_layout_compute(rows, columns, choices, selected);
                assert(layout.columns == columns);
                assert(layout.x + layout.width <= columns);
                assert(layout.activity.row + layout.activity.height <= rows);
                assert(layout.activity.height >= 0);
                assert(layout.menu.row + layout.menu.height <= rows);
                assert(layout.menu.height == (int)layout.visible_choices * layout.row_height);
                assert(layout.visible_choices <= choices);
                if (layout.visible_choices) {
                    assert(layout.activity.row + layout.activity.height <= layout.menu.row);
                    assert(layout.first_choice + layout.visible_choices <= choices);
                    assert(selected >= layout.first_choice);
                    assert(selected - layout.first_choice < layout.visible_choices);
                }
                if (layout.footer >= 0) {
                    assert(layout.footer == rows - 1);
                    assert(layout.menu.row + layout.menu.height <= layout.footer);
                }
            }
        }
    }
    return 0;
}
