/* single-worker wg cancel repro (TSan forced 1-worker shape) */
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include "cogo_all.h"
static cogo_waitgroup wg;
static _Atomic int result = 999;
static cogo_id waiter_id;
static cogo_result waiter(void *ctx){ (void)ctx;
    result = cogo_waitgroup_wait(&wg); return COGO_OK; }
static cogo_result driver(void *ctx){ (void)ctx;
    { struct timespec ts = {0, 60*1000*1000}; nanosleep(&ts, 0); }
    cogo_task_cancel(waiter_id);
    return COGO_OK; }
int main(void){
    cogo_scheduler *s = cogo_default_scheduler();
    cogo_result sr = cogo_scheduler_start(s, 1, 1);
    printf("start=%d\n", sr);
    cogo_waitgroup_init(&wg); cogo_waitgroup_add(&wg, 1);
    waiter_id = cogo_go(waiter, NULL);
    cogo_go(driver, NULL);
    for (int i = 0; i < 300 && result == 999; i++) {
        struct timespec ts = {0, 10*1000*1000}; nanosleep(&ts, 0);
    }
    printf("result=%d (ECANCELED=%d OK=%d)\n", result, COGO_ECANCELED, COGO_OK);
    cogo_waitgroup_done(&wg);
    cogo_scheduler_stop(s);
    return result == COGO_ECANCELED ? 0 : 1;}
