/* minimal: does cogo_start + go of a trivial task survive on arm64? */
#include <stdio.h>
#include <time.h>
#include "cogo/cogo.h"

static cogo_result trivial(void *ctx)
{
    (void)ctx;
    printf("task ran, is_coro=%d id=%llu\n", cogo_is_coroutine(),
           (unsigned long long)cogo_current_task_id());
    fflush(stdout);
    return COGO_OK;
}

static cogo_result yielder(void *ctx)
{
    (void)ctx;
    printf("task: before yield\n");
    fflush(stdout);
    cogo_yield();
    printf("task: after yield\n");
    fflush(stdout);
    return COGO_OK;
}

static cogo_result suspender(void *ctx)
{
    (void)ctx;
    printf("task: suspending\n");
    fflush(stdout);
    cogo_suspend();
    printf("task: resumed from suspend\n");
    fflush(stdout);
    return COGO_OK;
}

static void wait_drain(void)
{
    for (int i = 0; i < 2000 && cogo_scheduler_task_count(NULL) != 0; i++) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
}

int main(void)
{
    printf("step 1: start\n");
    fflush(stdout);
    cogo_start(2, 0, NULL);
    printf("step 2: go trivial\n");
    fflush(stdout);
    cogo_go(trivial, NULL);
    wait_drain();
    printf("step 3: go yielder\n");
    fflush(stdout);
    cogo_go(yielder, NULL);
    wait_drain();
    printf("step 4: go suspender + wakeup\n");
    fflush(stdout);
    cogo_id id = cogo_go(suspender, NULL);
    struct timespec ts = {0, 50000000};
    nanosleep(&ts, NULL);
    printf("step 5: wakeup\n");
    fflush(stdout);
    cogo_suspend_token tok = {id, 0};
    int r = cogo_wakeup(tok, NULL, NULL);
    printf("step 6: wakeup r=%d\n", r);
    fflush(stdout);
    wait_drain();
    printf("ALL OK\n");
    return 0;
}
