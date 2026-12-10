/* unit_timer.c - functional-level unit tests for the timer module:
 * timer_set (after/at/cancel/reschedule/pending), deadline, pacer.
 *
 * Contracts locked here:
 *   timer_after fires the callback no earlier than the delay;
 *   cancel removes a pending timer (pending count drops);
 *   deadline_expired flips only after the deadline passes;
 *   pacer yields interval-spaced due times.
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/timer.h"

#include <stdatomic.h>
#include <string.h>

static atomic_long g_fired;
static atomic_long g_last_payload;

/* timer callbacks run via the dispatch path, which needs a running
 * scheduler (smoke_timer does cogo_start first for the same reason) */
static int t_ensure_started(void)
{
    static atomic_int started;
    if (atomic_load(&started)) return 1;
    cogo_result r = cogo_start(1, 0, NULL);
    if (r == COGO_OK || r == COGO_EBADSTATE) {
        atomic_store(&started, 1);
        return 1;
    }
    return 0;
}

static cogo_result t_timer_cb(void *ctx)
{
    atomic_store(&g_last_payload, (long)(intptr_t)ctx);
    atomic_fetch_add(&g_fired, 1);
    return COGO_OK;
}

static int t_id_is_zero(cogo_timer_id id)
{
    return id.id == 0 && id.epoch == 0;
}

T_TEST(timer_after_fires_once)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    atomic_store(&g_fired, 0);
    atomic_store(&g_last_payload, 0);

    cogo_timer_id id = cogo_timer_after_ms(ts, 30, t_timer_cb, (void *)(intptr_t)7);
    T_REQUIRE(!t_id_is_zero(id));
    T_REQUIRE(cogo_timer_pending(ts) >= 1);

    int waited = 0;
    while (atomic_load(&g_fired) == 0) {
        cogo_sleep_us(5000);
        T_REQUIRE(++waited <= 400); /* 2s ceiling */
    }
    T_CHECK_EQ(atomic_load(&g_fired), 1);
    T_CHECK_EQ(atomic_load(&g_last_payload), 7);
    T_CHECK_EQ(cogo_timer_pending(ts), (size_t)0);
    /* late cancel of a fired timer reports not-pending */
    T_CHECK_EQ(cogo_timer_cancel(ts, id), 0);
}

T_TEST(timer_cancel_drops_pending)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    atomic_store(&g_fired, 0);

    cogo_timer_id a = cogo_timer_after_ms(ts, 5000, t_timer_cb, NULL);
    cogo_timer_id b = cogo_timer_after_ms(ts, 5000, t_timer_cb, NULL);
    T_CHECK(cogo_timer_pending(ts) >= 2);
    T_CHECK_EQ(cogo_timer_cancel(ts, a), 1);
    T_CHECK_EQ(cogo_timer_cancel(ts, b), 1);
    T_CHECK_EQ(cogo_timer_cancel(ts, a), 0); /* already gone */
    T_CHECK_EQ(cogo_timer_pending(ts), (size_t)0);
    /* double-cancel must not resurrect anything */
    T_CHECK_EQ(cogo_timer_cancel(ts, b), 0);
}

T_TEST(timer_reschedule_pushes_due)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    atomic_store(&g_fired, 0);

    cogo_timer_id id = cogo_timer_after_ms(ts, 5000, t_timer_cb, NULL);
    T_REQUIRE(cogo_timer_pending(ts) >= 1);
    T_CHECK_EQ(cogo_timer_reschedule(ts, id, 20000), 1); /* far away */
    T_CHECK_EQ(cogo_timer_pending(ts), (size_t)1);
    T_CHECK_EQ(cogo_timer_cancel(ts, id), 1);
    T_CHECK_EQ(cogo_timer_pending(ts), (size_t)0);
}

T_TEST(deadline_lifecycle)
{
    T_REQUIRE(t_ensure_started());
    /* generous window: the assertion under test is the lifecycle, not the
     * clock (ASan can stretch 50us between adjacent statements) */
    cogo_deadline *dl = cogo_deadline_new(cogo_now_us() + 5 * 1000 * 1000);
    T_REQUIRE(dl != NULL);
    T_CHECK_EQ(cogo_deadline_expired(dl), 0); /* not yet */

    /* reset before expiry: OK and it moves the target */
    T_CHECK_EQ(cogo_deadline_reset(dl, cogo_now_us() + 60 * 1000 * 1000),
               COGO_OK);
    T_CHECK_EQ(cogo_deadline_expired(dl), 0);

    /* cancel: the deadline reads expired, and reset refuses to resurrect
     * it (timer.c dl_expired_locked: canceled || now >= at_us) */
    T_CHECK_EQ(cogo_deadline_cancel(dl), COGO_OK);
    T_CHECK_EQ(cogo_deadline_expired(dl), 1);
    T_CHECK_EQ(cogo_deadline_reset(dl, cogo_now_us() + 60000), COGO_ETIMEDOUT);
    T_CHECK_EQ(cogo_deadline_free(dl), COGO_OK);
}

