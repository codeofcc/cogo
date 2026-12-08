#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <time.h>
#include "cogo/cogo.h"

static _Atomic int s_turn;
static _Atomic int s_done[2];
static _Atomic long s_yields;

static cogo_result pp_fn(void *arg)
{
    int me = (int)(intptr_t)arg;
    for (int i = 0; i < 100000; i++) {
        while (atomic_load(&s_turn) != me) {
            /* spin until my turn */
        }
        atomic_store(&s_turn, 1 - me);
        cogo_yield();
        atomic_fetch_add(&s_yields, 1);
    }
    atomic_store(&s_done[me], 1);
    return COGO_OK;
}

int main(void)
{
    if (cogo_start(2, 0, NULL) != COGO_OK) { puts("start FAIL"); return 1; }
    cogo_id a = cogo_go(pp_fn, (void *)(intptr_t)0);
    cogo_id b = cogo_go(pp_fn, (void *)(intptr_t)1);
    printf("a=%llu b=%llu\n", (unsigned long long)a, (unsigned long long)b);
    fflush(stdout);
    for (int i = 0; i < 1000; i++) {
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
        if (atomic_load(&s_done[0]) && atomic_load(&s_done[1])) break;
    }
    printf("done: yields=%ld done0=%d done1=%d\n",
           atomic_load(&s_yields), atomic_load(&s_done[0]), atomic_load(&s_done[1]));
    cogo_scheduler_stop(cogo_default_scheduler());
    puts("PASS");
    return (atomic_load(&s_done[0]) && atomic_load(&s_done[1])) ? 0 : 1;
}
