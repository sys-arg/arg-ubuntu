#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char *argv[])
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        if (puts("Usage: arg [--help]") == EOF || fflush(stdout) == EOF) {
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    if (argc == 1) {
        fputs("arg: interactive mode is not implemented yet.\n", stderr);
    } else {
        fputs("arg: invalid arguments. Use --help for usage.\n", stderr);
    }
    return EXIT_FAILURE;
}
