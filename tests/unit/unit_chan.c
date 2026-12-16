/* unit_chan.c - functional-level unit tests for chan + spsc (sync.h family).
 *
 * Contracts locked here:
 *   try_push on a full buffer / try_pop on empty  -> COGO_EAGAIN
 *   push/pop after close                          -> COGO_ECLOSED
 *   spsc is single-producer single-consumer lock-free.
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/sync.h"

#include <stdatomic.h>
#include <string.h>

#if defined(_WIN32)
#define OS_THREAD_FN DWORD WINAPI
#define OS_THREAD_RET 0
#else
#define OS_THREAD_FN void *
#define OS_THREAD_RET NULL
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#include <windows.h>
OS_THREAD_FN t_os_popper(void *arg);
static HANDLE s_os_thread;
static int t_thread_create(HANDLE *h, void *ctx)
{
    *h = CreateThread(NULL, 0, t_os_popper, ctx, 0, NULL);
    return *h != NULL;
}
static void t_thread_join(HANDLE *h)
{
    WaitForSingleObject(*h, INFINITE);
    CloseHandle(*h);
}
#else
#include <pthread.h>
OS_THREAD_FN t_os_popper(void *arg);
static pthread_t s_os_thread;
static int t_thread_create(pthread_t *t, void *ctx)
{
    return pthread_create(t, NULL, t_os_popper, ctx) == 0;
}
static void t_thread_join(pthread_t *t) { pthread_join(*t, NULL); }
#endif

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

/* producer pushes 3 ints then closes; main pops and observes EOF */
static cogo_chan *g_ch;

/* producer task: push 3 then close (close DISCARDS buffered leftovers
 * by design - pop after close returns ECLOSED immediately) */
static atomic_int g_producer_done;

static cogo_result t_producer3(void *ctx)
{
    (void)ctx;
    int i;
    for (i = 1; i <= 3; i++) {
        cogo_result r = cogo_chan_push(g_ch, &i);
        if (r != COGO_OK) {
            atomic_store(&g_ret, (long)r);
            return COGO_ERROR;
        }
    }
    atomic_store(&g_ret, (long)cogo_chan_close(g_ch));
    atomic_store(&g_producer_done, 1);
    return COGO_OK;
}

/* buffered chan consumer: main pushes 2, task pops both */
static atomic_long g_sum;

