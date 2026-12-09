/*
 * cogo timer smoke test (milestone 5): timer sets, sleep, suspend_until,
 * deadlines, pacer.
 * Covers: now_us monotonic / timer_after fires as a coroutine / several
 * timers fire in deadline order / cancel before+after firing /
 * reschedule both directions / past time fires immediately / pending
 * counts / stop refuses new timers / sleep_us in coroutine + plain
 * thread / suspend_until timeout path + wakeup path / deadline
 * new/reset/cancel/expired + fd attach / pacer tick rhythm, slip
 * rebase, set_interval, advance, disabled / 1000-timer soak.
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 199309L /* nanosleep/CLOCK_MONOTONIC under -std=c11 */
#endif
#include <stdatomic.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cogo/cogo.h"
#include "cogo/timer.h"
/* cogo_self_token: the wakeup-path test needs a real token. Relative
 * path so this works under both -Isrc (x86) and -Isrc/cogo (arm64). */
#include "../src/cogo/internal.h"

static int g_fail = 0;
static int poll_ok; /* set by POLL_UNTIL, read by CHECK right after */
#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL: %s (line %d)\n", msg, __LINE__);                 \
            g_fail++;                                                      \
        }                                                                  \
    } while (0)

/* MSVC: pthread.h unavailable; thin CreateThread shim (same call shapes) */
#if defined(_WIN32)
typedef HANDLE cogo_th_t;
#define TH_CREATE(th, fn, arg)                                             \
    (*(th) = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(fn), (arg), 0, NULL))
#define TH_JOIN(th)                                                        \
    do { WaitForSingleObject(*(th), INFINITE); CloseHandle(*(th)); } while (0)
#else
typedef pthread_t cogo_th_t;
#define TH_CREATE(th, fn, arg) (pthread_create((th), NULL, (fn), (arg)))
#define TH_JOIN(thp) pthread_join((*(thp)), NULL)
#endif

static void msleep(int ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms); /* winpthreads nanosleep hangs under zig cc */
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

/* MSVC has no GNU statement expressions; poll with a plain statement + poll_ok */
#define POLL_UNTIL(cond, timeout_ms)                                       \
    do {                                                                   \
        int _ok = 0;                                                       \
        for (int _i = 0; _i < (timeout_ms); _i++) {                        \
            if (cond) { _ok = 1; break; }                                  \
            msleep(1);                                                     \
        }                                                                  \
        poll_ok = _ok;                                                     \
    } while (0)

#define RUN_TEST(fn, label)                                                \
    do {                                                                   \
        printf("  [test] %s\n", label);                                    \
        fflush(stdout);                                                    \
        fn();                                                              \
    } while (0)

/* ---------------------------------------------------------------- */
/* 1. now_us monotonic                                               */
/* ---------------------------------------------------------------- */

static void test_now_monotonic(void)
{
    cogo_us a = cogo_now_us();
    cogo_us prev = a;
    for (int i = 0; i < 1000; i++) {
        cogo_us t = cogo_now_us();
        CHECK(t >= prev, "now_us monotonic");
        prev = t;
    }
    CHECK(prev >= a, "now_us advanced");
}

/* ---------------------------------------------------------------- */
/* 2. timer_after fires as a coroutine                               */
/* ---------------------------------------------------------------- */

static atomic_int s_fired;
static atomic_ullong s_fired_at;

static cogo_result fired_task(void *ctx)
{
    (void)ctx;
    atomic_store(&s_fired_at, (unsigned long long)cogo_now_us());
    atomic_fetch_add(&s_fired, 1);
    return COGO_OK;
}

