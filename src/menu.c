#include <curses.h>

#include "menu.h"

const MenuItem arg_menu[MENU_COUNT] = {
    [MENU_RUN] = {"Run", "Launch an agent or application"},
    [MENU_WEIGHT] = {"Weight", "Adjust CPU allocation ratio"},
    [MENU_MONITOR] = {"Monitor", "View group resource usage"},
    [MENU_STOP] = {"Stop", "Terminate a managed program"},
    [MENU_HELP] = {"Help", "Explore features and setup"},
    [MENU_EXIT] = {"Exit", "Close ARG safely"},
};

int arg_menu_move(int selected, int key)
{
    switch (key) {
    case KEY_UP:
    case KEY_LEFT:
        return selected > 0 ? selected - 1 : selected;
    case KEY_DOWN:
    case KEY_RIGHT:
        return selected < MENU_COUNT - 1 ? selected + 1 : selected;
    case KEY_HOME:
        return 0;
    case KEY_END:
        return MENU_COUNT - 1;
    default:
        return selected;
    }
}
