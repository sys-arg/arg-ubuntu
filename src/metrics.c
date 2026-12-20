#define _POSIX_C_SOURCE 200809L

#include "metrics.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

bool arg_metrics_cpu_delta(uint64_t previous, uint64_t current,
                           uint64_t elapsed_usec, uint64_t *delta)
{
    if (elapsed_usec == 0 || current < previous)
        return false;
    *delta = current - previous;
    return true;
}

double arg_metrics_cpu_percent(double delta_usec, uint64_t elapsed_usec)
{
    return delta_usec / (double)elapsed_usec * 100.0;
}

bool arg_metrics_cpu_share(double delta_usec, double total_usec, double *percent)
{
    if (total_usec == 0)
        return false;
    *percent = delta_usec / total_usec * 100.0;
    return true;
}

double arg_metrics_memory_mib(double bytes)
{
    return bytes / (1024.0 * 1024.0);
}

static FILE *open_stat(int fd, const char *name)
{
    int file = openat(fd, name, O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return NULL;

    FILE *stream = fdopen(file, "r");
    if (!stream)
        close(file);
    return stream;
}

static bool read_counter(const char *line, uint64_t *value)
{
    while (isspace((unsigned char)*line))
        ++line;
    if (*line < '0' || *line > '9')
        return false;

    char *end;
    errno = 0;
    uintmax_t number = strtoumax(line, &end, 10);
    if (errno == ERANGE || number > UINT64_MAX)
        return false;
    while (isspace((unsigned char)*end))
        ++end;
    if (*end != '\0')
        return false;

    *value = (uint64_t)number;
    return true;
}

bool arg_metrics_read_cpu(int fd, uint64_t *usage_usec)
{
    FILE *stream = open_stat(fd, "cpu.stat");
    if (!stream)
        return false;

    const char key[] = "usage_usec";
    char line[128];
    bool valid = false;
    while (fgets(line, sizeof line, stream)) {
        if (strncmp(line, key, sizeof key - 1) == 0 &&
            isspace((unsigned char)line[sizeof key - 1])) {
            valid = strchr(line, '\n') != NULL &&
                    read_counter(line + sizeof key - 1, usage_usec);
            break;
        }
        if (!strchr(line, '\n'))
            break;
    }
    fclose(stream);
    return valid;
}

bool arg_metrics_read_memory(int fd, uint64_t *bytes)
{
    FILE *stream = open_stat(fd, "memory.current");
    if (!stream)
        return false;

    char line[128];
    bool valid = fgets(line, sizeof line, stream) &&
                 strchr(line, '\n') != NULL && read_counter(line, bytes);
    fclose(stream);
    return valid;
}
