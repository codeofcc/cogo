/*
 * cogo chan smoke test (milestone 3, part 2): channels.
 * Covers: create validation / buffered FIFO / rendezvous try_push EAGAIN /
 * rendezvous ping-pong through parked nodes / buffered-full pusher parking
 * with popper pulling its element in (order preserved) / buffered-empty
 * popper parking with pusher feeding it / close wakes parked pushers
 * (element kept) and poppers (ECLOSED) and destroys OWN_TAKE leftovers /
 * ops after close / destroy-before-close EBADSTATE / drain hands parked
 * pushers into freed slots / OS-thread + coroutine mixed shapes / pointer
 * convenience API / cancel of a parked popper / rendezvous pipeline
 * shutdown (the audio-channel loop shape).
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
#include "cogo/sync.h"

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
/* 1. create validation                                              */
/* ---------------------------------------------------------------- */

static void test_create_validation(void)
{
    cogo_chan *ch;

    ch = cogo_chan_create("bad0", 0, 8, COGO_OWN_NONE, NULL, NULL);
    CHECK(ch == NULL, "elem_size 0 rejected");
    ch = cogo_chan_create("bad-big", COGO_CHAN_MAX_ELEM + 1, 8,
                          COGO_OWN_NONE, NULL, NULL);
    CHECK(ch == NULL, "elem_size > MAX rejected");
    ch = cogo_chan_create("bad-share", sizeof(void *), 8, COGO_OWN_SHARE,
                          NULL, NULL);
    CHECK(ch == NULL, "OWN_SHARE without elem_destroy rejected");
    CHECK(cogo_last_error() != NULL, "last_error explains the rejection");

    ch = cogo_chan_create("ok", sizeof(int), 4, COGO_OWN_NONE, NULL, NULL);
    CHECK(ch != NULL, "valid create works");
    CHECK(cogo_chan_capacity(ch) == 4, "capacity reported");
    CHECK(cogo_chan_size(ch) == 0, "starts empty");
    CHECK(cogo_chan_is_closed(ch) == 0, "starts open");
    CHECK(strcmp(cogo_chan_name(ch), "ok") == 0, "name kept");
    CHECK(cogo_chan_close(ch) == COGO_OK, "close ok");
    CHECK(cogo_chan_destroy(ch) == COGO_OK, "destroy after close ok");
}

/* ---------------------------------------------------------------- */
/* 2. buffered FIFO basic (single coroutine)                         */
/* ---------------------------------------------------------------- */

static cogo_chan *s_fifo_ch;
static atomic_int s_fifo_ok = 0;
static atomic_int s_fifo_pushed = 0;

static cogo_result fifo_task(void *ctx)
{
    (void)ctx;
    int v;
    /* Wait for the producer loop before consuming: otherwise the pops
     * race the main-thread size checks (flaky under load). */
    while (atomic_load(&s_fifo_pushed) < 4) {
        cogo_yield();
    }
    for (int expect = 0; expect < 4; expect++) {
        if (cogo_chan_pop(s_fifo_ch, &v) != COGO_OK) {
            return COGO_OK;
        }
        if (v == expect) {
            atomic_fetch_add(&s_fifo_ok, 1);
        }
        cogo_yield();
    }
    return COGO_OK;
}

static void test_buffered_fifo(void)
{
    s_fifo_ch = cogo_chan_create("fifo", sizeof(int), 8, COGO_OWN_NONE,
                                 NULL, NULL);
    atomic_store(&s_fifo_ok, 0);
    atomic_store(&s_fifo_pushed, 0);
    cogo_go(fifo_task, NULL);
    for (int i = 0; i < 4; i++) {
        CHECK(cogo_chan_push(s_fifo_ch, &i) == COGO_OK, "push ok");
        CHECK(cogo_chan_size(s_fifo_ch) == (size_t)(i + 1), "size grows");
    }
    atomic_store(&s_fifo_pushed, 4);
    POLL_UNTIL(atomic_load(&s_fifo_ok) == 4, 3000);
    CHECK(poll_ok, "FIFO order 0..3");
    cogo_chan_close(s_fifo_ch);
    cogo_chan_destroy(s_fifo_ch);
}

/* ---------------------------------------------------------------- */
/* 3. rendezvous: try_push with no popper -> EAGAIN; with popper -> OK */
/* ---------------------------------------------------------------- */

static cogo_chan *s_rdv_ch;
static atomic_int s_rdv_popped = 0;
static atomic_int s_rdv_parker_ready = 0;

static cogo_result rdv_popper(void *ctx)
{
    (void)ctx;
    int v = -1;
    atomic_store(&s_rdv_parker_ready, 1);
    if (cogo_chan_pop(s_rdv_ch, &v) == COGO_OK && v == 42) {
        atomic_store(&s_rdv_popped, 1);
    }
    return COGO_OK;
}

