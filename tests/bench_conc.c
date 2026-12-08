// concurrency bench: 8 coros x 100k yields on shared 4-worker pool.
// High migration rate -> task->back written by different cores over time.
#include "cogo/cogo.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

#define NCOROS 8
#define ROUNDS 100000

static _Atomic int s_done;
static _Atomic long s_total;

static cogo_result spinner(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUNDS; ++i) {
        cogo_yield();
        atomic_fetch_add_explicit(&s_total, 1, memory_order_relaxed);
    }
    atomic_fetch_add(&s_done, 1);
    return COGO_OK;
}

int main(void) {
    struct timespec t0, t1, ts = {0, 10 * 1000 * 1000};
    cogo_start(4, 0, NULL);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int k = 0; k < NCOROS; ++k) {
        cogo_go(spinner, NULL);
    }
    while (atomic_load(&s_done) < NCOROS) {
        nanosleep(&ts, NULL);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ns = (t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec);
    printf("conc: %d coros x %d yields, wall=%.2f ms, %.1f ns/yield\n",
           NCOROS, ROUNDS, ns / 1e6, (double)ns / (NCOROS * ROUNDS));
    cogo_scheduler_stop(cogo_default_scheduler());
    return 0;
}
