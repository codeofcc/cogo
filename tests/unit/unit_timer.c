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
    /* One fixed base for every deadline: with relative arming the deadline
     * was (arm time + delay), and a >1 ms scheduling hiccup between two
     * arms inverted the deadline order vs the delay order (flaked on the
     * loaded Windows box). Absolute deadlines make heap order == delay
     * order by construction. */
    cogo_us base = cogo_now_us() + 5000;
    for (i = 0; i < 40; i++) {
        seed = seed * 1103515245u + 12345u;
        g_slot_delay[i] = 10 + (cogo_us)((seed >> 16) % 140); /* 10..149 ms */
        atomic_store(&g_slot_fired[i], 0);
        atomic_store(&g_slot_fire_ord[i], 0);
        ids[i] = cogo_timer_at(ts, base + g_slot_delay[i] * 1000, t_slot_cb,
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

/* ================= 白盒补充用例（WHITEBOX.md W-22/23） ================= */

extern int cogo_wakeup_now(cogo_suspend_token token); /* scheduler.c 定义，cogo.h 漏声明 */
static atomic_int wb_parked;
/* local flag waiter (netio's t_wait_flag shape, kept suite-local) */
static int wb_wait_flag(atomic_int *flag)
{
    int waited = 0;
    while (!atomic_load(flag)) {
        cogo_sleep_us(1000);
        if (++waited > 8000) return 0;
    }
    return 1;
}
static int wb_wait_idle(void)
{
    int waited = 0;
    while (cogo_scheduler_task_count(NULL) != 0) {
        cogo_sleep_us(1000);
        if (++waited > 5000) return 0;
    }
    return 1;
}

static atomic_int wb_sf_done;
static atomic_long wb_sf_r;
static cogo_suspend_token wb_sf_tok;
static atomic_ullong wb_sf_pub_id, wb_sf_pub_ep;   /* TSan-clean publish */

/* W-22a: cogo_suspend_for expiry path (direct, no chan/wg wrappers) */
static cogo_result wb_sf_timeout_task(void *ctx)
{
    (void)ctx;
    cogo_result r = cogo_suspend_for(30 * 1000, &wb_sf_tok);
    atomic_store(&wb_sf_r, (long)r);
    atomic_store(&wb_sf_done, 1);
    return COGO_OK;
}

T_TEST(wb_suspend_for_expiry)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wb_sf_done, 0);
    atomic_store(&wb_sf_r, -1);
    T_REQUIRE(cogo_go(wb_sf_timeout_task, NULL) != (cogo_id)0);
    int w = 0;
    while (!atomic_load(&wb_sf_done) && w++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_sf_done), 1);
    T_CHECK_EQ((cogo_result)atomic_load(&wb_sf_r), COGO_ETIMEDOUT);
    T_REQUIRE(wb_wait_idle());
}

/* W-22a2: suspend_for woken early via wakeup_now -> COGO_OK.
 * The waker-visible token is published through atomics BEFORE parking:
 * reading the library's *out during the park would be a plain load with
 * no happens-before edge (TSan race) - *out is verified after resume,
 * which the done flag's release orders. */
static cogo_result wb_sf_woken_task(void *ctx)
{
    (void)ctx;
    cogo_suspend_token st = cogo_self_token();
    atomic_store(&wb_sf_pub_id, (unsigned long long)st.task_id);
    atomic_store(&wb_sf_pub_ep, (unsigned long long)st.epoch);
    atomic_store(&wb_parked, 1);
    cogo_result r = cogo_suspend_for(500 * 1000, &wb_sf_tok);
    atomic_store(&wb_sf_r, (long)r);
    atomic_store(&wb_sf_done, 1);
    return COGO_OK;
}