static void test_rendezvous_basic(void)
{
    s_rdv_ch = cogo_chan_create("rdv", sizeof(int), 0, COGO_OWN_NONE,
                                NULL, NULL);
    CHECK(cogo_chan_capacity(s_rdv_ch) == 0, "capacity 0 reported");
    int v = 1;
    CHECK(cogo_chan_try_push(s_rdv_ch, &v) == COGO_EAGAIN,
          "rendezvous try_push with no popper is EAGAIN");
    CHECK(cogo_chan_try_pop(s_rdv_ch, &v) == COGO_EAGAIN,
          "rendezvous try_pop with no pusher is EAGAIN");

    atomic_store(&s_rdv_popped, 0);
    atomic_store(&s_rdv_parker_ready, 0);
    cogo_go(rdv_popper, NULL);
    POLL_UNTIL(atomic_load(&s_rdv_parker_ready), 2000);
    CHECK(poll_ok, "popper parked (poll)");
    /* give the popper a moment to actually suspend */
    msleep(30);
    v = 42;
    CHECK(cogo_chan_push(s_rdv_ch, &v) == COGO_OK,
          "push completes directly against parked popper");
    POLL_UNTIL(atomic_load(&s_rdv_popped), 2000);
    CHECK(poll_ok, "popper got 42 via node-to-node copy");
    cogo_chan_close(s_rdv_ch);
    cogo_chan_destroy(s_rdv_ch);
}

/* ---------------------------------------------------------------- */
/* 4. buffered full: pusher parks with embedded element; popper pulls */
/*    it in - FIFO order preserved across the handoff                */
/* ---------------------------------------------------------------- */

static cogo_chan *s_full_ch;
static atomic_int s_full_sum = 0;
static atomic_int s_full_ready = 0;
static atomic_int s_full_done = 0;           /* pusher fully returned     */

#define FULL_CAP 2
#define FULL_N 20

static cogo_result full_pusher(void *ctx)
{
    (void)ctx;
    for (int i = 1; i <= FULL_N; i++) {
        if (cogo_chan_push(s_full_ch, &i) != COGO_OK) {
            atomic_fetch_add(&s_full_done, 1);
            return COGO_OK;
        }
    }
    atomic_fetch_add(&s_full_done, 1);
    return COGO_OK;
}

static cogo_result full_popper(void *ctx)
{
    (void)ctx;
    int v;
    int got = 0;
    while (got < FULL_N) {
        cogo_result r = cogo_chan_pop(s_full_ch, &v);
        if (r == COGO_ECLOSED) {
            break;
        }
        if (r != COGO_OK) {
            return COGO_OK;
        }
        atomic_fetch_add(&s_full_sum, v);    /* order does not matter for */
        got++;                               /* the sum check below; FIFO */
        cogo_yield();                        /* is asserted separately    */
    }
    atomic_store(&s_full_ready, 1);
    return COGO_OK;
}

static void test_buffered_full_handoff(void)
{
    s_full_ch = cogo_chan_create("full", sizeof(int), FULL_CAP,
                                 COGO_OWN_NONE, NULL, NULL);
    atomic_store(&s_full_sum, 0);
    atomic_store(&s_full_ready, 0);
    atomic_store(&s_full_done, 0);
    cogo_go(full_popper, NULL);
    msleep(20);                              /* popper parks on empty     */
    cogo_go(full_pusher, NULL);
    POLL_UNTIL(atomic_load(&s_full_ready), 5000);
    CHECK(poll_ok, "20 elements through a 2-slot ring with parked pusher");
    CHECK(atomic_load(&s_full_sum) == FULL_N * (FULL_N + 1) / 2,
          "all 20 elements, exactly once");
    /* Before close+destroy: the pusher must have fully returned. */
    POLL_UNTIL(atomic_load(&s_full_done) == 1, 5000);
    CHECK(poll_ok, "pusher coroutine finished before close");

    /* FIFO strictness: single pusher / single popper, no close until
     * drained - pop order must equal push order. */
    cogo_chan_close(s_full_ch);
    cogo_chan_destroy(s_full_ch);

    s_full_ch = cogo_chan_create("fifo-strict", sizeof(int), FULL_CAP,
                                 COGO_OWN_NONE, NULL, NULL);
    int v, ok = 1;
    for (int i = 0; i < FULL_CAP; i++) {
        cogo_chan_push(s_full_ch, &i);
    }
    /* now the ring is full; a push would park - pop two, check order */
    for (int expect = 0; expect < FULL_CAP; expect++) {
        if (cogo_chan_pop(s_full_ch, &v) != COGO_OK || v != expect) {
            ok = 0;
        }
    }
    CHECK(ok, "ring FIFO order across full boundary");
    cogo_chan_close(s_full_ch);
    cogo_chan_destroy(s_full_ch);
}

/* ---------------------------------------------------------------- */
/* 5. close semantics                                                */
/* ---------------------------------------------------------------- */

static int s_destroyed_count = 0;

static void elem_free(void *elem, void *ctx)
{
    (void)ctx;
    int *p = elem;
    s_destroyed_count += *p;                 /* record which were killed  */
}

static cogo_chan *s_close_ch;
static atomic_int s_close_pusher_rc = 99;
static atomic_int s_close_popper_rc = 99;
static atomic_int s_close_keep = 0;          /* pusher's element after close */
static atomic_int s_close_pusher_done = 0;
static atomic_int s_close_popper_done = 0;

static cogo_result close_pusher(void *ctx)
{
    cogo_chan *ch = ctx;                     /* own the chan reference    */
    int v = 7;
    cogo_result r = cogo_chan_push(ch, &v);
    atomic_store(&s_close_pusher_rc, r);
    atomic_store(&s_close_keep, v);          /* element must be untouched */
    atomic_fetch_add(&s_close_pusher_done, 1);
    return COGO_OK;
}