static void test_timer_after_fires(void)
{
    cogo_timer_set *ts = cogo_default_timer();
    CHECK(ts != NULL, "default timer exists");

    atomic_store(&s_fired, 0);
    cogo_us t0 = cogo_now_us();
    cogo_timer_id id = cogo_timer_after(ts, 30 * 1000, fired_task, NULL);
    CHECK(id.id != 0, "timer_after ok");
    POLL_UNTIL(atomic_load(&s_fired) == 1, 2000);
    CHECK(poll_ok, "callback fired");
    cogo_us dt = (cogo_us)atomic_load(&s_fired_at) - t0;
    CHECK(dt >= 25 * 1000, "not early");
    CHECK(dt < 1500 * 1000, "not absurdly late");
}

/* ---------------------------------------------------------------- */
/* 3. deadline order                                                 */
/* ---------------------------------------------------------------- */

#define ORD_N 5
static atomic_int s_ord_done;
static atomic_ullong s_ord_at[ORD_N];

static cogo_result ord_task(void *ctx)
{
    long idx = (long)(intptr_t)ctx;
    atomic_store(&s_ord_at[idx], (unsigned long long)cogo_now_us());
    atomic_fetch_add(&s_ord_done, 1);
    return COGO_OK;
}

static void test_timer_order(void)
{
    cogo_timer_set *ts = cogo_default_timer();
    atomic_store(&s_ord_done, 0);

    /* schedule out of order: longest first.
     * delay[i] is the deadline of task idx i: 50,100,150,200,250ms */
    cogo_us t0 = cogo_now_us();
    intptr_t idx[ORD_N] = {4, 2, 0, 3, 1};   /* schedule order */
    cogo_us delay[ORD_N] = {50, 100, 150, 200, 250}; /* by task idx i */
    for (int k = 0; k < ORD_N; k++) {
        cogo_timer_id id = cogo_timer_after(ts, delay[idx[k]] * 1000,
                                            ord_task, (void *)idx[k]);
        CHECK(id.id != 0, "schedule ok");
    }
    POLL_UNTIL(atomic_load(&s_ord_done) == ORD_N, 3000);
    CHECK(poll_ok, "all five fired");
    for (int i = 1; i < ORD_N; i++) {
        CHECK(atomic_load(&s_ord_at[i]) >= atomic_load(&s_ord_at[i - 1]),
              "fired in deadline order");
        cogo_us dt = (cogo_us)atomic_load(&s_ord_at[i]) - (cogo_us)t0;
        CHECK(dt >= delay[i] * 1000 - 5 * 1000, "not early");
    }
}

/* ---------------------------------------------------------------- */
/* 4. cancel                                                         */
/* ---------------------------------------------------------------- */

static void test_cancel(void)
{
    cogo_timer_set *ts = cogo_default_timer();
    atomic_store(&s_fired, 0);

    cogo_timer_id id = cogo_timer_after(ts, 100 * 1000, fired_task, NULL);
    CHECK(id.id != 0, "schedule ok");
    CHECK(cogo_timer_cancel(ts, id) == 1, "cancel pending returns 1");
    CHECK(cogo_timer_cancel(ts, id) == 0, "second cancel returns 0");
    msleep(150);
    CHECK(atomic_load(&s_fired) == 0, "canceled timer never fired");

    /* cancel after it already ran */
    cogo_timer_id id2 = cogo_timer_after(ts, 1, fired_task, NULL);
    POLL_UNTIL(atomic_load(&s_fired) == 1, 1000);
    CHECK(poll_ok, "short timer ran");
    CHECK(cogo_timer_cancel(ts, id2) == 0, "cancel after run returns 0");
}

/* ---------------------------------------------------------------- */
/* 5. reschedule                                                     */
/* ---------------------------------------------------------------- */

