#include "metrics.h"

#include <assert.h>

int main(void)
{
    uint64_t delta = 0;
    double share = 0;
    assert(arg_metrics_cpu_delta(100, 3000100, 1500000, &delta));
    assert(delta == 3000000);
    assert(arg_metrics_cpu_percent((double)delta, 1500000) == 200.0);
    assert(arg_metrics_cpu_share((double)delta, 4000000.0, &share));
    assert(share == 75.0);
    assert(!arg_metrics_cpu_share(0, 0, &share));
    assert(!arg_metrics_cpu_delta(100, 99, 1500000, &delta));
    assert(!arg_metrics_cpu_delta(100, 101, 0, &delta));
    assert(arg_metrics_cpu_delta(UINT64_MAX - 1, UINT64_MAX, 1, &delta));
    assert(delta == 1);
    assert(arg_metrics_memory_mib(1572864) == 1.5);
    return 0;
}