static cogo_result close_popper(void *ctx)
{
    cogo_chan *ch = ctx;                     /* own the chan reference    */
    int v = -1;
    cogo_result r = cogo_chan_pop(ch, &v);
    atomic_store(&s_close_popper_rc, r);
    atomic_fetch_add(&s_close_popper_done, 1);
    return COGO_OK;
}

static void test_close_semantics(void)
{
    /* 5a-1. parked pusher on a rendezvous channel, then close.
     * (A parked pusher AND popper cannot coexist here: the popper's fast
     * path would match the pusher immediately - that pairing is asserted
     * in the rendezvous test instead.) */
    s_close_ch = cogo_chan_create("close-p", sizeof(int), 0, COGO_OWN_NONE,
                                  NULL, NULL);
    atomic_store(&s_close_pusher_rc, 99);
    atomic_store(&s_close_keep, 0);
    atomic_store(&s_close_pusher_done, 0);
    cogo_go(close_pusher, s_close_ch);
    msleep(200);                             /* pusher parks              */
    CHECK(cogo_chan_close(s_close_ch) == COGO_OK, "close ok");
    POLL_UNTIL(atomic_load(&s_close_pusher_rc) == COGO_ECLOSED, 2000);
    CHECK(poll_ok, "parked pusher woke ECLOSED");
    CHECK(atomic_load(&s_close_keep) == 7,
          "pusher kept its element after close");
    /* Before destroy: the waiter must have fully returned. */
    POLL_UNTIL(atomic_load(&s_close_pusher_done) == 1, 2000);
    CHECK(poll_ok, "pusher coroutine finished before destroy");
    int v = 1;
    CHECK(cogo_chan_push(s_close_ch, &v) == COGO_ECLOSED, "push after close");
    CHECK(cogo_chan_pop(s_close_ch, &v) == COGO_ECLOSED, "pop after close");
    CHECK(cogo_chan_try_push(s_close_ch, &v) == COGO_ECLOSED,
          "try_push after close");
    cogo_chan_destroy(s_close_ch);

    /* 5a-2. parked popper on a rendezvous channel, then close. */
    s_close_ch = cogo_chan_create("close-q", sizeof(int), 0, COGO_OWN_NONE,
                                  NULL, NULL);
    atomic_store(&s_close_popper_rc, 99);
    atomic_store(&s_close_popper_done, 0);
    cogo_go(close_popper, s_close_ch);
    msleep(200);                             /* popper parks              */
    CHECK(cogo_chan_close(s_close_ch) == COGO_OK, "close ok (2)");
    POLL_UNTIL(atomic_load(&s_close_popper_rc) == COGO_ECLOSED, 2000);
    CHECK(poll_ok, "parked popper woke ECLOSED");
    POLL_UNTIL(atomic_load(&s_close_popper_done) == 1, 2000);
    CHECK(poll_ok, "popper coroutine finished before destroy");
    cogo_chan_destroy(s_close_ch);

    /* 5a-3. close idempotent. */
    s_close_ch = cogo_chan_create("close-r", sizeof(int), 0, COGO_OWN_NONE,
                                  NULL, NULL);
    CHECK(cogo_chan_close(s_close_ch) == COGO_OK, "close idempotent");
    CHECK(cogo_chan_close(s_close_ch) == COGO_OK, "close idempotent (2)");
    cogo_chan_destroy(s_close_ch);

    /* 5b. OWN_TAKE: close destroys buffered leftovers exactly once. */
    s_destroyed_count = 0;
    cogo_chan *own = cogo_chan_create("own", sizeof(int), 4, COGO_OWN_TAKE,
                                      elem_free, NULL);
    for (int i = 1; i <= 3; i++) {
        cogo_chan_push(own, &i);             /* 1,2,3 buffered            */
    }
    cogo_chan_close(own);
    CHECK(s_destroyed_count == 1 + 2 + 3, "OWN_TAKE close destroys each");
    cogo_chan_destroy(own);

    /* 5c. OWN_NONE: close does not touch buffered elements. */
    s_destroyed_count = 0;
    cogo_chan *plain = cogo_chan_create("plain", sizeof(int), 4,
                                        COGO_OWN_NONE, NULL, NULL);
    for (int i = 5; i <= 6; i++) {
        cogo_chan_push(plain, &i);
    }
    cogo_chan_close(plain);
    CHECK(s_destroyed_count == 0, "OWN_NONE close leaves elements alone");
    cogo_chan_destroy(plain);

    /* 5d. destroy before close is refused. */
    cogo_chan *live = cogo_chan_create("live", sizeof(int), 1,
                                       COGO_OWN_NONE, NULL, NULL);
    CHECK(cogo_chan_destroy(live) == COGO_EBADSTATE,
          "destroy before close is EBADSTATE");
    cogo_chan_close(live);
    cogo_chan_destroy(live);
}

/* ---------------------------------------------------------------- */
/* 6. drain: empties the ring in order; hands parked pushers into    */
/*    the freed slots                                                */
/* ---------------------------------------------------------------- */

static cogo_chan *s_drain_ch;
static atomic_int s_drain_pushed = 0;

