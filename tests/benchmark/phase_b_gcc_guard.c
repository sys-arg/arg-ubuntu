#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *expected_cpu = getenv("ARG_BENCH_GCC_CPU");
    const char *expected_group = getenv("ARG_BENCH_GCC_CGROUP");
    const char *log = getenv("ARG_BENCH_GCC_LOG");
    if (argc < 2 || !expected_cpu || !expected_group || !log)
        return 125;

    char *end;
    errno = 0;
    long cpu = strtol(expected_cpu, &end, 10);
    cpu_set_t mask;
    if (errno || end == expected_cpu || *end || cpu < 0 || cpu >= CPU_SETSIZE ||
        sched_getaffinity(0, sizeof mask, &mask) < 0 ||
        CPU_COUNT(&mask) != 1 || !CPU_ISSET(cpu, &mask))
        return 125;

    char group[4096];
    FILE *input = fopen("/proc/self/cgroup", "r");
    if (!input)
        return 125;
    int read = fgets(group, sizeof group, input) != NULL;
    int closed = fclose(input);
    char *newline = read ? strchr(group, '\n') : NULL;
    if (closed || !newline || strncmp(group, "0::", 3))
        return 125;
    *newline = '\0';
    if (strcmp(group + 3, expected_group))
        return 125;

    struct timespec now;
    const char *name = strrchr(argv[1], '/');
    name = name ? name + 1 : argv[1];
    FILE *out = fopen(log, "a");
    if (!out)
        return 125;
    int recorded = clock_gettime(CLOCK_MONOTONIC, &now) == 0 &&
        fprintf(out, "%ld %ld.%09ld %ld %s\n", (long)getpid(), (long)now.tv_sec,
                now.tv_nsec, cpu, name) > 0;
    if (fclose(out) || !recorded)
        return 125;
    execvp(argv[1], &argv[1]);
    return 126;
}