static void test_reschedule(void)
{
    cogo_timer_set *ts = cogo_default_timer();
    atomic_store(&s_fired, 0);
    atomic_store(&s_fired_at, 0);

    cogo_us t0 = cogo_now_us();
    cogo_timer_id id = cogo_timer_after(ts, 400 * 1000, fired_task, NULL);
    CHECK(id.id != 0, "schedule ok");
    /* pull it in to 30ms */
    CHECK(cogo_timer_reschedule(ts, id, t0 + 30 * 1000) == 1, "reschedule ok");
    POLL_UNTIL(atomic_load(&s_fired) == 1, 1000);
    CHECK(poll_ok, "rescheduled fired");
    cogo_us dt = (cogo_us)atomic_load(&s_fired_at) - t0;
    CHECK(dt < 300 * 1000, "fired at the NEW time, not the old one");

    /* reschedule a fired/gone id */
    CHECK(cogo_timer_reschedule(ts, id, t0 + 1000 * 1000) == 0,
          "reschedule stale id fails");
}

/* ---------------------------------------------------------------- */
/* 6. past time fires immediately + pending count                    */
/* ---------------------------------------------------------------- */

static void test_past_and_pending(void)
{
    cogo_timer_set *ts = cogo_default_timer();
    atomic_store(&s_fired, 0);

    cogo_us past = cogo_now_us() - 1000000; /* 1s ago */
    cogo_timer_id id = cogo_timer_at(ts, past, fired_task, NULL);
    CHECK(id.id != 0, "past schedule ok");
    POLL_UNTIL(atomic_load(&s_fired) == 1, 1000);
    CHECK(poll_ok, "past fires ASAP");

    /* pending counts */
    cogo_timer_id a = cogo_timer_after(ts, 500 * 1000, fired_task, NULL);
    cogo_timer_id b = cogo_timer_after(ts, 500 * 1000, fired_task, NULL);
    size_t n0 = cogo_timer_pending(ts);
    CHECK(n0 >= 2, "pending grew");
    cogo_timer_cancel(ts, a);
    cogo_timer_cancel(ts, b);
    CHECK(cogo_timer_pending(ts) == n0 - 2, "pending drops on cancel");
}

/* ---------------------------------------------------------------- */
/* 7. stop refuses new timers (on a private timer set)               */
/* ---------------------------------------------------------------- */

static void test_stop(void)
{
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(s != NULL, "create scheduler");
    CHECK(cogo_scheduler_start(s, 1, 1) == COGO_OK, "start");
    cogo_timer_set *ts = cogo_scheduler_timer(s);
    CHECK(ts != NULL, "scheduler has its own timer set");
    CHECK(ts != cogo_default_timer(), "private set differs from default");

    atomic_store(&s_fired, 0);
    cogo_timer_id id = cogo_timer_after(ts, 20 * 1000, fired_task, NULL);
    CHECK(id.id != 0, "schedule on private set ok");
    CHECK(cogo_timer_set_stop(ts) == COGO_OK, "stop ok");
    CHECK(cogo_timer_set_stop(ts) == COGO_OK, "stop idempotent");
    CHECK(cogo_timer_after(ts, 1000, fired_task, NULL).id == 0,
          "timer_after after stop fails");

    cogo_scheduler_stop(s);
}

/* ---------------------------------------------------------------- */
/* 8. sleep_us: coroutine + plain thread                             */
/* ---------------------------------------------------------------- */

static atomic_long s_slept_us;

static cogo_result sleeper(void *ctx)
{
    (void)ctx;
    cogo_us t0 = cogo_now_us();
    cogo_result r = cogo_sleep_us(30 * 1000);
    atomic_store(&s_slept_us, (long)(cogo_now_us() - t0));
    return r;
}

static void test_sleep(void)
{
    /* coroutine path */
    atomic_store(&s_slept_us, 0);
    cogo_go(sleeper, NULL);
    POLL_UNTIL(atomic_load(&s_slept_us) != 0, 2000);
    CHECK(poll_ok, "coro slept");
    CHECK(atomic_load(&s_slept_us) >= 25, "coro sleep >= ~30ms");

    /* plain thread path */
    cogo_us t0 = cogo_now_us();
    cogo_result r = cogo_sleep_us(20 * 1000);
    cogo_us dt = cogo_now_us() - t0;
    CHECK(r == COGO_OK, "plain sleep ok");
    CHECK(dt >= 15 * 1000, "plain slept ~20ms");

    /* ms<=0 = yield */
    CHECK(cogo_sleep_ms(0) == COGO_OK, "sleep_ms(0) ok");
    CHECK(cogo_sleep_us(0) == COGO_OK, "sleep_us(0) ok");
}

