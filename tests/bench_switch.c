/* bench_switch.c - scheduler-level switch costs (milestone 2).
 *
 * Context-level (asm) numbers live in smoke_context.c. This measures the
 * full scheduler path: queue + lock + condvar + jump.
 *
 *   1. self-yield:    one coroutine yielding to itself via the run queue
 *   2. ping-pong:     two coroutines handing control back and forth
 *   3. suspend/wake:  full park + wakeup from a separate OS thread
 */
#define _POSIX_C_SOURCE 199309L
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#include "cogo/cogo.h"

#define YIELD_ROUNDS 200000
#define PP_ROUNDS    100000
#define SW_ROUNDS    20000

static cogo_us t0, t1;
static atomic_int pp_turn;
static atomic_int sw_rounds;
static cogo_suspend_token sw_tok; /* published before each suspend */
static atomic_int sw_done;

static cogo_result yielder(void *ctx)
{
    (void)ctx;
    t0 = cogo_now_us();
    for (int i = 0; i < YIELD_ROUNDS; i++) {
        cogo_yield();
    }
    t1 = cogo_now_us();
    return COGO_OK;
}

static cogo_result pp_a(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < PP_ROUNDS; i++) {
        atomic_store(&pp_turn, 1);
        cogo_yield();
    }
    return COGO_OK;
}

static cogo_result pp_b(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < PP_ROUNDS; i++) {
        cogo_yield();
        atomic_store(&pp_turn, 2);
    }
    return COGO_OK;
}

static cogo_result sw_task(void *ctx)
{
    (void)ctx;
    while (atomic_load(&sw_rounds) > 0) {
        sw_tok.task_id = cogo_current_task_id();
        sw_tok.epoch = 0;
        cogo_suspend(); /* waker thread resumes us */
        atomic_fetch_sub(&sw_rounds, 1);
    }
    atomic_store(&sw_done, 1);
    return COGO_OK;
}

static void *waker(void *arg)
{
    (void)arg;
    cogo_suspend_token t;
    while (atomic_load(&sw_rounds) > 0) {
        t = sw_tok;
        if (t.task_id != 0) {
            cogo_wakeup(t, NULL, NULL); /* one-shot; retries are cheap */
        }
    }
    return NULL;
}

static double us_to_ns(cogo_us dt, long count)
{
    return (double)dt * 1000.0 / (double)count;
}

int main(void)
{
    cogo_start(2, 0, NULL);
    printf("== cogo scheduler switch benchmark ==\n");

    /* 1. self-yield: ROUNDS yields = ROUNDS queue round-trips */
    cogo_id y = cogo_go(yielder, NULL);
    while (cogo_scheduler_task_count(NULL) != 0) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    printf("  self-yield:   %d yields in %llu us = %.1f ns/yield "
           "(id=%llu)\n", YIELD_ROUNDS, (unsigned long long)(t1 - t0),
           us_to_ns(t1 - t0, YIELD_ROUNDS), (unsigned long long)y);

    /* 2. ping-pong: 2 x PP_ROUNDS switches */
    atomic_store(&pp_turn, 0);
    cogo_us start = cogo_now_us();
    cogo_go(pp_a, NULL);
    cogo_go(pp_b, NULL);
    while (cogo_scheduler_task_count(NULL) != 0) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    cogo_us ppdt = cogo_now_us() - start;
    printf("  ping-pong:    %d switches in %llu us = %.1f ns/switch "
           "(final turn=%d)\n", PP_ROUNDS * 2, (unsigned long long)ppdt,
           us_to_ns(ppdt, PP_ROUNDS * 2), atomic_load(&pp_turn));

    /* 3. suspend/wakeup round trip from another thread */
    atomic_store(&sw_rounds, SW_ROUNDS);
    atomic_store(&sw_done, 0);
    memset(&sw_tok, 0, sizeof sw_tok);
    pthread_t th;
    start = cogo_now_us();
    cogo_go(sw_task, NULL);
    pthread_create(&th, NULL, waker, NULL);
    while (!atomic_load(&sw_done)) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    pthread_join(th, NULL);
    cogo_us swdt = cogo_now_us() - start;
    printf("  suspend/wake: %d round trips in %llu us = %.1f ns/round "
           "(thread waker)\n", SW_ROUNDS, (unsigned long long)swdt,
           us_to_ns(swdt, SW_ROUNDS));

    return 0;
}
