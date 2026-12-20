#ifndef ARG_METRICS_H
#define ARG_METRICS_H

#include <stdbool.h>
#include <stdint.h>

bool arg_metrics_cpu_delta(uint64_t previous, uint64_t current,
                           uint64_t elapsed_usec, uint64_t *delta);
double arg_metrics_cpu_percent(double delta_usec, uint64_t elapsed_usec);
bool arg_metrics_cpu_share(double delta_usec, double total_usec, double *percent);
double arg_metrics_memory_mib(double bytes);

/* fd is an open cgroup directory. Each output is written only on success. */
bool arg_metrics_read_cpu(int fd, uint64_t *usage_usec);
bool arg_metrics_read_memory(int fd, uint64_t *bytes);

#endif
