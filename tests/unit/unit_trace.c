/* unit_trace.c - white-box path verification via COGO_TP probes.
 *
 * Not blind case-writing: each case asserts a specific branch in the
 * library actually ran (probe counter > 0), reading the code's real
 * control flow. Probes are plain counters (cogo/trace.h) - no compiler
 * instrumentation, fcontext-safe by construction. At the end the whole
 * probe table is dumped to unit_trace.log for human review.
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/sync.h"
#include "cogo/trace.h"

#if !COGO_TEST_TRACE
#error "unit_trace reads cogo_tp[] probes: compile test AND library with -DCOGO_TEST_TRACE=1 (scripts/test_unit.sh --trace)"
#endif

#include <stdatomic.h>
#include <stdio.h>

#define IDLE_TIMEOUT_MS 2000

static atomic_int g_flag;
static atomic_long g_ret;

static int t_wait_flag(atomic_int *flag)
{
    int waited = 0;
    while (!atomic_load(flag)) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) return 0;
    }
    return 1;
}

static int t_wait_idle(void)
{
    int waited = 0;
    while (cogo_scheduler_task_count(NULL) != 0) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) return 0;
    }
    return 1;
}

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

static void t_tp_reset(void)
{
    for (int i = 0; i < COGO_TP_MAX; i++) cogo_tp[i] = 0;
}

/* ---- chan paths ---------------------------------------------------- */

static cogo_result t_pop1(void *ctx)
{
    cogo_chan *ch = ctx;
    int v;
    cogo_result r = cogo_chan_pop(ch, &v);
    atomic_store(&g_flag, r == COGO_OK ? 1 : 0);
    atomic_store(&g_ret, (long)r);
    return COGO_OK;
}

static cogo_result t_push2(void *ctx)
{
    cogo_chan *ch = ctx;
    int v = 2;
    cogo_result r = cogo_chan_push(ch, &v);
    atomic_store(&g_flag, r == COGO_OK ? 1 : 0);
    atomic_store(&g_ret, (long)r);
    return COGO_OK;
}

T_TEST(trace_chan_ring_path)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("tp-ring", sizeof(int), 4,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    t_tp_reset();

    /* main buffers two elements -> PUSH_RING twice */
    int v = 1;
    T_CHECK_EQ(cogo_chan_push(ch, &v), COGO_OK);
    v = 2;
    T_CHECK_EQ(cogo_chan_push(ch, &v), COGO_OK);
    T_CHECK_EQ(cogo_tp[TP_CHAN_PUSH_RING], 2);

    /* a coroutine pops one element straight from the ring -> POP_RING */
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    T_REQUIRE_EQ(cogo_go(t_pop1, ch) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK);
    T_CHECK_EQ(cogo_tp[TP_CHAN_POP_RING], 1);

    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

T_TEST(trace_chan_pop_park_delivered)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("tp-park", sizeof(int), 4,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    t_tp_reset();

    /* coroutine parks on the empty ring -> POP_FAST_PARK */
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    T_REQUIRE_EQ(cogo_go(t_pop1, ch) != (cogo_id)0, 1);
    cogo_sleep_us(50000);
    T_CHECK_EQ(cogo_tp[TP_CHAN_POP_FAST_PARK], 1);

    /* main push takes the ring branch and hands the element straight to
     * the parked popper (the popper never re-runs pop_fast) */
    int v = 7;
    T_CHECK_EQ(cogo_chan_push(ch, &v), COGO_OK);
    T_CHECK_EQ(cogo_tp[TP_CHAN_PUSH_RING], 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK);
    T_CHECK_EQ(cogo_tp[TP_CHAN_POP_RING], 0); /* delivered by push, not pop */

    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

T_TEST(trace_chan_push_park_path)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("tp-full", sizeof(int), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    t_tp_reset();

    int v = 1;
    T_CHECK_EQ(cogo_chan_push(ch, &v), COGO_OK); /* fills the ring */
    T_CHECK_EQ(cogo_tp[TP_CHAN_PUSH_RING], 1);

    /* coroutine pushes into the full ring -> parks (PUSH_PARK);
     * a MAIN-thread push here would take the OS path instead */
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    T_REQUIRE_EQ(cogo_go(t_push2, ch) != (cogo_id)0, 1);
    cogo_sleep_us(50000);
    T_CHECK_EQ(cogo_tp[TP_CHAN_PUSH_PARK], 1);

    /* main pop frees the slot; the parked pusher drains into it */
    int out = 0;
    T_CHECK_EQ(cogo_chan_pop(ch, &out), COGO_OK);
    T_CHECK_EQ(cogo_tp[TP_CHAN_POP_RING], 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK);

    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

T_TEST(trace_chan_close_drain_probe)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("tp-drain", sizeof(int), 4,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    t_tp_reset();

    for (int i = 0; i < 3; i++) {
        T_CHECK_EQ(cogo_chan_push(ch, &i), COGO_OK);
    }
    T_CHECK_EQ(cogo_tp[TP_CHAN_PUSH_RING], 3);

    /* close discards the 3 buffered elements (contract, chan.c) */
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_tp[TP_CHAN_CLOSE_DRAIN], 1);
    int out;
    T_CHECK_EQ(cogo_chan_pop(ch, &out), COGO_ECLOSED);
    T_CHECK_EQ(cogo_tp[TP_CHAN_CLOSE_DRAIN], 1); /* no second drain */
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

T_MAIN_BEGIN
T_CASE(trace_chan_ring_path)
T_CASE(trace_chan_pop_park_delivered)
T_CASE(trace_chan_push_park_path)
T_CASE(trace_chan_close_drain_probe)
T_MAIN_END