static cogo_result t_consumer2(void *ctx)
{
    cogo_chan *ch = ctx;
    long sum = 0;
    int v, k;
    for (k = 0; k < 2; k++) {
        cogo_result r = cogo_chan_pop(ch, &v);
        if (r != COGO_OK) {
            atomic_store(&g_ret, (long)r);
            return COGO_ERROR;
        }
        sum += v;
    }
    atomic_store(&g_sum, sum);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

/* ---- chan cases ---------------------------------------------------- */

T_TEST(chan_properties)
{
    cogo_chan *ch = cogo_chan_create("unit-ch", sizeof(int), 4, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    T_CHECK_EQ(cogo_chan_capacity(ch), (size_t)4);
    T_CHECK_EQ(cogo_chan_size(ch), (size_t)0);
    T_CHECK_EQ(cogo_chan_is_closed(ch), 0);
    T_CHECK_STREQ(cogo_chan_name(ch), "unit-ch");
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK); /* only closed chans destroy */
}

T_TEST(chan_buffered_try_roundtrip)
{
    cogo_chan *ch = cogo_chan_create("unit-ch2", sizeof(int), 4, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    int i, v;
    for (i = 1; i <= 4; i++) {
        T_CHECK_EQ(cogo_chan_try_push(ch, &i), COGO_OK);
    }
    T_CHECK_EQ(cogo_chan_size(ch), (size_t)4);
    T_CHECK_EQ(cogo_chan_try_push(ch, &i), COGO_EAGAIN); /* full */
    for (i = 1; i <= 4; i++) {
        T_REQUIRE_EQ(cogo_chan_try_pop(ch, &v), COGO_OK);
        T_CHECK_EQ(v, i); /* FIFO */
    }
    T_CHECK_EQ(cogo_chan_try_pop(ch, &v), COGO_EAGAIN); /* empty */
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

T_TEST(chan_producer_closes_then_pop_eof)
{
    T_REQUIRE(t_ensure_started());
    g_ch = cogo_chan_create("unit-ch3", sizeof(int), 8, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(g_ch != NULL);
    atomic_store(&g_ret, 0);
    atomic_store(&g_producer_done, 0);
    T_REQUIRE_EQ(cogo_go(t_producer3, NULL) != (cogo_id)0, 1);

    /* wait for the producer to finish (pushed + closed): after close the
     * buffered leftovers are discarded by design, so pop returns ECLOSED */
    int waited = 0;
    while (!atomic_load(&g_producer_done)) {
        cogo_sleep_us(1000);
        T_REQUIRE(++waited <= IDLE_TIMEOUT_MS);
    }
    int v = -1;
    T_CHECK_EQ(cogo_chan_pop(g_ch, &v), COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_is_closed(g_ch), 1);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK); /* producer closed cleanly */
    T_CHECK_EQ(cogo_chan_destroy(g_ch), COGO_OK);   /* closed chans destroy */
    g_ch = NULL;
}

T_TEST(chan_push_after_close_fails)
{
    cogo_chan *ch = cogo_chan_create("unit-ch4", sizeof(int), 4, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    T_REQUIRE_EQ(cogo_chan_close(ch), COGO_OK);
    /* close is idempotent */
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    int v = 7;
    T_CHECK_EQ(cogo_chan_push(ch, &v), COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_try_push(ch, &v), COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_pop(ch, &v), COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

T_TEST(chan_consumer_in_coroutine)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("unit-ch5", sizeof(int), 2, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    atomic_store(&g_sum, 0);
    atomic_store(&g_ret, 0);
    atomic_store(&g_flag, 0);
    cogo_id id = cogo_go(t_consumer2, ch);
    T_REQUIRE(id != (cogo_id)0);
    int i;
    for (i = 1; i <= 2; i++) {
        int waited = 0;
        cogo_result r;
        while ((r = cogo_chan_push(ch, &i)) == COGO_EAGAIN) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= IDLE_TIMEOUT_MS);
        }
        T_CHECK_EQ(r, COGO_OK);
    }
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_sum), 3); /* 1+2 */
    /* destroy refuses an OPEN chan (EBADSTATE) - a waiter could be parked
     * on it; close first. (Latent FAIL since m14: this case destroyed an
     * open chan; T_CHECK-only failures left failed=0 and exit 0.) */
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* ---- spsc cases ---------------------------------------------------- */

static cogo_result t_spsc_waiter(void *ctx);

T_TEST(spsc_ring_roundtrip)
{
    cogo_spsc *q = cogo_spsc_create(4, sizeof(long));
    T_REQUIRE(q != NULL);
    T_CHECK_EQ(cogo_spsc_capacity(q), (size_t)4);
    T_CHECK_EQ(cogo_spsc_size(q), (size_t)0);

    long v;
    T_CHECK_EQ(cogo_spsc_try_read(q, &v), 0);      /* empty */
    long i;
    for (i = 0; i < 4; i++) {
        T_CHECK_EQ(cogo_spsc_try_write(q, &i), 1);
    }
    T_CHECK_EQ(cogo_spsc_size(q), (size_t)4);
    T_CHECK_EQ(cogo_spsc_try_write(q, &i), 0);     /* full */
    for (i = 0; i < 4; i++) {
        T_REQUIRE_EQ(cogo_spsc_try_read(q, &v), 1);
        T_CHECK_EQ(v, i); /* FIFO */
    }
    T_CHECK_EQ(cogo_spsc_try_read(q, &v), 0);
    T_CHECK_EQ(cogo_spsc_destroy(q), COGO_OK);
}

T_TEST(spsc_notify_wakes_blocked_reader)
{
    T_REQUIRE(t_ensure_started());
    cogo_spsc *q = cogo_spsc_create(2, sizeof(int));
    T_REQUIRE(q != NULL);
    atomic_store(&g_ret, 0);
    atomic_store(&g_sum, 0);
    atomic_store(&g_flag, 0);
    cogo_id id = cogo_go(t_spsc_waiter, q);
    T_REQUIRE(id != (cogo_id)0);
    cogo_sleep_us(50000); /* let the waiter block inside spsc_read */
    /* producer side: write then notify - the parked reader wakes and drains */
    int v = 42;
    T_CHECK_EQ(cogo_spsc_try_write(q, &v), 1);
    cogo_spsc_notify(q);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK);
    T_CHECK_EQ(atomic_load(&g_sum), 42);
    T_CHECK_EQ(cogo_spsc_destroy(q), COGO_OK);
}

static cogo_result t_spsc_waiter(void *ctx)
{
    cogo_spsc *q = ctx;
    int v;
    cogo_result r = cogo_spsc_read(q, &v);
    atomic_store(&g_ret, (long)r);
    atomic_store(&g_sum, r == COGO_OK ? v : -1);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

/* ---- white-box: waiter-queue / rendezvous / close-sweep paths ------- */

T_TEST(chan_create_rejects_bad_args)
{
    int dummy;
    T_CHECK(cogo_chan_create("bad0", 0, 8, COGO_OWN_NONE, NULL, NULL) == NULL);
    T_CHECK(cogo_chan_create("bad1", COGO_CHAN_MAX_ELEM + 1, 8, COGO_OWN_NONE,
                             NULL, NULL) == NULL);
    T_CHECK(cogo_chan_create("bad2", sizeof(dummy), 8, COGO_OWN_SHARE,
                             NULL, NULL) == NULL); /* SHARE requires destroy */
}

/* rendezvous (cap 0): pusher parks, main's pop completes the handoff */
static cogo_result t_push_one(void *ctx)
{
    cogo_chan *ch = ctx;
    int v = 42;
    cogo_result r = cogo_chan_push(ch, &v);
    atomic_store(&g_ret, (long)r);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

static cogo_result t_pop_one(void *ctx)
{
    cogo_chan *ch = ctx;
    int v;
    cogo_result r = cogo_chan_pop(ch, &v);
    atomic_store(&g_ret, (long)r);
    atomic_store(&g_sum, r == COGO_OK ? v : -1);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(chan_rendezvous_both_directions)
{
    T_REQUIRE(t_ensure_started());

    /* A: coroutine pushes first and parks; main pops the parked value */
    cogo_chan *ch = cogo_chan_create("rz-a", sizeof(int), 0, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    atomic_store(&g_ret, 0);
    atomic_store(&g_sum, 0);
    atomic_store(&g_flag, 0);
    T_REQUIRE(cogo_go(t_pop_one, ch) != (cogo_id)0);
    cogo_sleep_us(50000); /* let the popper park on the empty rendezvous */
    int v = 7;
    T_CHECK_EQ(cogo_chan_push(ch, &v), COGO_OK); /* hands off to the parked popper */
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK);
    T_CHECK_EQ(atomic_load(&g_sum), 7);
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);

    /* B: coroutine pops first and parks; main's push is its wake */
    ch = cogo_chan_create("rz-b", sizeof(int), 0, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    atomic_store(&g_ret, 0);
    atomic_store(&g_sum, 0);
    atomic_store(&g_flag, 0);
    T_REQUIRE(cogo_go(t_push_one, ch) != (cogo_id)0);
    cogo_sleep_us(50000); /* let the pusher park */
    T_CHECK_EQ(cogo_chan_pop(ch, &v), COGO_OK); /* takes the parked 42 */
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK);
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* three parked poppers on a rendezvous get values in park order (FIFO) */
static atomic_long g_slots[3];

static cogo_result t_pop_slot(void *ctx)
{
    cogo_chan *ch = ctx;
    static atomic_int next_slot;
    int slot = atomic_fetch_add(&next_slot, 1);
    int v;
    cogo_result r = cogo_chan_pop(ch, &v);
    atomic_store(&g_slots[slot], r == COGO_OK ? v : -1);
    return COGO_OK;
}

T_TEST(chan_multi_waiter_fifo)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("fifo", sizeof(int), 0, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    int i;
    for (i = 0; i < 3; i++) {
        atomic_store(&g_slots[i], -100);
        T_REQUIRE(cogo_go(t_pop_slot, ch) != (cogo_id)0);
    }
    cogo_sleep_us(80000); /* park all three, in go order (single worker) */
    for (i = 0; i < 3; i++) {
        T_CHECK_EQ(cogo_chan_push(ch, &i), COGO_OK);
    }
    T_REQUIRE(t_wait_idle());
    for (i = 0; i < 3; i++) {
        T_CHECK_EQ(atomic_load(&g_slots[i]), (long)i); /* FIFO by park order */
    }
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* twelve parked poppers exceed the close-sweep's initial ref capacity
 * (8): exercises the refs realloc growth path in close */
static atomic_long g_eclosed;

static cogo_result t_pop_until_closed(void *ctx)
{
    cogo_chan *ch = ctx;
    int v;
    cogo_result r = cogo_chan_pop(ch, &v);
    if (r == COGO_ECLOSED) atomic_fetch_add(&g_eclosed, 1);
    else atomic_store(&g_ret, (long)r); /* unexpected: record it */
    return COGO_OK;
}

T_TEST(chan_close_wakes_many_waiters)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("close12", sizeof(int), 0, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    atomic_store(&g_eclosed, 0);
    atomic_store(&g_ret, 0);
    int i;
    for (i = 0; i < 12; i++) {
        T_REQUIRE(cogo_go(t_pop_until_closed, ch) != (cogo_id)0);
    }
    cogo_sleep_us(150000); /* park all twelve (realloc kicks in at >8) */
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_eclosed), 12);
    T_CHECK_EQ(atomic_load(&g_ret), 0); /* nobody got a non-ECLOSED surprise */
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* an OS thread parks inside chan_pop (popq + cv_os): push hands off,
 * close wakes the rest with ECLOSED */
static cogo_chan *s_os_ch;
static atomic_long s_os_rc;

OS_THREAD_FN t_os_popper(void *arg)
{
    (void)arg;
    int v;
    cogo_result r = cogo_chan_pop(s_os_ch, &v);
    if (r == COGO_OK) atomic_store(&s_os_rc, v);
    else atomic_store(&s_os_rc, (long)r);
    return OS_THREAD_RET;
}

T_TEST(chan_os_popper_handoff_and_close)
{
    T_REQUIRE(t_ensure_started());
    s_os_ch = cogo_chan_create("os-pop", sizeof(int), 0, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(s_os_ch != NULL);
    atomic_store(&s_os_rc, -1000);

    /* phase 1: OS popper parks, coroutine pusher's push hands off via popq */
    T_REQUIRE(t_thread_create(&s_os_thread, NULL));
    cogo_sleep_us(80000); /* let the OS thread register on popq */
    int v = 9;
    T_CHECK_EQ(cogo_chan_push(s_os_ch, &v), COGO_OK);
    t_thread_join(&s_os_thread);
    T_CHECK_EQ(atomic_load(&s_os_rc), 9);

    /* phase 2: OS popper parks again, close broadcasts ECLOSED */
    atomic_store(&s_os_rc, -1000);
    T_REQUIRE(t_thread_create(&s_os_thread, NULL));
    cogo_sleep_us(80000);
    T_CHECK_EQ(cogo_chan_close(s_os_ch), COGO_OK);
    t_thread_join(&s_os_thread);
    T_CHECK_EQ(atomic_load(&s_os_rc), (long)COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_destroy(s_os_ch), COGO_OK);
}

/* ---- deadline push/pop (v1: coroutine-only) ------------------------- */

typedef struct dl_arg {
    cogo_chan  *ch;
    cogo_us     dur;          /* _for duration in us                    */
    cogo_result r;            /* what the deadline op returned          */
    long        elapsed_us;   /* wall time the op took                  */
    int         saw_canceled; /* cogo_task_canceled() after the op      */
} dl_arg;

static cogo_result t_dl_push(void *ctx)
{
    dl_arg *a = ctx;
    long v = 7;
    cogo_us t0 = cogo_now_us();
    a->r = cogo_chan_push_for(a->ch, &v, a->dur);
    a->elapsed_us = (long)(cogo_now_us() - t0);
    a->saw_canceled = cogo_task_canceled();
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

static cogo_result t_dl_pop(void *ctx)
{
    dl_arg *a = ctx;
    long v;
    cogo_us t0 = cogo_now_us();
    a->r = cogo_chan_pop_for(a->ch, &v, a->dur);
    a->elapsed_us = (long)(cogo_now_us() - t0);
    a->saw_canceled = cogo_task_canceled();
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

/* [CORO] push_for on a full buffered chan times out on the clock, and a
 * 0-duration wait never parks. */
T_TEST(chan_deadline_push_timeout)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("unit-dl1", sizeof(long), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    long v = 1;
    T_REQUIRE_EQ(cogo_chan_push(ch, &v), COGO_OK); /* fill cap 1 */
    atomic_store(&g_flag, 0);
    dl_arg a = { ch, 50000, 0, 0, 0 };
    T_REQUIRE(cogo_go(t_dl_push, &a) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ(a.r, COGO_ETIMEDOUT);
    T_CHECK(a.elapsed_us >= 48000);      /* waited ~the deadline       */
    T_CHECK(a.elapsed_us <= 2000000);    /* ...and not a spin forever  */
    T_CHECK_EQ(a.saw_canceled, 0);
    T_CHECK_EQ(cogo_chan_size(ch), (size_t)1); /* untouched            */
    /* 0-duration: classified at entry, never parks */
    atomic_store(&g_flag, 0);
    dl_arg a0 = { ch, 0, 0, 0, 0 };
    T_REQUIRE(cogo_go(t_dl_push, &a0) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ(a0.r, COGO_ETIMEDOUT);
    T_CHECK(a0.elapsed_us <= 100000);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* [CORO] pop_for on an empty chan times out on the clock. */
T_TEST(chan_deadline_pop_timeout)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("unit-dl2", sizeof(long), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    atomic_store(&g_flag, 0);
    dl_arg a = { ch, 50000, 0, 0, 0 };
    T_REQUIRE(cogo_go(t_dl_pop, &a) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ(a.r, COGO_ETIMEDOUT);
    T_CHECK(a.elapsed_us >= 48000);
    T_CHECK(a.elapsed_us <= 2000000);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* [CORO] a data grant beats the deadline: push_for(2s) completes OK when
 * a popper arrives at ~30ms. */
T_TEST(chan_deadline_push_granted)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("unit-dl3", sizeof(long), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    long v = 1;
    T_REQUIRE_EQ(cogo_chan_push(ch, &v), COGO_OK); /* full */
    atomic_store(&g_flag, 0);
    dl_arg a = { ch, 2000000, 0, 0, 0 };
    T_REQUIRE(cogo_go(t_dl_push, &a) != (cogo_id)0);
    cogo_sleep_us(30000); /* let the pusher park */
    long out;
    T_REQUIRE_EQ(cogo_chan_pop(ch, &out), COGO_OK); /* free the slot */
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ(a.r, COGO_OK);            /* granted beats the clock    */
    T_CHECK(a.elapsed_us <= 1000000);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* [CORO] a data grant beats the deadline on the pop side too. */
T_TEST(chan_deadline_pop_granted)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("unit-dl4", sizeof(long), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    atomic_store(&g_flag, 0);
    dl_arg a = { ch, 2000000, 0, 0, 0 };
    T_REQUIRE(cogo_go(t_dl_pop, &a) != (cogo_id)0);
    cogo_sleep_us(30000); /* let the popper park */
    long v = 9;
    T_REQUIRE_EQ(cogo_chan_push(ch, &v), COGO_OK);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ(a.r, COGO_OK);
    T_CHECK(a.elapsed_us <= 1000000);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* [CORO] cancel beats the deadline: task_cancel wakes a push_for parked
 * with a 2s deadline; the op returns ECANCELED with the flag visible. */
T_TEST(chan_deadline_push_cancel)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("unit-dl5", sizeof(long), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    long v = 1;
    T_REQUIRE_EQ(cogo_chan_push(ch, &v), COGO_OK); /* full */
    atomic_store(&g_flag, 0);
    dl_arg a = { ch, 2000000, 0, 0, 0 };
    cogo_id id = cogo_go(t_dl_push, &a);
    T_REQUIRE(id != (cogo_id)0);
    cogo_sleep_us(30000); /* let the pusher park */
    T_REQUIRE_EQ(cogo_task_cancel(id), COGO_OK);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ(a.r, COGO_ECANCELED);     /* cancel beats the clock     */
    T_CHECK_EQ(a.saw_canceled, 1);       /* flag visible to the worker */
    T_CHECK(a.elapsed_us <= 1000000);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* [CORO] close beats the deadline: a parked push_for wakes with ECLOSED
 * and keeps its element. */
T_TEST(chan_deadline_push_close)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("unit-dl6", sizeof(long), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    long v = 1;
    T_REQUIRE_EQ(cogo_chan_push(ch, &v), COGO_OK); /* full */
    atomic_store(&g_flag, 0);
    dl_arg a = { ch, 2000000, 0, 0, 0 };
    T_REQUIRE(cogo_go(t_dl_push, &a) != (cogo_id)0);
    cogo_sleep_us(30000); /* let the pusher park */
    T_REQUIRE_EQ(cogo_chan_close(ch), COGO_OK);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ(a.r, COGO_ECLOSED);
    T_CHECK(a.elapsed_us <= 1000000);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* ================= 白盒补充用例（WHITEBOX.md W-18/19/20/21） ================= */

static atomic_int  wb_done;
static atomic_long wb_dl_r;
static atomic_int  wb_grant_done;

/* W-19: push_until/pop_until absolute-deadline variants */
static cogo_result wb_until_pop_empty_task(void *ctx)
{
    dl_arg *a = (dl_arg *)ctx;
    long v = 0;
    long r = (long)cogo_chan_pop_until(a->ch, &v, cogo_now_us() - 1);
    atomic_store(&wb_dl_r, (long)r);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

static cogo_result wb_until_expired_task(void *ctx)
{
    dl_arg *a = (dl_arg *)ctx;
    long v = 1;
    cogo_us past = cogo_now_us() - 1;
    long r1 = (long)cogo_chan_push_until(a->ch, &v, past);   /* already expired */
    long r2 = (long)cogo_chan_pop_until(a->ch, &v, past);
    atomic_store(&wb_dl_r, r1 * 100 + r2);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(wb_chan_until_expired)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("wb-u1", sizeof(long), 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    dl_arg a = { ch, 0, 0, 0, 0 };
    /* push_until(past) on a NON-full chan: deadline checked before park ->
     * ETIMEDOUT immediately (no parking; an OS-thread push on a full chan
     * would block this test - W-19 covers the deadline paths only). */
    atomic_store(&g_flag, 0);
    T_REQUIRE(cogo_go(wb_until_expired_task, &a) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&g_flag));
    /* push_until(past) with buffer room -> immediate OK; pop_until(past)
     * with an item buffered -> immediate OK (deadline gates only the PARK
     * path). The park-path ETIMEDOUT is the second go below (empty chan). */
    T_CHECK_EQ((cogo_result)(atomic_load(&wb_dl_r) / 100), COGO_OK);
    T_CHECK_EQ((cogo_result)(atomic_load(&wb_dl_r) % 100), COGO_OK);
    /* empty chan + expired deadline pop -> ETIMEDOUT immediately */
    atomic_store(&g_flag, 0);
    atomic_store(&wb_dl_r, -1);
    T_REQUIRE(cogo_go(wb_until_pop_empty_task, &a) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_CHECK_EQ((cogo_result)atomic_load(&wb_dl_r), COGO_ETIMEDOUT);
    T_REQUIRE(t_wait_idle());
    T_REQUIRE_EQ(cogo_chan_close(ch), COGO_OK);   /* close-before-destroy */
    T_REQUIRE_EQ(cogo_chan_destroy(ch), COGO_OK);
}

static cogo_chan *wb_grant_ch;
static atomic_int wb_grant_r;

static cogo_result wb_grant_pusher(void *ctx)
{
    (void)ctx;
    cogo_us dl = cogo_now_us() + 300 * 1000;   /* 300ms window */
    long v = 42;
    cogo_result r = cogo_chan_push_until(wb_grant_ch, &v, dl);
    atomic_store(&wb_grant_r, (long)r);
    atomic_store(&wb_grant_done, 1);
    return COGO_OK;
}

T_TEST(wb_chan_until_granted)
{
    T_REQUIRE(t_ensure_started());
    wb_grant_ch = cogo_chan_create("wb-u2", sizeof(long), 0,   /* rendezvous */
                                   COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(wb_grant_ch != NULL);
    atomic_store(&wb_grant_r, -1);
    atomic_store(&wb_grant_done, 0);
    T_REQUIRE(cogo_go(wb_grant_pusher, NULL) != (cogo_id)0);
    cogo_sleep_us(20000);                      /* pusher parked */
    long out = 0;
    T_CHECK_EQ(cogo_chan_pop(wb_grant_ch, &out), COGO_OK);  /* grant beats dl */
    T_CHECK_EQ(out, 42);
    T_REQUIRE(t_wait_flag(&wb_grant_done));
    T_CHECK_EQ((cogo_result)atomic_load(&wb_grant_r), COGO_OK);
    T_REQUIRE(t_wait_idle());                  /* reaped before destroy */
    T_REQUIRE_EQ(cogo_chan_close(wb_grant_ch), COGO_OK);
    T_REQUIRE_EQ(cogo_chan_destroy(wb_grant_ch), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-20: prime capacity ring wrap (7 slots) */
T_TEST(wb_chan_prime_wrap)
{
    T_REQUIRE(t_ensure_started());
    cogo_chan *ch = cogo_chan_create("wb-prime7", sizeof(long), 7,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    for (int cycle = 0; cycle < 3; cycle++) {
        long base = cycle * 100;
        long out = -99;
        for (long i = 0; i < 7; i++) {
            long v = base + i;
            T_CHECK_EQ(cogo_chan_push(ch, &v), COGO_OK);
        }
        T_CHECK_EQ(cogo_chan_size(ch), (size_t)7);
        T_CHECK_EQ(cogo_chan_try_push(ch, (long[]){-1}), COGO_EAGAIN);
        for (long i = 0; i < 7; i++) {
            out = -99;
            T_CHECK_EQ(cogo_chan_pop(ch, &out), COGO_OK);
            T_CHECK_EQ(out, base + i);         /* FIFO across the wrap */
        }
        T_CHECK_EQ(cogo_chan_size(ch), (size_t)0);
        T_CHECK_EQ(cogo_chan_try_pop(ch, &out), COGO_EAGAIN);
    }
    T_REQUIRE_EQ(cogo_chan_close(ch), COGO_OK);
    T_REQUIRE_EQ(cogo_chan_destroy(ch), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-18: OS-thread pusher (symmetric to the existing os_popper case) */
#define WB_OS_N 20
static cogo_chan *wb_os_ch;
static atomic_int wb_os_pushed;

#if defined(_WIN32)
static DWORD WINAPI wb_os_pusher(LPVOID arg)
{
    (void)arg;
    for (long i = 1; i <= WB_OS_N; i++) {
        if (cogo_chan_push(wb_os_ch, &i) == COGO_OK) atomic_fetch_add(&wb_os_pushed, 1);
    }
    return 0;
}
#else
static void *wb_os_pusher(void *arg)
{
    (void)arg;
    for (long i = 1; i <= WB_OS_N; i++) {
        if (cogo_chan_push(wb_os_ch, &i) == COGO_OK) atomic_fetch_add(&wb_os_pushed, 1);
    }
    return NULL;
}
#endif

static cogo_result wb_os_popper_task(void *ctx)
{
    (void)ctx;
    long expect = 1;
    while (expect <= WB_OS_N) {
        long out = 0;
        if (cogo_chan_pop(wb_os_ch, &out) == COGO_OK) {
            if (out != expect) return COGO_ERROR;   /* order broken */
            expect++;
        }
    }
    atomic_store(&wb_done, 1);
    return COGO_OK;
}

T_TEST(wb_chan_os_push)
{
    T_REQUIRE(t_ensure_started());
    wb_os_ch = cogo_chan_create("wb-ospush", sizeof(long), 4,
                                COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(wb_os_ch != NULL);
    atomic_store(&wb_os_pushed, 0);
    atomic_store(&wb_done, 0);
#if defined(_WIN32)
    HANDLE th = CreateThread(NULL, 0, wb_os_pusher, NULL, 0, NULL);
    T_REQUIRE(th != NULL);
#else
    pthread_t th;
    T_REQUIRE(pthread_create(&th, NULL, wb_os_pusher, NULL) == 0);
#endif
    T_REQUIRE(cogo_go(wb_os_popper_task, NULL) != (cogo_id)0);
    int w = 0;
    while (!atomic_load(&wb_done) && w++ < 10000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_done), 1);            /* all 20 in order */
    T_CHECK_EQ(atomic_load(&wb_os_pushed), WB_OS_N);
#if defined(_WIN32)
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
#else
    pthread_join(th, NULL);
#endif
    T_REQUIRE(t_wait_idle());
    T_REQUIRE_EQ(cogo_chan_close(wb_os_ch), COGO_OK);
    T_REQUIRE_EQ(cogo_chan_destroy(wb_os_ch), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-20b/W-21: spsc prime wrap + blocking read + size monotonic */
T_TEST(wb_spsc_prime_wrap)
{
    cogo_spsc *q = cogo_spsc_create(7, sizeof(long));
    T_REQUIRE(q != NULL);
    T_CHECK_EQ(cogo_spsc_capacity(q), (size_t)8);  /* capacity rounds up to pow2 */
    for (int cycle = 0; cycle < 3; cycle++) {
        long base = cycle * 50;
        for (long i = 0; i < 8; i++) {
            long v = base + i;
            T_CHECK_EQ(cogo_spsc_try_write(q, &v), 1);
        }
        T_CHECK_EQ(cogo_spsc_size(q), (size_t)8);
        long v9 = -1;
        T_CHECK_EQ(cogo_spsc_try_write(q, &v9), 0);  /* full */
        for (long i = 0; i < 8; i++) {
            long out = -99;
            T_CHECK_EQ(cogo_spsc_try_read(q, &out), 1);
            T_CHECK_EQ(out, base + i);
        }
        T_CHECK_EQ(cogo_spsc_size(q), (size_t)0);
        long out;
        T_CHECK_EQ(cogo_spsc_try_read(q, &out), 0);  /* empty */
    }
    T_REQUIRE_EQ(cogo_spsc_destroy(q), COGO_OK);
}

static cogo_spsc *wb_spq;
static atomic_int wb_sp_parked;
static atomic_long wb_sp_val;

static cogo_result wb_sp_reader(void *ctx)
{
    (void)ctx;
    long out = 0;
    atomic_store(&wb_sp_parked, 1);
    cogo_result r = cogo_spsc_read(wb_spq, &out);    /* parks until data */
    if (r == COGO_OK) atomic_store(&wb_sp_val, out);
    return r;
}

T_TEST(wb_spsc_blocking_read)
{
    T_REQUIRE(t_ensure_started());
    wb_spq = cogo_spsc_create(4, sizeof(long));
    T_REQUIRE(wb_spq != NULL);
    atomic_store(&wb_sp_parked, 0);
    atomic_store(&wb_sp_val, -1);
    T_REQUIRE(cogo_go(wb_sp_reader, NULL) != (cogo_id)0);
    cogo_sleep_us(20000);                    /* reader parked on empty */
    T_CHECK_EQ(cogo_spsc_size(wb_spq), (size_t)0);
    long v = 777;
    T_CHECK_EQ(cogo_spsc_try_write(wb_spq, &v), 1);
    cogo_spsc_notify(wb_spq);                  /* explicit wake contract (void ret) */
    int w = 0;
    while (atomic_load(&wb_sp_val) == -1 && w++ < 3000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_sp_val), 777);        /* woke with the value */
    T_CHECK_EQ(cogo_spsc_size(wb_spq), (size_t)0);
    T_REQUIRE(t_wait_idle());
    T_REQUIRE_EQ(cogo_spsc_destroy(wb_spq), COGO_OK);
}

/* ================= 白盒补充用例（WHITEBOX.md W-26: chan_drain / ptr 族） ================= */

/* drain contract (sync.h): buffered elems in order; partial drains leave
 * the rest; count 0 when empty; stride < elem_size rejected; an
 * unbuffered channel never has anything buffered. [ANY] - no parking. */
T_TEST(wb_chan_drain_order_partial_stride)
{
    cogo_chan *ch = cogo_chan_create("wb-drain", sizeof(int), 8,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    int v[3] = {11, 22, 33};
    int out[8];
    for (int i = 0; i < 3; i++) {
        T_CHECK_EQ(cogo_chan_push(ch, &v[i]), COGO_OK);
    }
    T_CHECK_EQ(cogo_chan_drain(ch, out, 8, sizeof(int)), 3);
    T_CHECK(out[0] == 11 && out[1] == 22 && out[2] == 33); /* in order */

    for (int i = 0; i < 3; i++) {
        int w = 40 + i;
        T_CHECK_EQ(cogo_chan_push(ch, &w), COGO_OK);
    }
    T_CHECK_EQ(cogo_chan_drain(ch, out, 2, sizeof(int)), 2);   /* partial */
    T_CHECK_EQ(cogo_chan_drain(ch, out + 2, 8, sizeof(int)), 1);
    T_CHECK_EQ(cogo_chan_drain(ch, out, 8, sizeof(int)), 0);   /* empty */
    T_CHECK(cogo_chan_drain(ch, out, 8, 2) < 0); /* stride < elem_size */

    /* unbuffered: capacity 0 -> nothing is ever buffered */
    cogo_chan *u = cogo_chan_create("wb-drain0", sizeof(int), 0,
                                    COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(u != NULL);
    T_CHECK_EQ(cogo_chan_drain(u, out, 8, sizeof(int)), 0);
    T_CHECK_EQ(cogo_chan_close(u), COGO_OK);  /* destroy requires closed */
    T_CHECK_EQ(cogo_chan_destroy(u), COGO_OK);
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* ptr convenience family: "same semantics as cogo_chan_push/pop". */
T_TEST(wb_chan_ptr_roundtrip_closed)
{
    cogo_chan *ch = cogo_chan_create("wb-ptr", sizeof(void *), 4,
                                     COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    void *p = NULL;
    T_CHECK_EQ(cogo_chan_push_ptr(ch, (void *)(intptr_t)0xABCD), COGO_OK);
    T_CHECK_EQ(cogo_chan_pop_ptr(ch, &p), COGO_OK);
    T_CHECK_EQ((intptr_t)p, (intptr_t)0xABCD);
    T_CHECK_EQ(cogo_chan_try_pop_ptr(ch, &p), COGO_EAGAIN); /* empty */
    T_CHECK_EQ(cogo_chan_push_ptr(ch, (void *)(intptr_t)0xBEEF), COGO_OK);
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_push_ptr(ch, NULL), COGO_ECLOSED); /* push to closed */
    /* close drops buffered elements (sync.h: pop on a closed channel
     * returns ECLOSED, "nothing written to out") */
    T_CHECK_EQ(cogo_chan_pop_ptr(ch, &p), COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_try_pop_ptr(ch, &p), COGO_ECLOSED); /* closed+empty */
    T_CHECK_EQ(cogo_chan_pop_ptr(ch, &p), COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* spsc_create value domain (spsc.h): capacity==0 and elem_size==0 both
 * reject with NULL (pb6 probed elem_size only; capacity closed here). */
T_TEST(wb_spsc_create_zero_capacity)
{
    T_CHECK(cogo_spsc_create(0, 8) == NULL);
    T_CHECK(cogo_spsc_create(8, 0) == NULL);
}

/* ---- 全面白盒：chan 结构组合（W-32） -------------------------------- */
static atomic_int wbc_destroyed;

static void wbc_elem_destroy(void *elem, void *ctx)
{
    (void)elem;
    (void)ctx;
    atomic_fetch_add(&wbc_destroyed, 1);
}

/* close with TAKE ownership destroys buffered leftovers via elem_destroy */
T_TEST(wb_chan_elem_destroy_on_close)
{
    atomic_store(&wbc_destroyed, 0);
    cogo_chan *ch = cogo_chan_create(NULL, 8, 4, COGO_OWN_TAKE,
                                     wbc_elem_destroy, NULL);
    T_REQUIRE(ch != NULL); /* name == NULL is legal (W-32 covers both) */
    for (long i = 0; i < 3; i++) {
        T_CHECK_EQ(cogo_chan_push(ch, &i), COGO_OK); /* buffered */
    }
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(atomic_load(&wbc_destroyed), 3); /* 3 buffered destroyed */
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* close is idempotent; the re-entry returns OK on the !open branch */
T_TEST(wb_chan_close_reentry)
{
    cogo_chan *ch = cogo_chan_create(NULL, 8, 0, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(ch != NULL);
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK);
    T_CHECK_EQ(cogo_chan_close(ch), COGO_OK); /* second close: already closed */
    T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK);
}

/* close with more parked pushers than the initial refs capacity (8) must
 * grow the resume-ref table (nrefs == cap_refs branch) and wake them all */
static cogo_chan *wbc_grow_ch;
static atomic_int wbc_grow_closed_r[10];

static cogo_result wbc_grow_pusher(void *ctx)
{
    long idx = (long)(intptr_t)ctx;
    long v = idx;
    cogo_result r = cogo_chan_push(wbc_grow_ch, &v); /* parks: ring full */
    atomic_store(&wbc_grow_closed_r[idx], (int)r);
    return COGO_OK;
}

T_TEST(wb_chan_close_refs_grow)
{
    wbc_grow_ch = cogo_chan_create(NULL, 8, 1, COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(wbc_grow_ch != NULL);
    long v0 = 0;
    T_CHECK_EQ(cogo_chan_push(wbc_grow_ch, &v0), COGO_OK); /* fills the ring */
    cogo_id ids[10];
    for (long i = 0; i < 10; i++) {
        ids[i] = cogo_go(wbc_grow_pusher, (void *)(intptr_t)i);
        T_CHECK(ids[i] != (cogo_id)0);
    }
    t_wait_flag(&wbc_grow_closed_r[0]); /* all 10 parked (or woken) */
    T_CHECK_EQ(cogo_chan_close(wbc_grow_ch), COGO_OK);
    t_wait_idle();
    for (int i = 0; i < 10; i++) {
        T_CHECK_EQ(atomic_load(&wbc_grow_closed_r[i]), COGO_ECLOSED);
    }
    T_CHECK_EQ(cogo_chan_destroy(wbc_grow_ch), COGO_OK);
}

T_MAIN_BEGIN
T_CASE(chan_properties)
T_CASE(chan_buffered_try_roundtrip)
T_CASE(chan_producer_closes_then_pop_eof)
T_CASE(chan_push_after_close_fails)
T_CASE(chan_consumer_in_coroutine)
T_CASE(chan_create_rejects_bad_args)
T_CASE(chan_rendezvous_both_directions)
T_CASE(chan_multi_waiter_fifo)
T_CASE(chan_close_wakes_many_waiters)
T_CASE(chan_os_popper_handoff_and_close)
T_CASE(chan_deadline_push_timeout)
T_CASE(chan_deadline_pop_timeout)
T_CASE(chan_deadline_push_granted)
T_CASE(chan_deadline_pop_granted)
T_CASE(chan_deadline_push_cancel)
T_CASE(chan_deadline_push_close)
T_CASE(spsc_ring_roundtrip)
T_CASE(spsc_notify_wakes_blocked_reader)
    T_CASE(wb_chan_until_expired)
    T_CASE(wb_chan_until_granted)
    T_CASE(wb_chan_prime_wrap)
    T_CASE(wb_chan_os_push)
    T_CASE(wb_spsc_prime_wrap)
    T_CASE(wb_spsc_blocking_read)
    T_CASE(wb_chan_drain_order_partial_stride)
    T_CASE(wb_chan_ptr_roundtrip_closed)
    T_CASE(wb_spsc_create_zero_capacity)
    T_CASE(wb_chan_elem_destroy_on_close)
    T_CASE(wb_chan_close_reentry)
    T_CASE(wb_chan_close_refs_grow)
T_MAIN_END
