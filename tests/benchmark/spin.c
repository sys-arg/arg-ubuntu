#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define BINS 5
#define BATCH_SIZE 32768

static uint64_t clock_ns(clockid_t clock_id)
{
    struct timespec now;
    if (clock_gettime(clock_id, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

int main(void)
{
    uint64_t start, end, stop;
    if (scanf("%" SCNu64 " %" SCNu64 " %" SCNu64, &start, &end, &stop) != 3 ||
        start >= end || end >= stop || end - start < BINS)
        return 2;

    uint64_t boundary[BINS + 1];
    uint64_t completed[BINS] = {0};
    uint64_t span = end - start;
    for (unsigned i = 0; i <= BINS; ++i)
        boundary[i] = start + span / BINS * i + span % BINS * i / BINS;

    uint64_t state = 42;
    uint64_t cpu_start = 0, cpu_end = 0, sampled_start = 0, sampled_end = 0;
    uint64_t first = clock_ns(CLOCK_MONOTONIC);
    uint64_t now = first;
    unsigned bin = 0;
    if (first == 0 || first >= start)
        return 2;

    while (now < stop) {
        uint64_t batch_start = now;
        for (unsigned i = 0; i < BATCH_SIZE; ++i) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
        }
        now = clock_ns(CLOCK_MONOTONIC);
        if (now == 0)
            return 2;
        if (!sampled_start && now >= start) {
            sampled_start = now;
            cpu_start = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
        }
        if (!sampled_end && now >= end) {
            sampled_end = now;
            cpu_end = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
        }
        while (bin + 1 < BINS && batch_start >= boundary[bin + 1])
            ++bin;
        if (batch_start >= boundary[bin] && now <= boundary[bin + 1])
            ++completed[bin];
    }

    if (cpu_start == 0 || cpu_end < cpu_start || sampled_start >= end)
        return 2;
    uint64_t batches = 0;
    for (unsigned i = 0; i < BINS; ++i)
        batches += completed[i];
    printf("{\"batches\":%" PRIu64 ",\"iterations_per_batch\":%d,\"start_ns\":%" PRIu64
           ",\"end_ns\":%" PRIu64 ",\"first_ns\":%" PRIu64 ",\"last_ns\":%" PRIu64
           ",\"sampled_start_ns\":%" PRIu64 ",\"sampled_end_ns\":%" PRIu64
           ",\"cpu_ns\":%" PRIu64 ",\"bins\":[",
           batches, BATCH_SIZE, start, end, first, now, sampled_start, sampled_end, cpu_end - cpu_start);
    for (unsigned i = 0; i < BINS; ++i)
        printf("%s%" PRIu64, i == 0 ? "" : ",", completed[i]);
    printf("],\"checksum\":\"%016" PRIx64 "\"}\n", state);
    return fflush(stdout) == EOF;
}