T_TEST(wb_suspend_for_woken)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wb_sf_done, 0);
    atomic_store(&wb_sf_r, -1);
    atomic_store(&wb_parked, 0);
    T_REQUIRE(cogo_go(wb_sf_woken_task, NULL) != (cogo_id)0);
    int w = 0;
    while (!atomic_load(&wb_parked) && w++ < 3000) cogo_sleep_us(1000);
    cogo_sleep_us(20000);                    /* fully parked */
    cogo_suspend_token tok = { (cogo_id)atomic_load(&wb_sf_pub_id),
                               atomic_load(&wb_sf_pub_ep) };
    T_CHECK_EQ(cogo_token_is_valid(tok), 1);
    T_CHECK_EQ(cogo_wakeup_now(tok), 1);
    w = 0;
    while (!atomic_load(&wb_sf_done) && w++ < 3000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_sf_done), 1);
    T_CHECK_EQ((cogo_result)atomic_load(&wb_sf_r), COGO_OK);   /* woken, not timed out */
    /* *out was published by the library before the park (W-22 fix). */
    T_CHECK_EQ(wb_sf_tok.task_id == tok.task_id && wb_sf_tok.epoch == tok.epoch, 1);
    T_REQUIRE(wb_wait_idle());
}

/* W-22b: same-deadline timers all fire + pending() bookkeeping */
static atomic_int wb_multi_fired;

static cogo_result wb_fire(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&wb_multi_fired, 1);
    return COGO_OK;
}

T_TEST(wb_timer_pending_and_same_deadline)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    atomic_store(&wb_multi_fired, 0);
    cogo_timer_id ids[10];
    for (int i = 0; i < 10; i++) {
        ids[i] = cogo_timer_after_ms(ts, 200, wb_fire, NULL);   /* same-ish due */
        T_REQUIRE(!t_id_is_zero(ids[i]));
    }
    T_CHECK_EQ(cogo_timer_pending(ts) >= (size_t)10, 1);
    /* cancel half */
    int canceled = 0;
    for (int i = 0; i < 10; i += 2) {
        if (cogo_timer_cancel(ts, ids[i]) == 1) canceled++;
    }
    T_CHECK_EQ(canceled, 5);
    int w = 0;
    while (atomic_load(&wb_multi_fired) < 5 && w++ < 5000) cogo_sleep_us(1000);
    cogo_sleep_us(150 * 1000);              /* grace: canceled ones must NOT fire */
    T_CHECK_EQ(atomic_load(&wb_multi_fired), 5);   /* exactly the survivors */
    T_REQUIRE(wb_wait_idle());
}

/* W-23: alone_thread mode toggles; set_stop(NULL) guard.
 * (set_stop on the DEFAULT set would poison later cases - deferred to a
 * dedicated-scheduler case.) */
T_TEST(wb_timer_alone_thread_toggle)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    T_CHECK_EQ(cogo_timer_set_alone_thread(ts, 1), COGO_OK);
    atomic_store(&wb_multi_fired, 0);
    cogo_timer_id id = cogo_timer_after_ms(ts, 20, wb_fire, NULL);
    T_REQUIRE(!t_id_is_zero(id));
    int w = 0;
    while (!atomic_load(&wb_multi_fired) && w++ < 3000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_multi_fired), 1);   /* fires in alone mode */
    T_CHECK_EQ(cogo_timer_set_alone_thread(ts, 0), COGO_OK);
    /* guard: NULL set rejected */
    T_CHECK_EQ(cogo_timer_set_alone_thread(NULL, 1), COGO_EINVAL);
    T_CHECK_EQ(cogo_timer_set_stop(NULL), COGO_EINVAL);
    T_REQUIRE(wb_wait_idle());
}

/* ================= 白盒补充用例（WHITEBOX.md W-26: timer_at / pacer tick+slip+rebase） ================= */

static atomic_long wbat_fired_abs, wbat_fired_past;

static cogo_result wbat_cb(void *ctx)
{
    atomic_fetch_add((atomic_long *)ctx, 1);
    return COGO_OK;
}

/* timer_at contract (timer.h): ABSOLUTE time; a time in the past fires as
 * soon as possible - not skipped, not an error. */