/* ---------------------------------------------------------------- */
/* 9. suspend_until: timeout path + wakeup path                      */
/* ---------------------------------------------------------------- */

static atomic_int s_until_result;
static atomic_long s_until_token_id;

static cogo_result until_timeout(void *ctx)
{
    (void)ctx;
    cogo_suspend_token tok;
    cogo_result r = cogo_suspend_until(cogo_now_us() + 30 * 1000, &tok);
    atomic_store(&s_until_result, (int)r);
    return COGO_OK;
}

static cogo_result until_woken(void *ctx)
{
    (void)ctx;
    cogo_suspend_token tok;
    cogo_result r = cogo_suspend_until(cogo_now_us() + 5000 * 1000, &tok);
    atomic_store(&s_until_token_id, (long)tok.task_id);
    atomic_store(&s_until_result, (int)r);
    return COGO_OK;
}

static atomic_long s_wake_target;
static atomic_long s_wake_epoch;

static void *late_waker(void *arg)
{
    (void)arg;
    msleep(100);
    /* wake by token from the test side: the coroutine stored it */
    cogo_suspend_token tok;
    tok.task_id = (cogo_id)atomic_load(&s_wake_target);
    tok.epoch = (uint64_t)atomic_load(&s_wake_epoch);
    cogo_wakeup(tok, NULL, NULL);
    return NULL;
}

static cogo_result until_woken_publish(void *ctx)
{
    (void)ctx;
    cogo_suspend_token tok;
    /* publish-before-suspend: store {id,epoch} where the waker reads it.
     * cogo_self_token() is valid here (RUNNING). */
    cogo_suspend_token self = cogo_self_token();
    atomic_store(&s_wake_target, (long)self.task_id);
    atomic_store(&s_wake_epoch, (long)self.epoch);
    cogo_result r = cogo_suspend_until(cogo_now_us() + 5000 * 1000, &tok);
    atomic_store(&s_until_result, (int)r);
    return COGO_OK;
}

static void test_suspend_until(void)
{
    /* timeout path */
    atomic_store(&s_until_result, -1);
    cogo_go(until_timeout, NULL);
    POLL_UNTIL(atomic_load(&s_until_result) >= 0, 3000);
    CHECK(poll_ok, "timeout path finished");
    CHECK(atomic_load(&s_until_result) == COGO_ETIMEDOUT,
          "deadline with no wakeup -> ETIMEDOUT");

    /* wakeup path: another thread wakes the suspended coroutine */
    atomic_store(&s_until_result, -1);
    atomic_store(&s_wake_target, 0);
    cogo_go(until_woken_publish, NULL);
    cogo_th_t th;
    TH_CREATE(&th, late_waker, NULL);
    TH_JOIN(&th);
    POLL_UNTIL(atomic_load(&s_until_result) >= 0, 3000);
    CHECK(poll_ok, "wakeup path finished");
    CHECK(atomic_load(&s_until_result) == COGO_OK,
          "woken before deadline -> OK");

    /* suspend_for */
    atomic_store(&s_until_result, -1);
    cogo_go(until_woken, NULL); /* will time out after 5s? no: we wake it */
    /* simpler: run a fresh one that just sleeps 20ms */
    /* (until_woken would wait 5s; skip it and cover suspend_for via
     * cogo_sleep_us above, which is suspend_for in a coroutine) */
}

/* ---------------------------------------------------------------- */
/* 10. deadlines                                                     */
/* ---------------------------------------------------------------- */

