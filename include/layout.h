#ifndef ARG_LAYOUT_H
#define ARG_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    int row;
    int height;
} ArgRegion;

typedef struct {
    int rows;
    int columns;
    int x;
    int width;
    int footer;
    bool minimal;
    ArgRegion activity;
    ArgRegion menu;
    int row_height;
    int description_x;
    size_t first_choice;
    size_t visible_choices;
    bool more_choices;
} ArgLayout;

ArgLayout arg_layout_compute(int rows, int columns, size_t choices, size_t selected);

#endif