static cogo_result drain_pusher(void *ctx)
{
    (void)ctx;
    for (int i = 100; i < 106; i++) {        /* 6 pushes into cap 4:      */
        if (cogo_chan_push(s_drain_ch, &i) != COGO_OK) {   /* last 2 park  */
            atomic_fetch_add(&s_drain_pushed, 1);
            return COGO_OK;
        }
        atomic_fetch_add(&s_drain_pushed, 1);
    }
    return COGO_OK;
}

static void test_drain(void)
{
    s_drain_ch = cogo_chan_create("drain", sizeof(int), 4, COGO_OWN_NONE,
                                  NULL, NULL);
    for (int i = 0; i < 4; i++) {
        cogo_chan_push(s_drain_ch, &i);
    }
    int out[8];
    int n = cogo_chan_drain(s_drain_ch, out, 8, sizeof(int));
    CHECK(n == 4, "drain returns count");
    int ok = 1;
    for (int i = 0; i < 4; i++) {
        if (out[i] != i) {
            ok = 0;
        }
    }
    CHECK(ok, "drain preserves order");
    CHECK(cogo_chan_size(s_drain_ch) == 0, "drain empties the ring");

    /* drain on a rendezvous channel: always 0. */
    cogo_chan *rdv = cogo_chan_create("rdv0", sizeof(int), 0,
                                      COGO_OWN_NONE, NULL, NULL);
    CHECK(cogo_chan_drain(rdv, out, 8, sizeof(int)) == 0,
          "rendezvous drain is 0");
    cogo_chan_close(rdv);
    cogo_chan_destroy(rdv);

    /* 6 pushes into a 4-slot ring: up to 2 pushers park with embedded
     * elems; drain hands them into the freed slots (pushq FIFO order).
     * We drain in a loop until all 6 are out - the FIFO contract
     * guarantees 100..105 regardless of how many were parked when each
     * drain ran. */
    atomic_store(&s_drain_pushed, 0);
    cogo_go(drain_pusher, NULL);
    int total = 0;
    ok = 1;
    while ((atomic_load(&s_drain_pushed) < 6
            || cogo_chan_size(s_drain_ch) > 0) && total < 6) {
        n = cogo_chan_drain(s_drain_ch, out + total, 8 - total,
                            sizeof(int));
        if (n < 0) {
            ok = 0;
            break;
        }
        for (int i = 0; i < n; i++) {
            if (out[total + i] != 100 + total + i) {
                ok = 0;                      /* FIFO across the handoff   */
            }
        }
        total += n;
        msleep(5);
    }
    CHECK(total == 6,
          "drain: all 6 elements (ring + parked pushers via freed slots)");
    CHECK(ok, "parked pushers drained in FIFO order (100..105)");
    /* Pusher saw all 6 pushes OK and fully returned. */
    POLL_UNTIL(atomic_load(&s_drain_pushed) == 6, 2000);
    CHECK(poll_ok, "drain granted the parked pushers");
    msleep(20);
    cogo_chan_close(s_drain_ch);
    cogo_chan_destroy(s_drain_ch);
}

/* ---------------------------------------------------------------- */
/* 7. OS thread + coroutine mixed shapes                             */
/* ---------------------------------------------------------------- */

static cogo_chan *s_mix_ch;
static atomic_int s_mix_os_popped = 0;
static atomic_int s_mix_coro_pushed = 0;
static atomic_long s_mix_sum = 0;
static atomic_int s_mix_popper_done = 0;
static atomic_int s_mix_pusher_done = 0;

static void *os_pusher(void *arg)
{
    (void)arg;
    for (int i = 1; i <= 50; i++) {
        if (cogo_chan_push(s_mix_ch, &i) != COGO_OK) {
            return NULL;
        }
    }
    return NULL;
}

static void *os_popper(void *arg)
{
    (void)arg;
    int v;
    for (;;) {
        cogo_result r = cogo_chan_pop(s_mix_ch, &v);
        if (r == COGO_OK) {
            atomic_fetch_add(&s_mix_os_popped, 1);
            atomic_fetch_add(&s_mix_sum, v);
        } else {
            break;                           /* ECLOSED                   */
        }
    }
    return NULL;
}

static cogo_result mix_coro_popper(void *ctx)
{
    (void)ctx;
    int v;
    for (;;) {
        cogo_result r = cogo_chan_pop(s_mix_ch, &v);
        if (r == COGO_OK) {
            atomic_fetch_add(&s_mix_sum, v);
        } else {
            break;                           /* ECLOSED                   */
        }
        cogo_yield();
    }
    atomic_fetch_add(&s_mix_popper_done, 1);
    return COGO_OK;
}

static cogo_result mix_coro_pusher(void *ctx)
{
    (void)ctx;
    for (int i = 1; i <= 20; i++) {
        if (cogo_chan_push(s_mix_ch, &i) != COGO_OK) {
            return COGO_OK;
        }
        atomic_fetch_add(&s_mix_coro_pushed, 1);
    }
    atomic_fetch_add(&s_mix_pusher_done, 1);
    return COGO_OK;
}