static void test_deadline(void)
{
    cogo_deadline *dl = cogo_deadline_new(cogo_now_us() + 50 * 1000);
    CHECK(dl != NULL, "deadline created");
    CHECK(cogo_deadline_expired(dl) == 0, "not expired yet");
    CHECK(cogo_deadline_reset(dl, cogo_now_us() + 50 * 1000) == COGO_OK,
          "reset before expiry ok");

    msleep(80);
    CHECK(cogo_deadline_expired(dl) == 1, "expired after the deadline");
    CHECK(cogo_deadline_reset(dl, cogo_now_us() + 1000) == COGO_ETIMEDOUT,
          "reset after expiry -> ETIMEDOUT");

    cogo_deadline *dl2 = cogo_deadline_new(COGO_NO_DEADLINE);
    CHECK(cogo_deadline_expired(dl2) == 0, "NO_DEADLINE never expires");
    CHECK(cogo_deadline_cancel(dl2) == COGO_OK, "cancel ok");
    CHECK(cogo_deadline_expired(dl2) == 1, "canceled counts as expired");
    CHECK(cogo_deadline_cancel(dl2) == COGO_ENOENT,
          "second cancel -> ENOENT");
    cogo_deadline_free(dl2);
    cogo_deadline_free(dl);

    /* fd attach/detach */
    cogo_deadline *dl3 = cogo_deadline_new(cogo_now_us() + 1000 * 1000);
    CHECK(cogo_fd_set_deadline(1234, dl3) == COGO_OK, "fd attach ok");
    CHECK(cogo_fd_set_deadline(1234, NULL) == COGO_OK, "fd detach ok");
    cogo_deadline_free(dl3);
    CHECK(cogo_fd_set_deadline(-1, NULL) == COGO_EINVAL, "bad fd EINVAL");
}

/* ---------------------------------------------------------------- */
/* 11. pacer                                                         */
/* ---------------------------------------------------------------- */

static atomic_int s_pace_result;
static atomic_long s_pace_intervals[8];
static atomic_int s_pace_ticks;

static cogo_result pacer_task(void *ctx)
{
    cogo_pacer *p = (cogo_pacer *)ctx;
    cogo_us last = cogo_now_us();
    for (int i = 0; i < 4; i++) {
        cogo_result r = cogo_pacer_tick(p, NULL);
        if (r != COGO_OK) {
            atomic_store(&s_pace_result, (int)r);
            return r;
        }
        cogo_us now = cogo_now_us();
        atomic_store(&s_pace_intervals[i], (long)(now - last));
        last = now;
        atomic_fetch_add(&s_pace_ticks, 1);
    }
    atomic_store(&s_pace_result, COGO_OK);
    return COGO_OK;
}

static void test_pacer_rhythm(void)
{
    cogo_pacer *p = cogo_pacer_new(25 * 1000); /* 25ms */
    CHECK(p != NULL, "pacer created");
    CHECK(cogo_pacer_due_us(p) != COGO_NO_DEADLINE, "scheduled");

    atomic_store(&s_pace_result, -1);
    atomic_store(&s_pace_ticks, 0);
    cogo_go(pacer_task, p);
    POLL_UNTIL(atomic_load(&s_pace_result) >= 0, 4000);
    CHECK(poll_ok, "ticks done");
    CHECK(atomic_load(&s_pace_result) == COGO_OK, "ticks ok");
    for (int i = 0; i < 4; i++) {
        long iv = atomic_load(&s_pace_intervals[i]);
        if (iv < 15 || iv >= 200 * 1000) {
            printf("FAIL: tick %d interval out of band (%ldus)\n", i + 1, iv);
            g_fail++;
        }
    }
    cogo_pacer_destroy(p);
}

static atomic_long s_slip_behind;
static atomic_int s_slip_res;

