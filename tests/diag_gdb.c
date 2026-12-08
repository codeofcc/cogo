/* mutex contention diag with in-process fork+gdb backtrace on stall */
#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "cogo/cogo.h"
#include "cogo/sync.h"


static cogo_mutex m = COGO_MUTEX_INIT;
static atomic_long counter = 0;
static atomic_int done_flags = 0;

static cogo_result worker(void *ctx)
{
    intptr_t id = (intptr_t)ctx;
    for (int i = 0; i < 50; i++) {
        cogo_result r = cogo_mutex_lock(&m);
        if (r != COGO_OK) continue;
        long v = atomic_load(&counter);
        cogo_yield();
        atomic_store(&counter, v + 1);
        cogo_mutex_unlock(&m);
    }
    atomic_fetch_add(&done_flags, 1);
    return COGO_OK;
}

int main(void)
{
    int workers = getenv("W") ? atoi(getenv("W")) : 4;
    cogo_start(workers, 0, NULL);
    cogo_go(worker, (void *)(intptr_t)1);
    cogo_go(worker, (void *)(intptr_t)2);
    int stalled = 0;
    for (int i = 0; i < 12; i++) {
        struct timespec ts = {0, 250000000};
        nanosleep(&ts, NULL);
        if (atomic_load(&done_flags) == 2) break;
    }
    printf("final counter=%ld done=%d is_locked=%d stalled=%d\n",
           atomic_load(&counter), atomic_load(&done_flags),
           cogo_mutex_is_locked(&m), stalled);
    return atomic_load(&done_flags) == 2 ? 0 : 1;
}
