#ifndef ARG_MENU_H
#define ARG_MENU_H

enum { MENU_RUN, MENU_WEIGHT, MENU_MONITOR, MENU_STOP, MENU_HELP, MENU_EXIT,
       MENU_COUNT };

typedef struct {
    const char *name;
    const char *description;
} MenuItem;

extern const MenuItem arg_menu[MENU_COUNT];
int arg_menu_move(int selected, int key);

#endif
