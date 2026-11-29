#include <assert.h>

/* Standalone test registered by filename. Test the production calculation
 * without adding a dependency to the shared test Makefile.
 */
#include "../src/layout.c"

int main(void)
{
    assert(arg_layout_compute(50, 160).mode == ARG_LAYOUT_FULL);
    assert(arg_layout_compute(35, 120).mode == ARG_LAYOUT_FULL);
    assert(arg_layout_compute(24, 80).mode == ARG_LAYOUT_STANDARD);
    assert(arg_layout_compute(20, 60).mode == ARG_LAYOUT_COMPACT);
    assert(arg_layout_compute(15, 40).mode == ARG_LAYOUT_NARROW);
    assert(arg_layout_compute(11, 32).mode == ARG_LAYOUT_SCROLL);
    assert(arg_layout_compute(10, 30).mode == ARG_LAYOUT_MINIMAL);
    assert(arg_layout_compute(3, 10).mode == ARG_LAYOUT_MINIMAL);
    assert(arg_layout_compute(0, 10).activity.height == 0);
    assert(arg_layout_compute(10, 0).status.height == 0);

    for (int rows = 1; rows <= 55; ++rows) {
        for (int columns = 1; columns <= 170; ++columns) {
            ArgLayout layout = arg_layout_compute(rows, columns);
            assert(layout.columns == columns);
            assert(layout.status.row == 0 && layout.status.height == 1);
            assert(layout.activity.row == 1 && layout.activity.height >= 0);
            assert(layout.menu.row == 1 + layout.activity.height);
            assert(layout.menu.row + layout.menu.height == rows);
            assert(layout.menu.height >= 0 && layout.menu.height <= 6);
        }
    }
    return 0;
}