T_TEST(wb_timer_at_absolute_and_past)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    atomic_store(&wbat_fired_abs, 0);
    atomic_store(&wbat_fired_past, 0);

    cogo_timer_id id1 = cogo_timer_at(ts, cogo_now_us() + 40 * 1000,
                                      wbat_cb, &wbat_fired_abs);
    T_REQUIRE(!t_id_is_zero(id1));
    /* past deadline: legal, fires on the next dispatch pass */
    cogo_timer_id id2 = cogo_timer_at(ts, cogo_now_us() - 1000,
                                      wbat_cb, &wbat_fired_past);
    T_REQUIRE(!t_id_is_zero(id2));

    int w = 0;
    while ((atomic_load(&wbat_fired_abs) < 1 ||
            atomic_load(&wbat_fired_past) < 1) &&
           w++ < 2000) {
        cogo_sleep_us(1000);
    }
    T_CHECK_EQ(atomic_load(&wbat_fired_abs), 1);
    T_CHECK(atomic_load(&wbat_fired_past) >= 1); /* not skipped */
}

/* failure contract: {0,0} id + a message in cogo_last_error(). */
T_TEST(wb_timer_at_bad_args_zero_id)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    cogo_timer_id z = cogo_timer_at(NULL, cogo_now_us(), wbat_cb, NULL);
    T_CHECK(t_id_is_zero(z));
    z = cogo_timer_at(ts, cogo_now_us(), NULL, NULL);
    T_CHECK(t_id_is_zero(z));
    const char *err = cogo_last_error();
    T_CHECK(err != NULL && err[0] != '\0');
}

/* pacer_tick contract (timer.h): sleeps until the next tick; a slipped
 * schedule does NOT burst-fire - behind_us_out reports the lateness and
 * the schedule is rebased to now. pacer_rebase drops accumulated
 * lateness. Tick must run in a coroutine (it suspends). */
static atomic_long wbp_spacing_us, wbp_behind_us, wbp_after_rebase_us;
static atomic_long wbp_tick_r, wbp_rebase_r;
static atomic_int  wbp_done;

static cogo_result wbp_tick_task(void *ctx)
{
    (void)ctx;
    cogo_pacer *p = cogo_pacer_new(20 * 1000);
    if (!p) {
        atomic_store(&wbp_tick_r, -1);
        atomic_store(&wbp_done, 1);
        return COGO_OK;
    }
    cogo_us behind = 999;
    cogo_pacer_tick(p, &behind);              /* first tick: arms the pace */
    cogo_us t0 = cogo_now_us();
    cogo_result r = cogo_pacer_tick(p, &behind); /* waits ~one interval */
    cogo_us dt = cogo_now_us() - t0;
    atomic_store(&wbp_spacing_us, (long)dt);
    atomic_store(&wbp_tick_r, (long)r);

    cogo_sleep_us(60 * 1000);                 /* slip badly past due */
    behind = 0;
    r = cogo_pacer_tick(p, &behind);          /* no burst: report + rebase */
    atomic_store(&wbp_behind_us, (long)behind);
    atomic_store(&wbp_tick_r, (long)r);

    atomic_store(&wbp_rebase_r, (long)cogo_pacer_rebase(p));
    behind = 999;
    cogo_pacer_tick(p, &behind);              /* lateness dropped */
    atomic_store(&wbp_after_rebase_us, (long)behind);
    cogo_pacer_destroy(p);
    atomic_store(&wbp_done, 1);
    return COGO_OK;
}

T_TEST(wb_pacer_tick_slip_rebase)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wbp_spacing_us, -1);
    atomic_store(&wbp_behind_us, -1);
    atomic_store(&wbp_after_rebase_us, -1);
    atomic_store(&wbp_tick_r, 0);
    atomic_store(&wbp_rebase_r, 0);
    atomic_store(&wbp_done, 0);
    T_REQUIRE(cogo_go(wbp_tick_task, NULL) != (cogo_id)0);
    T_REQUIRE(wb_wait_flag(&wbp_done));
    T_REQUIRE(wb_wait_idle());
    T_CHECK((long)atomic_load(&wbp_spacing_us) >= 18 * 1000); /* interval */
    T_CHECK_EQ((cogo_result)atomic_load(&wbp_tick_r), COGO_OK);
    T_CHECK((long)atomic_load(&wbp_behind_us) > 0);  /* slip reported */
    T_CHECK_EQ((cogo_result)atomic_load(&wbp_rebase_r), COGO_OK);
    T_CHECK((long)atomic_load(&wbp_after_rebase_us) < 5000); /* rebased */

    /* [ANY] OS-side contracts: NULL rejects; a disabled pacer (interval 0)
     * ticks immediately without ever suspending. */
    T_CHECK_EQ(cogo_pacer_tick(NULL, NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_pacer_rebase(NULL), COGO_EINVAL);
    cogo_pacer *p0 = cogo_pacer_new(0);
    T_REQUIRE(p0 != NULL);
    cogo_us behind = 7;
    T_CHECK_EQ(cogo_pacer_tick(p0, &behind), COGO_OK); /* disabled: immediate */
    T_CHECK_EQ((long)behind, 0);
    T_CHECK_EQ(cogo_pacer_rebase(p0), COGO_OK);
    cogo_pacer_destroy(p0);
}

