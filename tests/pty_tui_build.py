TUI_OBJECTS = [
    f"build/{module}.o"
    for module in (
        "tui", "layout", "logger", "menu", "theme", "screens", "screens_run",
        "screens_setup", "screens_weight", "screens_monitor", "screens_stop",
        "screens_exit", "help",
    )
]