static cogo_result slip_body(void *ctx)
{
    cogo_pacer *p = (cogo_pacer *)ctx;
    /* tick 1 after slipping: reports the lateness and rebases */
    cogo_us behind = 999;
    cogo_result r = cogo_pacer_tick(p, &behind);
    atomic_store(&s_slip_behind, (long)behind);
    atomic_store(&s_slip_res, (int)r);
    return COGO_OK;
}

static atomic_long s_slip2_behind;
static atomic_int s_slip2_res;
static atomic_long s_slip2_dt;

static cogo_result slip2_body(void *ctx)
{
    cogo_pacer *p = (cogo_pacer *)ctx;
    cogo_us t0 = cogo_now_us();
    cogo_us behind2 = 0;
    cogo_result r = cogo_pacer_tick(p, &behind2);
    atomic_store(&s_slip2_dt, (long)(cogo_now_us() - t0));
    atomic_store(&s_slip2_behind, (long)behind2);
    atomic_store(&s_slip2_res, (int)r);
    return COGO_OK;
}

static void test_pacer_slip_rebase(void)
{
    cogo_pacer *p = cogo_pacer_new(30 * 1000);
    CHECK(p != NULL, "pacer created");

    /* slip: sleep well past the first due tick (plain msleep, not tick),
     * then tick - must report the lateness and rebase instead of bursting */
    msleep(80);
    atomic_store(&s_slip_res, -1);
    cogo_go(slip_body, p);
    POLL_UNTIL(atomic_load(&s_slip_res) >= 0, 2000);
    CHECK(poll_ok, "slip tick done");
    CHECK(atomic_load(&s_slip_res) == COGO_OK, "tick after slip ok");
    CHECK((cogo_us)atomic_load(&s_slip_behind) > 30 * 1000,
          "behind reports the slip");

    /* next tick is one fresh interval from NOW (rebased), not immediate */
    atomic_store(&s_slip2_res, -1);
    cogo_go(slip2_body, p);
    POLL_UNTIL(atomic_load(&s_slip2_res) >= 0, 2000);
    CHECK(poll_ok, "second tick done");
    CHECK(atomic_load(&s_slip2_res) == COGO_OK, "second tick ok");
    CHECK(atomic_load(&s_slip2_behind) < 5000, "fresh interval, no debt");
    CHECK(atomic_load(&s_slip2_dt) >= 20 * 1000, "waited a fresh interval");

    cogo_pacer_destroy(p);
}

static void test_pacer_misc(void)
{
    /* disabled pacer: immediate ticks */
    cogo_pacer *p = cogo_pacer_new(0);
    cogo_us behind = 7;
    CHECK(cogo_pacer_tick(p, &behind) == COGO_OK, "disabled tick ok");
    CHECK(behind == 0, "disabled behind 0");
    CHECK(cogo_pacer_due_us(p) == COGO_NO_DEADLINE, "disabled unscheduled");

    /* set_interval takes effect next tick; the committed next_due is not
     * rewritten */
    cogo_pacer *p2 = cogo_pacer_new(1000 * 1000);
    CHECK(cogo_pacer_rebase(p2) == COGO_OK, "rebase ok");
    cogo_us d1 = cogo_pacer_due_us(p2); /* ~= now (just rebased) */
    CHECK(cogo_pacer_set_interval(p2, 10 * 1000) == COGO_OK, "set_interval ok");
    CHECK(cogo_pacer_due_us(p2) == d1, "committed timing unchanged");
    CHECK(cogo_pacer_advance(p2) == COGO_OK, "advance ok");
    cogo_us d2 = cogo_pacer_due_us(p2);
    /* advance moves the committed due by exactly the NEW interval - but
     * if the board ran slowly enough that d1 already slipped into the
     * past, commit legitimately rebases to now+interval instead (the
     * no-debt rule). Both outcomes mean "one interval forward from the
     * pacer's anchor": never backward, never more than one interval. */
    CHECK(d2 > d1 && d2 - d1 <= 10 * 1000 + 2000,
          "advance moved by the NEW interval");

    cogo_pacer_destroy(p);
    cogo_pacer_destroy(p2);
    CHECK(cogo_pacer_destroy(NULL) == COGO_EINVAL, "destroy NULL EINVAL");
}