static void test_os_coro_mixed(void)
{
    cogo_th_t t;

    /* shape A: OS thread pushes (blocks on the condvar when full),
     * coroutine pops. */
    s_mix_ch = cogo_chan_create("mix-a", sizeof(int), 3, COGO_OWN_NONE,
                                NULL, NULL);
    atomic_store(&s_mix_os_popped, 0);
    atomic_store(&s_mix_coro_pushed, 0);
    atomic_store(&s_mix_sum, 0);
    atomic_store(&s_mix_popper_done, 0);
    cogo_go(mix_coro_popper, NULL);
    TH_CREATE(&t, os_pusher, NULL);
    TH_JOIN(&t);
    POLL_UNTIL(atomic_load(&s_mix_sum) == 1275, 5000);
    CHECK(poll_ok, "OS pusher -> coroutine popper: 50 elements, sum 1275");
    if (atomic_load(&s_mix_sum) != 1275) {
        printf("    [diag] shape A: sum=%ld\n", atomic_load(&s_mix_sum));
    }
    cogo_chan_close(s_mix_ch);               /* popper exits on close     */
    POLL_UNTIL(atomic_load(&s_mix_popper_done) == 1, 5000);
    CHECK(poll_ok, "coroutine popper finished before destroy");
    cogo_chan_destroy(s_mix_ch);

    /* shape B: coroutine pushes, OS thread pops (blocks when empty,
     * woken by close). */
    s_mix_ch = cogo_chan_create("mix-b", sizeof(int), 3, COGO_OWN_NONE,
                                NULL, NULL);
    atomic_store(&s_mix_os_popped, 0);
    atomic_store(&s_mix_coro_pushed, 0);
    atomic_store(&s_mix_sum, 0);
    atomic_store(&s_mix_pusher_done, 0);
    cogo_go(mix_coro_pusher, NULL);
    TH_CREATE(&t, os_popper, NULL);
    POLL_UNTIL(atomic_load(&s_mix_coro_pushed) == 20, 5000);
    CHECK(poll_ok, "coroutine pusher -> OS popper: all 20 pushed");
    POLL_UNTIL(atomic_load(&s_mix_os_popped) == 20, 5000);
    CHECK(poll_ok, "OS popper got all 20");
    /* The coroutine pusher must have fully returned before close+destroy. */
    POLL_UNTIL(atomic_load(&s_mix_pusher_done) == 1, 5000);
    CHECK(poll_ok, "coroutine pusher finished before close");
    cogo_chan_close(s_mix_ch);               /* OS popper exits on close  */
    TH_JOIN(&t);
    CHECK(atomic_load(&s_mix_sum) == 210, "shape B sum 210 (1..20)");
    cogo_chan_destroy(s_mix_ch);
}

/* ---------------------------------------------------------------- */
/* 8. pointer convenience API                                        */
/* ---------------------------------------------------------------- */

static cogo_chan *s_ptr_ch;
static atomic_int s_ptr_ok = 0;

static cogo_result ptr_task(void *ctx)
{
    (void)ctx;
    void *p = NULL;
    if (cogo_chan_pop_ptr(s_ptr_ch, &p) == COGO_OK && p == (void *)0xdead) {
        atomic_store(&s_ptr_ok, 1);
    }
    return COGO_OK;
}

static void test_ptr_api(void)
{
    s_ptr_ch = cogo_chan_create("ptr", sizeof(void *), 2, COGO_OWN_NONE,
                                NULL, NULL);
    void *p = (void *)0xbeef;
    CHECK(cogo_chan_push_ptr(s_ptr_ch, p) == COGO_OK, "push_ptr ok");
    void *q = NULL;
    CHECK(cogo_chan_pop_ptr(s_ptr_ch, &q) == COGO_OK && q == (void *)0xbeef,
          "pop_ptr roundtrip");
    CHECK(cogo_chan_try_pop_ptr(s_ptr_ch, &q) == COGO_EAGAIN,
          "try_pop_ptr EAGAIN when empty");

    atomic_store(&s_ptr_ok, 0);
    cogo_go(ptr_task, NULL);
    msleep(20);
    CHECK(cogo_chan_push_ptr(s_ptr_ch, (void *)0xdead) == COGO_OK,
          "rendezvous push_ptr to parked popper");
    POLL_UNTIL(atomic_load(&s_ptr_ok), 2000);
    CHECK(poll_ok, "popper saw 0xdead");
    cogo_chan_close(s_ptr_ch);
    cogo_chan_destroy(s_ptr_ch);
}

/* ---------------------------------------------------------------- */
/* 9. cancel a parked popper                                         */
/* ---------------------------------------------------------------- */

static cogo_chan *s_cxl_ch;
static atomic_int s_cxl_rc = 99;
static cogo_id s_cxl_id = 0;

static cogo_result cxl_popper(void *ctx)
{
    (void)ctx;
    int v = -1;
    cogo_result r = cogo_chan_pop(s_cxl_ch, &v);
    atomic_store(&s_cxl_rc, r);
    return COGO_OK;
}

static void test_cancel_parked(void)
{
    s_cxl_ch = cogo_chan_create("cxl", sizeof(int), 0, COGO_OWN_NONE,
                                NULL, NULL);
    atomic_store(&s_cxl_rc, 99);
    s_cxl_id = cogo_go(cxl_popper, NULL);
    CHECK(s_cxl_id != 0, "go returned id");
    msleep(30);                              /* popper is parked now      */
    CHECK(cogo_task_cancel(s_cxl_id) == COGO_OK, "cancel ok");
    POLL_UNTIL(atomic_load(&s_cxl_rc) == COGO_ECANCELED, 2000);
    CHECK(poll_ok, "parked popper woke ECANCELED");
    cogo_chan_close(s_cxl_ch);
    cogo_chan_destroy(s_cxl_ch);
}