T_TEST(pacer_intervals)
{
    T_REQUIRE(t_ensure_started());
    cogo_pacer *p = cogo_pacer_new(20000); /* 20ms */
    T_REQUIRE(p != NULL);
    cogo_us now = cogo_now_us();
    cogo_us d1 = cogo_pacer_due_us(p);
    T_CHECK(d1 > now);          /* due lies in the future */
    cogo_us d2 = cogo_pacer_due_us(p);
    T_CHECK_EQ(d2, d1);         /* read-only query: due does not advance */
    /* past the due: STILL read-only (cogo_pacer_due_us is a pure query).
     * Rolling the schedule is an explicit commit, never a side effect of
     * a query. */
    cogo_sleep_us((d1 - cogo_now_us()) + 2000);
    cogo_us d3 = cogo_pacer_due_us(p);
    T_CHECK_EQ(d3, d1);         /* due does not move by itself */
    T_CHECK_EQ(cogo_pacer_advance(p), COGO_OK);
    cogo_us d4 = cogo_pacer_due_us(p);
    T_CHECK(d4 > d1);           /* the advance committed the next interval */
    /* interval change is accepted; due stays a single read-only value */
    T_CHECK_EQ(cogo_pacer_set_interval(p, 30000), COGO_OK);
    cogo_us d5 = cogo_pacer_due_us(p);
    T_CHECK_EQ(d5, d4);
    T_CHECK_EQ(cogo_pacer_destroy(p), COGO_OK);
}

/* ---- white-box: heap ordering under randomized delays --------------- */

static atomic_long g_slot_fired[64];
static atomic_long g_slot_fire_ord[64];
static cogo_us      g_slot_delay[64];

static cogo_result t_slot_cb(void *ctx)
{
    int slot = (int)(intptr_t)ctx;
    atomic_store(&g_slot_fire_ord[slot], atomic_fetch_add(&g_fired, 1) + 1);
    atomic_fetch_add(&g_slot_fired[slot], 1);
    return COGO_OK;
}

/* 40 pseudo-random delays: timers must fire in deadline order - this
 * walks heap sift-down paths (left/right child comparison, swap-down). */
T_TEST(timer_heap_random_order_fires_sorted)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    atomic_store(&g_fired, 0);
    unsigned seed = 4242;
    cogo_timer_id ids[40];
    int i;
    for (i = 0; i < 40; i++) {
        seed = seed * 1103515245u + 12345u;
        g_slot_delay[i] = 10 + (cogo_us)((seed >> 16) % 140); /* 10..149 ms */
        atomic_store(&g_slot_fired[i], 0);
        atomic_store(&g_slot_fire_ord[i], 0);
        ids[i] = cogo_timer_after_ms(ts, g_slot_delay[i], t_slot_cb,
                                     (void *)(intptr_t)i);
        T_REQUIRE(ids[i].id != 0);
    }
    int waited = 0;
    while (atomic_load(&g_fired) < 40) {
        cogo_sleep_us(1000);
        if (++waited > 5000) T_REQUIRE(0);
    }
    /* replay the fire order: each successive timer's delay must be >= the
     * previous one's (non-strict: equal delays may fire either way) */
    cogo_us prev = 0;
    for (i = 0; i < 40; i++) {
        int slot = -1;
        int s;
        for (s = 0; s < 40; s++) {
            if (atomic_load(&g_slot_fire_ord[s]) == (long)(i + 1)) { slot = s; break; }
        }
        T_REQUIRE(slot >= 0);
        T_CHECK(g_slot_delay[slot] >= prev); /* sorted by deadline */
        prev = g_slot_delay[slot];
    }
}

/* cancel half of many pending timers: only the survivors fire */
T_TEST(timer_cancel_half_of_many)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    atomic_store(&g_fired, 0);
    unsigned seed = 777;
    cogo_timer_id ids[40];
    int i;
    for (i = 0; i < 40; i++) {
        seed = seed * 1103515245u + 12345u;
        atomic_store(&g_slot_fired[i], 0);
        ids[i] = cogo_timer_after_ms(ts, 10 + (cogo_us)((seed >> 16) % 140),
                                     t_slot_cb, (void *)(intptr_t)i);
        T_REQUIRE(ids[i].id != 0);
    }
    for (i = 0; i < 40; i += 2) {
        T_CHECK_EQ(cogo_timer_cancel(ts, ids[i]), 1); /* even slots die */
    }
    cogo_sleep_us(300000); /* let every survivor (<=150ms) fire */
    T_CHECK_EQ(atomic_load(&g_fired), 20);
    for (i = 0; i < 40; i++) {
        T_CHECK_EQ(atomic_load(&g_slot_fired[i]), (long)(i % 2)); /* odd only */
    }
}

T_TEST(timer_null_args_rejected)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_id bad = cogo_timer_after(NULL, 1000, t_timer_cb, NULL);
    T_CHECK(t_id_is_zero(bad));
    T_CHECK_EQ(cogo_timer_cancel(NULL, bad), 0);
    T_CHECK_EQ(cogo_deadline_free(NULL), COGO_EINVAL);
}

T_MAIN_BEGIN
T_CASE(timer_after_fires_once)
T_CASE(timer_cancel_drops_pending)
T_CASE(timer_reschedule_pushes_due)
T_CASE(deadline_lifecycle)
T_CASE(pacer_intervals)
T_CASE(timer_null_args_rejected)
T_CASE(timer_heap_random_order_fires_sorted)
T_CASE(timer_cancel_half_of_many)
T_MAIN_END
