#include <curses.h>

#include "menu.h"

const MenuItem arg_menu[MENU_COUNT] = {
    [MENU_RUN] = {"Run", "Choose an Agent or App to launch in a managed scope."},
    [MENU_WEIGHT] = {"Weight", "Review and adjust the relative CPU weights for Agents and Apps."},
    [MENU_MONITOR] = {"Monitor", "View the resource usage of managed scopes."},
    [MENU_STOP] = {"Stop", "Choose a managed instance to stop."},
    [MENU_HELP] = {"Help", "Read navigation, screen and Activity Log controls."},
    [MENU_EXIT] = {"Exit", "Close ARG and restore the terminal."},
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
