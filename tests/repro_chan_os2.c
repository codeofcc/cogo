/* repro2: shape A with per-value logging to find the duplicated values */
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "cogo/cogo.h"
#include "cogo/sync.h"

static cogo_chan *ch;
static atomic_long sum = 0;
static atomic_int npush = 0;
static int seen[200];

static cogo_result popper(void *ctx)
{
    (void)ctx;
    int v;
    for (;;) {
        cogo_result r = cogo_chan_pop(ch, &v);
        if (r == COGO_OK) {
            atomic_fetch_add(&sum, v);
            if (v >= 0 && v < 200) {
                seen[v]++;
                if (seen[v] > 1) {
                    printf("DUPLICATE value %d (count %d)\n", v, seen[v]);
                }
            }
        } else {
            break;
        }
        cogo_yield();
    }
    return COGO_OK;
}

static void *pusher(void *arg)
{
    (void)arg;
    for (int i = 1; i <= 50; i++) {
        cogo_result r = cogo_chan_push(ch, &i);
        if (r != COGO_OK) {
            printf("pusher: push %d rc=%d\n", i, r);
            return NULL;
        }
        atomic_fetch_add(&npush, 1);
    }
    return NULL;
}

int main(void)
{
    cogo_start(4, 0, NULL);
    ch = cogo_chan_create("r2", sizeof(int), 3, COGO_OWN_NONE, NULL, NULL);
    cogo_go(popper, NULL);
    pthread_t t;
    pthread_create(&t, NULL, pusher, NULL);
    pthread_join(t, NULL);
    for (int i = 0; i < 300 && atomic_load(&sum) != 1275; i++) {
        struct timespec ts = {0, 10 * 1000000};
        nanosleep(&ts, NULL);
    }
    printf("npush=%d sum=%ld (want 50 / 1275)\n",
           atomic_load(&npush), atomic_load(&sum));
    cogo_chan_close(ch);
    cogo_scheduler_stop(cogo_default_scheduler());
    return 0;
}