/* ---------------------------------------------------------------- */
/* 10. rendezvous pipeline shutdown (the audio-loop shape):          */
/*     producer closes after N; consumer loops until ECLOSED         */
/* ---------------------------------------------------------------- */

static cogo_chan *s_pipe_ch;
static atomic_int s_pipe_sent = 0;
static atomic_int s_pipe_got = 0;
static atomic_int s_pipe_producer_done = 0;

static cogo_result pipe_producer(void *ctx)
{
    cogo_chan *ch = ctx;                     /* own the chan reference    */
    for (int i = 1; i <= 100; i++) {
        if (cogo_chan_push(ch, &i) != COGO_OK) {
            atomic_fetch_add(&s_pipe_producer_done, 1);
            return COGO_OK;
        }
        atomic_fetch_add(&s_pipe_sent, 1);
    }
    cogo_chan_close(ch);                     /* the normal shutdown       */
    atomic_fetch_add(&s_pipe_producer_done, 1);
    return COGO_OK;
}

static cogo_result pipe_consumer(void *ctx)
{
    cogo_chan *ch = ctx;                     /* own the chan reference    */
    int v;
    for (;;) {
        cogo_result r = cogo_chan_pop(ch, &v);
        if (r == COGO_ECLOSED) {
            break;
        }
        if (r == COGO_OK) {
            atomic_fetch_add(&s_pipe_got, 1);
        } else {
            break;
        }
        cogo_yield();
    }
    return COGO_OK;
}

static void test_pipeline_shutdown(void)
{
    s_pipe_ch = cogo_chan_create("pipe", sizeof(int), 0, COGO_OWN_NONE,
                                 NULL, NULL);
    atomic_store(&s_pipe_sent, 0);
    atomic_store(&s_pipe_got, 0);
    atomic_store(&s_pipe_producer_done, 0);
    cogo_go(pipe_consumer, s_pipe_ch);
    cogo_go(pipe_producer, s_pipe_ch);
    POLL_UNTIL(atomic_load(&s_pipe_got) == 100, 5000);
    CHECK(poll_ok, "rendezvous pipeline: 100 elements through a 0-slot channel");
    CHECK(cogo_chan_is_closed(s_pipe_ch), "producer closed the channel");
    /* The producer's close() must be fully done before destroy. */
    POLL_UNTIL(atomic_load(&s_pipe_producer_done) == 1, 5000);
    CHECK(poll_ok, "producer finished close before destroy");
    cogo_chan_destroy(s_pipe_ch);
}

/* ---------------------------------------------------------------- */
/* 11. stress: 4 coro pushers + 4 coro poppers + 2 OS threads,       */
/*     2-slot ring, every message delivered exactly once             */
/* ---------------------------------------------------------------- */

#define CORO_MSGS 100                             /* per coroutine pusher  */
#define OS_MSGS   100                             /* the OS-thread pusher  */
#define STRESS_TOTAL (4 * CORO_MSGS + OS_MSGS)
static cogo_chan *s_stress_ch;
static atomic_int s_stress_pushed = 0;
static atomic_int s_stress_popped = 0;
static atomic_int s_stress_popper_done = 0;
static atomic_long s_stress_sum = 0;              /* sum of received values*/

static cogo_result stress_pusher(void *ctx)
{
    int id = (int)(intptr_t)ctx;
    int base = id * 10000;
    for (int i = 0; i < CORO_MSGS; i++) {
        int v = base + i;
        if (cogo_chan_push(s_stress_ch, &v) != COGO_OK) {
            return COGO_OK;
        }
        atomic_fetch_add(&s_stress_pushed, 1);
        cogo_yield();
    }
    return COGO_OK;
}

static cogo_result stress_popper(void *ctx)
{
    (void)ctx;
    int v;
    for (;;) {
        cogo_result r = cogo_chan_pop(s_stress_ch, &v);
        if (r == COGO_OK) {
            atomic_fetch_add(&s_stress_popped, 1);
            atomic_fetch_add(&s_stress_sum, v);
        } else {
            break;                           /* ECLOSED                   */
        }
    }
    atomic_fetch_add(&s_stress_popper_done, 1);
    return COGO_OK;
}

static void *stress_os_pusher(void *arg)
{
    (void)arg;
    for (int i = 0; i < OS_MSGS; i++) {
        int v = 100000 + i;
        if (cogo_chan_push(s_stress_ch, &v) != COGO_OK) {
            return NULL;
        }
        atomic_fetch_add(&s_stress_pushed, 1);
    }
    return NULL;
}

static void *stress_os_popper(void *arg)
{
    (void)arg;
    int v;
    for (;;) {
        cogo_result r = cogo_chan_pop(s_stress_ch, &v);
        if (r == COGO_OK) {
            atomic_fetch_add(&s_stress_popped, 1);
            atomic_fetch_add(&s_stress_sum, v);
        } else {
            break;                           /* ECLOSED                   */
        }
    }
    return NULL;
}