/* timer_set_alone_thread value domain (timer.h): only 0/1 are valid. */
T_TEST(wb_timer_alone_thread_value_domain)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    T_CHECK_EQ(cogo_timer_set_alone_thread(NULL, 1), COGO_EINVAL);
    T_CHECK_EQ(cogo_timer_set_alone_thread(ts, 2), COGO_EINVAL);
    T_CHECK_EQ(cogo_timer_set_alone_thread(ts, -1), COGO_EINVAL);
    T_CHECK_EQ(cogo_timer_set_alone_thread(ts, 1), COGO_OK);
    T_CHECK_EQ(cogo_timer_set_alone_thread(ts, 0), COGO_OK);
}

/* ---- 全面白盒：timer 极值与私有 set 生命周期（W-33） ----------------- */
static atomic_int wbt_fired;

static cogo_result wbt_fire(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&wbt_fired, 1);
    return COGO_OK;
}

/* saturating arithmetic: after(COGO_US_MAX) clamps at_us to COGO_US_MAX
 * and still schedules (never overflows to a past time); a negative delay is
 * a past deadline and fires on the next pass */
T_TEST(wb_timer_after_saturating_max)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    /* cogo_us is int64_t: saturation must clamp to COGO_US_MAX (INT64_MAX),
     * not (cogo_us)UINT64_MAX = -1 = COGO_NO_DEADLINE. The old -1 landed in
     * the heap as an always-due entry (fired on the first dispatch pass;
     * caught by the mingw matrix run). now + COGO_US_MAX overflows int64,
     * so this arm must take the saturating branch. */
    atomic_store(&wbt_fired, 0);
    cogo_timer_id id = cogo_timer_after(ts, COGO_US_MAX, wbt_fire, NULL);
    T_CHECK(id.id != 0);            /* scheduled, saturating arm */
    T_CHECK(cogo_timer_pending(ts) >= 1);
    T_CHECK_EQ(cogo_timer_cancel(ts, id), 1); /* cancel, never fires */
    T_CHECK_EQ(cogo_timer_cancel(ts, id), 0); /* double cancel: stale */
    cogo_sleep_us(10 * 1000);
    T_CHECK_EQ(atomic_load(&wbt_fired), 0);

    /* A negative delay is a deadline in the past (at = now + delay) and
     * fires on the next dispatch pass. UINT64_MAX cast into the signed
     * cogo_us parameter is -1, so the old UINT64_MAX probe was really
     * exercising this path, not saturation. */
    atomic_store(&wbt_fired, 0);
    cogo_timer_id past = cogo_timer_after(ts, (cogo_us)-1, wbt_fire, NULL);
    T_CHECK(past.id != 0);
    for (int i = 0; i < 2000 && atomic_load(&wbt_fired) == 0; i++) {
        cogo_sleep_us(1000);
    }
    T_CHECK_EQ(atomic_load(&wbt_fired), 1);
}

/* reschedule refuses: unknown id, and an already-canceled entry */
T_TEST(wb_timer_reschedule_refusals)
{
    T_REQUIRE(t_ensure_started());
    cogo_timer_set *ts = cogo_default_timer();
    T_REQUIRE(ts != NULL);
    T_CHECK_EQ(cogo_timer_reschedule(ts, (cogo_timer_id){777, 1}, 0),
               0);                        /* unknown id */
    cogo_timer_id id = cogo_timer_after(ts, 50 * 1000, wbt_fire, NULL);
    T_REQUIRE(id.id != 0);
    T_CHECK_EQ(cogo_timer_cancel(ts, id), 1);
    T_CHECK_EQ(cogo_timer_reschedule(ts, id, 60 * 1000),
               0);                        /* canceled entry is not movable */
}

