/* Time spent in a few costly host operations, for the long-frame log of FOTR_FPSLOG=1 (runtime/framerate.c).
 * Totals since start; framerate.c prints the difference over each long frame. Written from the guest thread
 * without locks: a diagnostic, a rare torn read does not matter. */
#ifndef FOTR_PERF_H
#define FOTR_PERF_H
#include <time.h>

enum {
    PERF_FILE_OPEN,     /* NtCreateFile/NtOpenFile, runtime/kernel.c */
    PERF_FILE_READ,     /* NtReadFile */
    PERF_N
};
#define PERF_NAMES { "file open", "file read" }

extern double fotr_perf_t[PERF_N];
extern unsigned fotr_perf_n[PERF_N];

static inline double fotr_perf_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}
#define PERF_BEGIN(tag) double perf_t0_##tag = fotr_perf_now()
#define PERF_END_AS(tag, k) (fotr_perf_t[k] += fotr_perf_now() - perf_t0_##tag, fotr_perf_n[k]++)
#define PERF_END(k) PERF_END_AS(k, k)

#endif