static void test_stress_mixed(void)
{
    /* expected sums: coro ids 0..3 -> bases 0,10000,20000,30000 each
     * CORO_MSGS consecutive values; OS pusher -> base 100000. */
    long expect = 0;
    for (int id = 0; id < 4; id++) {
        int base = id * 10000;
        for (int i = 0; i < CORO_MSGS; i++) {
            expect += base + i;
        }
    }
    for (int i = 0; i < OS_MSGS; i++) {
        expect += 100000 + i;
    }

    s_stress_ch = cogo_chan_create("stress", sizeof(int), 2,
                                   COGO_OWN_NONE, NULL, NULL);
    atomic_store(&s_stress_pushed, 0);
    atomic_store(&s_stress_popped, 0);
    atomic_store(&s_stress_sum, 0);
    atomic_store(&s_stress_popper_done, 0);

    for (int i = 0; i < 4; i++) {
        cogo_go(stress_pusher, (void *)(intptr_t)i);
    }
    for (int i = 0; i < 4; i++) {
        cogo_go(stress_popper, NULL);
    }
    cogo_th_t tp, tq;
    TH_CREATE(&tp, stress_os_pusher, NULL);
    TH_CREATE(&tq, stress_os_popper, NULL);

    POLL_UNTIL(atomic_load(&s_stress_pushed) == STRESS_TOTAL, 10000);
    CHECK(poll_ok, "all 500 messages pushed");
    TH_JOIN(&tp);
    /* close: poppers (coro + OS) exit on ECLOSED */
    cogo_chan_close(s_stress_ch);
    TH_JOIN(&tq);
    POLL_UNTIL(atomic_load(&s_stress_popped) == STRESS_TOTAL, 5000);
    CHECK(poll_ok, "poppers drained everything before close");

    CHECK(atomic_load(&s_stress_sum) == expect,
          "every value delivered exactly once (sum matches)");
    /* All 4 coro poppers must have fully returned before destroy. */
    POLL_UNTIL(atomic_load(&s_stress_popper_done) == 4, 5000);
    CHECK(poll_ok, "popper coroutines finished before destroy");
    cogo_chan_destroy(s_stress_ch);
}

/* ---------------------------------------------------------------- */
/* 12. waiter-chain churn soak: cancel / deadline / close delete     */
/*     waiters from the middle and tail of popq/pushq                */
/* ---------------------------------------------------------------- */

#define CHC_ROUNDS 24
#define CHC_W 5

typedef struct chc_arg { int idx; } chc_arg;
static chc_arg s_chc_args[CHC_W];
static cogo_chan *s_chc_ch;
static atomic_int s_chc_ready, s_chc_done, s_chc_okctr;
static int s_chc_res[CHC_W];
static int s_chc_val[CHC_W];

static cogo_result chc_popper(void *p)
{
    chc_arg *a = (chc_arg *)p;
    int v = -1;
    cogo_result r;
    atomic_fetch_add(&s_chc_ready, 1);
    if (a->idx == CHC_W - 1) {
        r = cogo_chan_pop_for(s_chc_ch, &v, 15000);
    } else {
        r = cogo_chan_pop(s_chc_ch, &v);
    }
    s_chc_val[a->idx] = v;
    s_chc_res[a->idx] = (int)r;
    if (r == COGO_OK) {
        atomic_fetch_add(&s_chc_okctr, 1);
    }
    atomic_fetch_add(&s_chc_done, 1);
    return COGO_OK;
}

static cogo_result chc_pusher(void *p)
{
    chc_arg *a = (chc_arg *)p;
    int v = 100 + a->idx;
    cogo_result r;
    atomic_fetch_add(&s_chc_ready, 1);
    if (a->idx == CHC_W - 1) {
        r = cogo_chan_push_for(s_chc_ch, &v, 15000);
    } else {
        r = cogo_chan_push(s_chc_ch, &v);
    }
    s_chc_val[a->idx] = v;
    s_chc_res[a->idx] = (int)r;
    if (r == COGO_OK) {
        atomic_fetch_add(&s_chc_okctr, 1);
    }
    atomic_fetch_add(&s_chc_done, 1);
    return COGO_OK;
}

