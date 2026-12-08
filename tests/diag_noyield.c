/* bisect: lock WITHOUT yield inside CS, W=4 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "cogo/cogo.h"
#include "cogo/sync.h"

static cogo_mutex m = COGO_MUTEX_INIT;
static atomic_long counter = 0;
static atomic_int done_flags = 0;

static cogo_result worker_noyield(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < 200; i++) {
        if (cogo_mutex_lock(&m) != COGO_OK) continue;
        long v = atomic_load(&counter);
        atomic_store(&counter, v + 1);      /* NO yield inside CS */
        cogo_mutex_unlock(&m);
        cogo_yield();                       /* yield OUTSIDE the lock */
    }
    atomic_fetch_add(&done_flags, 1);
    return COGO_OK;
}

int main(void)
{
    int workers = getenv("W") ? atoi(getenv("W")) : 4;
    cogo_start(workers, 0, NULL);
    cogo_go(worker_noyield, NULL);
    cogo_go(worker_noyield, NULL);
    for (int i = 0; i < 40; i++) {
        struct timespec ts = {0, 250000000};
        nanosleep(&ts, NULL);
        if (atomic_load(&done_flags) == 2) break;
    }
    printf("no-yield-in-CS: counter=%ld done=%d is_locked=%d\n",
           atomic_load(&counter), atomic_load(&done_flags),
           cogo_mutex_is_locked(&m));
    return atomic_load(&done_flags) == 2 ? 0 : 1;
}
