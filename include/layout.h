#ifndef ARG_LAYOUT_H
#define ARG_LAYOUT_H

typedef enum {
    ARG_LAYOUT_FULL,
    ARG_LAYOUT_STANDARD,
    ARG_LAYOUT_COMPACT,
    ARG_LAYOUT_NARROW,
    ARG_LAYOUT_SCROLL,
    ARG_LAYOUT_MINIMAL
} ArgLayoutMode;

typedef struct {
    int row;
    int height;
} ArgRegion;

typedef struct {
    ArgLayoutMode mode;
    int columns;
    ArgRegion status;
    ArgRegion activity;
    ArgRegion menu;
} ArgLayout;

ArgLayout arg_layout_compute(int rows, int columns);

#endif