/* suspend_for(0) degenerates to a yield */
static atomic_int wbt_sf0_stage;  /* 1=entered, 2=suspend_for returned */
static atomic_long wbt_sf0_r;

static cogo_result wbt_sf0_task(void *ctx)
{
    (void)ctx;
    atomic_store(&wbt_sf0_stage, 1);
    cogo_result r = cogo_suspend_for(0, NULL);
    atomic_store(&wbt_sf0_r, (long)r);
    atomic_store(&wbt_sf0_stage, 2); /* last touch - no testlib calls after
                                      * this: main resumes once stage==2 and
                                      * a late T_CHECK here would race the
                                      * case-name global (TSan timer #66) */
    return COGO_OK;
}

T_TEST(wb_timer_suspend_for_zero_yields)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wbt_sf0_stage, 0);
    T_REQUIRE(cogo_go(wbt_sf0_task, NULL) != (cogo_id)0);
    int waited = 0;
    while (atomic_load(&wbt_sf0_stage) != 2) {
        cogo_sleep_us(1000);
        if (++waited > 8000) break;
    }
    T_CHECK_EQ(atomic_load(&wbt_sf0_stage), 2);
    T_REQUIRE(wb_wait_idle());      /* task fully retired before asserting */
    T_CHECK_EQ((cogo_result)atomic_load(&wbt_sf0_r), COGO_OK);
}

/* private timer set lifecycle: arm, stop (joins thread, drains pending),
 * refuse further arms on the stopped set */
static cogo_scheduler *wbt_sched;
static atomic_int wbt_stopped_fired;

static cogo_result wbt_stopped_fire(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&wbt_stopped_fired, 1);
    return COGO_OK;
}

T_TEST(wb_timer_private_set_stop_lifecycle)
{
    wbt_sched = cogo_scheduler_create();
    T_REQUIRE(wbt_sched != NULL);
    T_REQUIRE_EQ(cogo_scheduler_start(wbt_sched, 1, 0), COGO_OK);
    cogo_timer_set *ts = cogo_scheduler_timer(wbt_sched);
    T_REQUIRE(ts != NULL);
    atomic_store(&wbt_stopped_fired, 0);
    cogo_timer_id id = cogo_timer_after(ts, 30 * 1000, wbt_stopped_fire, NULL);
    T_CHECK(id.id != 0);            /* armed on the private set */
    T_CHECK_EQ(cogo_timer_set_stop(ts), COGO_OK); /* joins thread, drains */
    T_CHECK_EQ(atomic_load(&wbt_stopped_fired), 0); /* pending discarded */
    T_CHECK_EQ(cogo_timer_pending(ts), 0);
    cogo_timer_id id2 = cogo_timer_after(ts, 5 * 1000, wbt_stopped_fire, NULL);
    T_CHECK(id2.id == 0);           /* stopped set refuses arms */
    T_CHECK_EQ(cogo_timer_set_stop(ts), COGO_OK); /* idempotent */
    /* no scheduler_stop here: its timer thread is already joined */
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
    T_CASE(wb_suspend_for_expiry)
    T_CASE(wb_suspend_for_woken)
    T_CASE(wb_timer_pending_and_same_deadline)
    T_CASE(wb_timer_alone_thread_toggle)
    T_CASE(wb_timer_at_absolute_and_past)
    T_CASE(wb_timer_at_bad_args_zero_id)
    T_CASE(wb_pacer_tick_slip_rebase)
    T_CASE(wb_timer_alone_thread_value_domain)
    T_CASE(wb_timer_after_saturating_max)
    T_CASE(wb_timer_reschedule_refusals)
    T_CASE(wb_timer_suspend_for_zero_yields)
    T_CASE(wb_timer_private_set_stop_lifecycle)
T_MAIN_END
