#ifndef ARG_THEME_H
#define ARG_THEME_H

typedef enum {
    THEME_NORMAL = 1,
    THEME_DIM,
    THEME_TITLE,
    THEME_RULE,
    THEME_SELECTED,
    THEME_SELECTED_DIM,
    THEME_AGENT,
    THEME_APP,
} ThemeColor;

void arg_theme_init(void);
void arg_theme_use(ThemeColor color);

#endif