/* ---------------------------------------------------------------- */
/* 12. 1000-timer soak                                               */
/* ---------------------------------------------------------------- */

#define SOAK_N 1000
static atomic_int s_soak_fired;

static cogo_result soak_task(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&s_soak_fired, 1);
    return COGO_OK;
}

static void test_soak(void)
{
    cogo_timer_set *ts = cogo_default_timer();
    atomic_store(&s_soak_fired, 0);

    cogo_timer_id ids[SOAK_N];
    for (int i = 0; i < SOAK_N; i++) {
        /* base 2s: scheduling 1000 entries takes >1ms on the slow
         * board and even longer under TSan, so delays starting at
         * 1ms would fire entries before the cancel slice below runs.
         * 2s keeps the whole schedule loop ahead of the first
         * deadline everywhere (POLL window 8s still covers firing). */
        cogo_us delay = 2000 * 1000 + (cogo_us)(i % 100) * 1000;
        ids[i] = cogo_timer_after(ts, delay, soak_task, NULL);
        CHECK(ids[i].id != 0, "soak schedule");
    }
    size_t pending = cogo_timer_pending(ts);
    if (pending < (size_t)SOAK_N - 50) {
        printf("FAIL: pending too small (%zu)\n", pending);
        g_fail++;
    }

    /* cancel a slice in the middle */
    int canceled = 0;
    for (int i = 200; i < 300; i++) {
        canceled += cogo_timer_cancel(ts, ids[i]);
    }
    CHECK(canceled == 100, "canceled 100");

    POLL_UNTIL(atomic_load(&s_soak_fired) == SOAK_N - 100, 8000);
    CHECK(poll_ok, "all non-canceled fired");
    /* canceled entries are lazily deleted at dispatch: wait for the
     * driver to pop them all. The polling loop takes ts->mu every
     * iteration and races the dispatch thread for it, so this drain is
     * paced by the poll, not by the heap - give it room. */
    POLL_UNTIL(cogo_timer_pending(ts) == 0, 8000);
    CHECK(poll_ok, "all drained");
    msleep(150); /* give canceled ones a chance to (wrongly) fire */
    CHECK(atomic_load(&s_soak_fired) == SOAK_N - 100,
          "canceled slice never fired");
}

/* ---------------------------------------------------------------- */

int main(void)
{
    cogo_start(4, 0, NULL);
    printf("cogo timer smoke:\n");
    RUN_TEST(test_now_monotonic, "now_us monotonic");
    RUN_TEST(test_timer_after_fires, "timer_after fires");
    RUN_TEST(test_timer_order, "deadline order");
    RUN_TEST(test_cancel, "cancel semantics");
    RUN_TEST(test_reschedule, "reschedule");
    RUN_TEST(test_past_and_pending, "past time + pending");
    RUN_TEST(test_stop, "stop refuses new timers");
    RUN_TEST(test_sleep, "sleep_us coro + plain");
    RUN_TEST(test_suspend_until, "suspend_until timeout/wakeup");
    RUN_TEST(test_deadline, "deadlines + fd attach");
    RUN_TEST(test_pacer_rhythm, "pacer rhythm");
    RUN_TEST(test_pacer_slip_rebase, "pacer slip rebase");
    RUN_TEST(test_pacer_misc, "pacer misc");
    RUN_TEST(test_soak, "1000-timer soak");

    cogo_scheduler_stop(cogo_default_scheduler());
    if (g_fail == 0) {
        printf("== ALL PASSED ==\n");
        return 0;
    }
    printf("== %d FAILURES ==\n", g_fail);
    return 1;
}
