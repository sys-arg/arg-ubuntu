#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "controller.h"

static int run(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fputs("arg: interactive mode requires a terminal.\n", stderr);
        return EXIT_FAILURE;
    }

    ArgActivityLog *log = arg_log_create();
    if (!log) {
        fputs("arg: cannot initialize Activity Log.\n", stderr);
        return EXIT_FAILURE;
    }
    ArgController *controller = NULL;
    char error[512];
    ArgResult result = arg_controller_create(log, &controller, error, sizeof error);
    if (result == ARG_OK) {
        ArgTuiController tui = arg_controller_tui(controller);
        result = arg_tui_run_with_controller(log, &tui);
        if (result != ARG_OK) {
            const char *detail = arg_controller_error(controller);
            snprintf(error, sizeof error, "%s", detail ? detail :
                     (result == ARG_UNAVAILABLE ? "cannot initialize terminal" :
                                                  "interactive session interrupted"));
        }
    }
    arg_controller_destroy(controller);
    arg_log_destroy(log);
    if (result != ARG_OK) {
        fprintf(stderr, "arg: %s.\n", error);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int main(int argc, char *argv[])
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        if (puts("Usage: arg [--help]") == EOF || fflush(stdout) == EOF) {
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    if (argc == 1) {
        return run();
    }
    fputs("arg: invalid arguments. Use --help for usage.\n", stderr);
    return EXIT_FAILURE;
}
