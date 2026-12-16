/* stress: cancel of a RUNNING/yielding task must always be observed.
 * Regression for milestone-2 bug #3: cogo_task_cancel() used to free a
 * YIELDED task sitting in the READY queue (it treated READY as
 * "never started"), so the coroutine never resumed and never observed
 * the cancellation. 200 iterations, ~3 s. */
#define _POSIX_C_SOURCE 199309L /* nanosleep under -std=c11 without -pthread */
#include <stdatomic.h>
#include <time.h>
#include <stdio.h>
#include "cogo/cogo.h"

#define ITERS     200

static atomic_int s_exit;
static atomic_int s_stalls;


static cogo_result running_task(void *ctx)
{
    (void)ctx;
    /* Unbounded until canceled: a fixed RUN_LOOPS finishes in <10ms on fast
     * machines, so cancel (10ms later) returns ENOENT on an already-reaped
     * task and the test self-destructs. The 1e9 cap is only a safety valve:
     * reaching it means cancel never landed (test reports STALL/exit=2). */
    for (uint64_t i = 0; i < 1000000000ULL; i++) {
        if (cogo_task_canceled()) {
            atomic_store(&s_exit, 1);
            return COGO_OK;
        }
        if ((i & 1023) == 0) {
            cogo_yield();
        }
    }
    atomic_store(&s_exit, 2);
    return COGO_OK;
}

static void msleep(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

int main(void)
{
    cogo_start(4, 0, NULL);
    int bad = 0;
    for (int it = 0; it < ITERS; it++) {
        atomic_store(&s_exit, 0);
        cogo_id id = cogo_go(running_task, NULL);
        msleep(10);
        cogo_result r = cogo_task_cancel(id);
        if (r != COGO_OK) {
            printf("iter %d: cancel r=%d\n", it, r);
            bad++;
        }
        /* wait up to 1000 ms for the cooperative exit */
        int waited = 0;
        while (atomic_load(&s_exit) == 0 && waited < 1000) {
            msleep(1);
            waited++;
        }
        if (atomic_load(&s_exit) != 1) {
            printf("iter %d: STALL exit=%d after %dms\n", it,
                   atomic_load(&s_exit), waited);
            s_stalls++;
            bad++;
            if (atomic_load(&s_exit) == 0) {
                /* unstick: keep waiting once, longer */
                int w2 = 0;
                while (atomic_load(&s_exit) == 0 && w2 < 3000) {
                    msleep(1);
                    w2++;
                }
                printf("  extra wait: exit=%d\n", atomic_load(&s_exit));
            }
            if (it > ITERS - 10) break;
        }
        /* drain before next iteration */
        int w3 = 0;
        while (cogo_scheduler_task_count(NULL) != 0 && w3 < 2000) {
            msleep(1);
            w3++;
        }
    }
    printf("done: stalls=%d bad=%d\n", s_stalls ? 1 : 0, bad);
    return bad ? 1 : 0;
}