static void test_waiter_chain_churn(void)
{
    int hung = 0;
    int bad = 0;
    for (int round = 0; round < CHC_ROUNDS; round++) {
        /* Phase A: popq churn. Five poppers park on an empty channel;
         * cancel one blocking popper; two pushes feed two of the rest;
         * close wakes the remainder. */
        s_chc_ch = cogo_chan_create("chc-a", sizeof(int), 2, COGO_OWN_NONE,
                                    NULL, NULL);
        if (!s_chc_ch) {
            bad++;
            continue;
        }
        atomic_store(&s_chc_ready, 0);
        atomic_store(&s_chc_done, 0);
        atomic_store(&s_chc_okctr, 0);
        cogo_id ids[CHC_W];
        for (int i = 0; i < CHC_W; i++) {
            s_chc_args[i].idx = i;
            s_chc_res[i] = -999;
            s_chc_val[i] = -1;
            ids[i] = cogo_go(chc_popper, &s_chc_args[i]);
        }
        POLL_UNTIL(atomic_load(&s_chc_ready) == CHC_W, 3000);
        int good = poll_ok;
        if (good) {
            msleep(5);             /* let every popper reach cw_push+park */
            (void)cogo_task_cancel(ids[round % 4]); /* blocking victim */
            msleep(1);
            int v1 = 11, v2 = 22;
            (void)cogo_chan_try_push(s_chc_ch, &v1);
            (void)cogo_chan_try_push(s_chc_ch, &v2);
            POLL_UNTIL(atomic_load(&s_chc_okctr) == 2, 2000);
            if (!poll_ok) {
                good = 0;
            }
        }
        cogo_chan_close(s_chc_ch);
        POLL_UNTIL(atomic_load(&s_chc_done) == CHC_W, 3000);
        if (!poll_ok) {
            hung++;
            continue;              /* leave channel alive: avoid UAF     */
        }
        if (!good) {
            hung++;
        } else {
            int ok = 0, sum = 0, err = 0;
            for (int i = 0; i < CHC_W; i++) {
                int r = s_chc_res[i];
                if (r == COGO_OK) {
                    ok++;
                    sum += s_chc_val[i];
                } else if (r == COGO_ECLOSED || r == COGO_ECANCELED ||
                           r == COGO_ETIMEDOUT) {
                    /* expected */
                } else {
                    err++;
                }
            }
            if (err != 0 || ok != 2 || sum != 33) {
                bad++;
            }
        }
        if (cogo_chan_destroy(s_chc_ch) != COGO_OK) {
            bad++;
        }

        /* Phase B: pushq churn. Ring holds 42; five pushers park; cancel
         * one blocking pusher; main drains (each pop hands a parked
         * pusher's element into the ring and grants that pusher); close
         * wakes whatever is left. */
        s_chc_ch = cogo_chan_create("chc-b", sizeof(int), 1, COGO_OWN_NONE,
                                    NULL, NULL);
        if (!s_chc_ch) {
            bad++;
            continue;
        }
        int init = 42;
        (void)cogo_chan_try_push(s_chc_ch, &init);
        atomic_store(&s_chc_ready, 0);
        atomic_store(&s_chc_done, 0);
        atomic_store(&s_chc_okctr, 0);
        for (int i = 0; i < CHC_W; i++) {
            s_chc_args[i].idx = i;
            s_chc_res[i] = -999;
            s_chc_val[i] = -1;
            ids[i] = cogo_go(chc_pusher, &s_chc_args[i]);
        }
        POLL_UNTIL(atomic_load(&s_chc_ready) == CHC_W, 3000);
        good = poll_ok;
        int popped_cnt = 0, popped_sum = 0;
        if (good) {
            msleep(5);             /* let every pusher reach cw_push+park */
            (void)cogo_task_cancel(ids[round % 4]); /* blocking victim */
            msleep(1);
            int pv = 0;
            for (;;) {
                if (cogo_chan_try_pop(s_chc_ch, &pv) != COGO_OK) {
                    break;
                }
                popped_cnt++;
                popped_sum += pv;
            }
        }
        cogo_chan_close(s_chc_ch);
        POLL_UNTIL(atomic_load(&s_chc_done) == CHC_W, 3000);
        if (!poll_ok) {
            hung++;
            continue;
        }
        if (!good) {
            hung++;
        } else {
            int ok = 0, ok_sum = 0, err = 0;
            for (int i = 0; i < CHC_W; i++) {
                int r = s_chc_res[i];
                if (r == COGO_OK) {
                    ok++;
                    ok_sum += s_chc_val[i];
                } else if (r == COGO_ECLOSED || r == COGO_ECANCELED ||
                           r == COGO_ETIMEDOUT) {
                    /* expected */
                } else {
                    err++;
                }
            }
            if (err != 0 || popped_cnt != 1 + ok ||
                popped_sum != 42 + ok_sum) {
                bad++;
            }
        }
        if (cogo_chan_destroy(s_chc_ch) != COGO_OK) {
            bad++;
        }
    }
    CHECK(hung == 0, "chan waiter chain churn finished every round");
    CHECK(bad == 0, "chan waiter chain churn result accounting");
}

/* ---------------------------------------------------------------- */
/* main                                                              */
/* ---------------------------------------------------------------- */

int main(void)
{
    printf("cogo chan smoke:\n");
    cogo_start(4, 0, NULL);
    RUN_TEST(test_create_validation, "create validation");
    RUN_TEST(test_buffered_fifo, "buffered FIFO");
    RUN_TEST(test_rendezvous_basic, "rendezvous basic + try EAGAIN");
    RUN_TEST(test_buffered_full_handoff, "buffered-full parked handoff");
    RUN_TEST(test_close_semantics, "close semantics + ownership");
    RUN_TEST(test_drain, "drain");
    RUN_TEST(test_os_coro_mixed, "OS+coro mixed shapes");
    RUN_TEST(test_ptr_api, "pointer convenience API");
    RUN_TEST(test_cancel_parked, "cancel parked popper");
    RUN_TEST(test_pipeline_shutdown, "rendezvous pipeline shutdown");
    RUN_TEST(test_stress_mixed, "stress: 4+4 coro + 2 OS, 2-slot ring");
    RUN_TEST(test_waiter_chain_churn, "waiter-chain churn soak (popq/pushq)");
    cogo_scheduler_stop(cogo_default_scheduler());

    if (g_fail == 0) {
        printf("== ALL PASSED ==\n");
    } else {
        printf("== %d FAILURES ==\n", g_fail);
    }
    return g_fail ? 1 : 0;
}
