/*
 * cogo spsc smoke test (milestone 4): lock-free SPSC ring.
 * Covers: create validation / try fast path FIFO + full/empty / wrap across
 * the power-of-two boundary / large-volume 1P1C OS-thread soak (sequence
 * check) / coroutine consumer parks on empty and is woken by notify /
 * pre-suspend registration window (bursty producer) / coroutine producer
 * with try_write + yield backpressure / odd elem_size / notify without a
 * waiter / destroy refuses while a waiter is parked.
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
    CHECK(cogo_spsc_create(0, 8) == NULL, "capacity 0 rejected");
    CHECK(cogo_spsc_create(4, 0) == NULL, "elem_size 0 rejected");

    cogo_spsc *q = cogo_spsc_create(5, 8); /* rounds up to 8 */
    CHECK(q != NULL, "create ok");
    CHECK(cogo_spsc_capacity(q) == 8, "capacity rounded up to pow2");
    CHECK(cogo_spsc_size(q) == 0, "fresh queue empty");
    CHECK(cogo_spsc_destroy(q) == COGO_OK, "destroy ok");
    CHECK(cogo_spsc_destroy(NULL) == COGO_EINVAL, "destroy NULL EINVAL");
}

/* ---------------------------------------------------------------- */
/* 2. try fast path: FIFO, full, empty                               */
/* ---------------------------------------------------------------- */

static void test_try_fast_path(void)
{
    enum { CAP = 4 };
    cogo_spsc *q = cogo_spsc_create(CAP, sizeof(int));
    CHECK(q != NULL, "create ok");

    int v;
    CHECK(cogo_spsc_try_read(q, &v) == 0, "empty read fails");

    for (int i = 0; i < CAP; i++) {
        CHECK(cogo_spsc_try_write(q, &i) == 1, "write into space");
    }
    CHECK(cogo_spsc_try_write(q, &v) == 0, "full write refused");
    CHECK(cogo_spsc_size(q) == (size_t)CAP, "size == capacity");

    for (int i = 0; i < CAP; i++) {
        CHECK(cogo_spsc_try_read(q, &v) == 1, "read filled");
        CHECK(v == i, "FIFO order");
    }
    CHECK(cogo_spsc_try_read(q, &v) == 0, "drained read fails");
    CHECK(cogo_spsc_size(q) == 0, "empty again");

    cogo_spsc_destroy(q);
}

/* ---------------------------------------------------------------- */
/* 3. wrap across the pow2 boundary                                  */
/* ---------------------------------------------------------------- */

static void test_wrap(void)
{
    enum { CAP = 4, ROUNDS = 1000 };
    cogo_spsc *q = cogo_spsc_create(CAP, sizeof(uint64_t));
    CHECK(q != NULL, "create ok");

    /* Keep the ring near-full while head/tail crawl past 2^k boundaries. */
    uint64_t out, seq = 0;
    for (int i = 0; i < ROUNDS; i++) {
        for (int w = 0; w < 3; w++) {
            CHECK(cogo_spsc_try_write(q, &seq) == 1, "wrap write");
            seq++;
        }
        for (int r = 0; r < 3; r++) {
            CHECK(cogo_spsc_try_read(q, &out) == 1, "wrap read");
            CHECK(out == seq - 3 + (uint64_t)r, "wrap FIFO seq");
        }
    }
    cogo_spsc_destroy(q);
}

/* ---------------------------------------------------------------- */
/* 4. large-volume 1P1C soak (OS threads, sequence check)            */
/* ---------------------------------------------------------------- */

enum { SOAK_N = 2000000 };

static cogo_spsc *s_soak_q;
static atomic_int s_soak_bad;
static atomic_long s_soak_got;

static void *soak_consumer(void *arg)
{
    (void)arg;
    uint64_t expect = 0, out;
    long got = 0;
    while (got < SOAK_N) {
        if (cogo_spsc_try_read(s_soak_q, &out)) {
            if (out != expect) {
                atomic_store(&s_soak_bad, 1);
            }
            expect++;
            got++;
        }
    }
    atomic_store(&s_soak_got, got);
    return NULL;
}

static void test_soak(void)
{
    s_soak_q = cogo_spsc_create(1024, sizeof(uint64_t));
    CHECK(s_soak_q != NULL, "create ok");
    atomic_store(&s_soak_bad, 0);

    cogo_th_t th;
    TH_CREATE(&th, soak_consumer, NULL);
    for (uint64_t i = 0; i < SOAK_N; i++) {
        while (!cogo_spsc_try_write(s_soak_q, &i)) {
            /* full: spin - the producer in the SDL shape never parks */
        }
    }
    TH_JOIN(&th);

    CHECK(atomic_load(&s_soak_bad) == 0, "soak sequence intact");
    CHECK(atomic_load(&s_soak_got) == SOAK_N, "soak count exact");
    cogo_spsc_destroy(s_soak_q);
}

/* ---------------------------------------------------------------- */
/* 5. coroutine consumer parks on empty, notify wakes it             */
/* ---------------------------------------------------------------- */

static cogo_spsc *s_park_q;             /* test-owned, no re-creation */
static atomic_int s_park_done;
static atomic_long s_park_value;

static cogo_result park_consumer(void *ctx)
{
    cogo_spsc *q = (cogo_spsc *)ctx;
    uint64_t out;
    cogo_result r = cogo_spsc_read(q, &out); /* parks here */
    atomic_store(&s_park_value, (long)out);
    atomic_store(&s_park_done, 1);
    return r;
}

static void test_coro_consumer_park(void)
{
    s_park_q = cogo_spsc_create(8, sizeof(uint64_t));
    CHECK(s_park_q != NULL, "create ok");
    atomic_store(&s_park_done, 0);
    atomic_store(&s_park_value, -1);

    cogo_go(park_consumer, s_park_q); /* ctx owns the queue reference */

    /* Give the coroutine a chance to reach cogo_spsc_read and park. */
    POLL_UNTIL(cogo_spsc_size(s_park_q) == 0, 50);
    CHECK(poll_ok, "still empty");
    msleep(200); /* park window: TSan slowdown safe */

    uint64_t val = 0xC0FFEE;
    CHECK(cogo_spsc_try_write(s_park_q, &val) == 1, "producer writes");
    cogo_spsc_notify(s_park_q); /* wake the parked consumer */

    POLL_UNTIL(atomic_load(&s_park_done) == 1, 2000);
    CHECK(poll_ok, "consumer woke and finished");
    CHECK(atomic_load(&s_park_value) == (long)val, "value delivered");

    /* Drain so destroy sees an empty, waiter-free queue. */
    uint64_t sink;
    while (cogo_spsc_try_read(s_park_q, &sink)) {
    }
    cogo_spsc_destroy(s_park_q);
}

/* ---------------------------------------------------------------- */
/* 6. bursty producer vs parking consumer (pre-suspend window)        */
/* ---------------------------------------------------------------- */

enum { BURST_ROUNDS = 300, BURST_SIZE = 5 };

static atomic_int s_burst_done;
static atomic_long s_burst_sum;

static cogo_result burst_consumer(void *ctx)
{
    cogo_spsc *q = (cogo_spsc *)ctx;
    uint64_t out, sum = 0, expect = 0;
    for (int round = 0; round < BURST_ROUNDS; round++) {
        for (int k = 0; k < BURST_SIZE; k++) {
            if (cogo_spsc_read(q, &out) != COGO_OK) { /* parks when empty */
                atomic_store(&s_burst_done, -1);
                return COGO_ERROR;
            }
            if (out != expect++) {
                atomic_store(&s_burst_sum, -1);
                atomic_store(&s_burst_done, -2);
                return COGO_ERROR;
            }
            sum += out;
        }
    }
    atomic_store(&s_burst_sum, (long)sum);
    atomic_store(&s_burst_done, 1);
    return COGO_OK;
}

static cogo_spsc *g_burst_q; /* OS producer thread joins before destroy */

static void *burst_producer(void *arg)
{
    (void)arg;
    for (int round = 0; round < BURST_ROUNDS; round++) {
        for (int k = 0; k < BURST_SIZE; k++) {
            uint64_t v = (uint64_t)(round * BURST_SIZE + k);
            while (!cogo_spsc_try_write(g_burst_q, &v)) {
                /* ring full (consumer slower): spin, then notify below */
            }
            cogo_spsc_notify(g_burst_q);
        }
        /* No sleep between rounds on purpose: notify lands while the
         * consumer sits between "empty check" and "registered" - the
         * pre-suspend window cogo_wakeup_now() exists for. */
    }
    return NULL;
}

static void test_bursty_window(void)
{
    g_burst_q = cogo_spsc_create(64, sizeof(uint64_t));
    CHECK(g_burst_q != NULL, "create ok");
    atomic_store(&s_burst_done, 0);
    atomic_store(&s_burst_sum, 0);

    cogo_go(burst_consumer, g_burst_q);

    cogo_th_t th;
    TH_CREATE(&th, burst_producer, NULL);
    TH_JOIN(&th);

    POLL_UNTIL(atomic_load(&s_burst_done) != 0, 5000);
    CHECK(poll_ok, "consumer finished");
    CHECK(atomic_load(&s_burst_done) == 1, "consumer ok");
    uint64_t want = 0;
    for (uint64_t i = 0; i < (uint64_t)(BURST_ROUNDS * BURST_SIZE); i++) {
        want += i;
    }
    CHECK((uint64_t)atomic_load(&s_burst_sum) == want, "burst sum exact");

    uint64_t sink;
    while (cogo_spsc_try_read(g_burst_q, &sink)) {
    }
    cogo_spsc_destroy(g_burst_q);
}

/* ---------------------------------------------------------------- */
/* 7. coroutine producer, try_write + yield backpressure             */
/* ---------------------------------------------------------------- */

enum { BP_N = 20000 };

static atomic_int s_bp_done;
static atomic_long s_bp_sum;

static cogo_result bp_producer(void *ctx)
{
    cogo_spsc *q = (cogo_spsc *)ctx;
    for (uint64_t i = 0; i < BP_N; i++) {
        while (!cogo_spsc_try_write(q, &i)) {
            cogo_yield(); /* backpressure: ring full, let the consumer run */
        }
    }
    atomic_store(&s_bp_done, 1);
    return COGO_OK;
}

static void test_coro_producer_backpressure(void)
{
    cogo_spsc *q = cogo_spsc_create(16, sizeof(uint64_t));
    CHECK(q != NULL, "create ok");
    atomic_store(&s_bp_done, 0);
    atomic_store(&s_bp_sum, 0);

    cogo_go(bp_producer, q);

    uint64_t sum = 0, out, expect = 0, got = 0;
    while (got < BP_N || !atomic_load(&s_bp_done)) {
        if (cogo_spsc_try_read(q, &out)) {
            if (out != expect) {
                CHECK(0, "bp sequence");
                break;
            }
            expect++;
            got++;
            sum += out;
        } else {
            msleep(0); /* OS consumer has no scheduler to yield to */
        }
        if (got == BP_N && atomic_load(&s_bp_done)) {
            break;
        }
    }
    CHECK(got == BP_N, "bp count exact");
    uint64_t want = (uint64_t)BP_N * (BP_N - 1) / 2;
    CHECK(sum == want, "bp sum exact");
    cogo_spsc_destroy(q);
}

/* ---------------------------------------------------------------- */
/* 8. odd elem_size                                                  */
/* ---------------------------------------------------------------- */

typedef struct {
    char tag[7];
    int n;
    double d;
} big_elem_t; /* 24 bytes on x86_64 after padding - not 4/8 */

static void test_odd_elem(void)
{
    enum { CAP = 8 };
    cogo_spsc *q = cogo_spsc_create(CAP, sizeof(big_elem_t));
    CHECK(q != NULL, "create ok");

    big_elem_t e, out;
    for (int i = 0; i < CAP; i++) {
        memset(&e, 0, sizeof(e));
        snprintf(e.tag, sizeof(e.tag), "el%d", i);
        e.n = i;
        e.d = i * 1.5;
        CHECK(cogo_spsc_try_write(q, &e) == 1, "odd write");
    }
    for (int i = 0; i < CAP; i++) {
        static const char *tags[8] = {"el0", "el1", "el2", "el3",
                                      "el4", "el5", "el6", "el7"};
        CHECK(cogo_spsc_try_read(q, &out) == 1, "odd read");
        CHECK(out.n == i && out.d == i * 1.5, "odd payload");
        CHECK(i < 8 && strcmp(out.tag, tags[i]) == 0, "odd tag");
    }
    cogo_spsc_destroy(q);
}

/* ---------------------------------------------------------------- */
/* 9. notify without a waiter                                        */
/* ---------------------------------------------------------------- */

static void test_notify_no_waiter(void)
{
    cogo_spsc *q = cogo_spsc_create(4, sizeof(int));
    CHECK(q != NULL, "create ok");
    cogo_spsc_notify(q); /* exchange returns 0; must be a no-op */
    cogo_spsc_notify(q);
    int v = 1;
    CHECK(cogo_spsc_try_write(q, &v) == 1, "write after stray notify");
    CHECK(cogo_spsc_try_read(q, &v) == 1 && v == 1, "queue unaffected");
    cogo_spsc_destroy(q);
}

/* ---------------------------------------------------------------- */
/* 10. destroy refuses while a waiter is parked                      */
/* ---------------------------------------------------------------- */

static atomic_int s_ref_done;

static cogo_result ref_consumer(void *ctx)
{
    cogo_spsc *q = (cogo_spsc *)ctx;
    uint64_t out;
    cogo_spsc_read(q, &out); /* parks */
    atomic_store(&s_ref_done, 1);
    return COGO_OK;
}

static void test_destroy_refuses_parked(void)
{
    cogo_spsc *q = cogo_spsc_create(4, sizeof(uint64_t));
    CHECK(q != NULL, "create ok");
    atomic_store(&s_ref_done, 0);

    cogo_go(ref_consumer, q);
    msleep(200); /* park window */

    CHECK(cogo_spsc_destroy(q) == COGO_EBADSTATE,
          "destroy refuses parked waiter");

    /* Release the consumer, then destroy for real. */
    uint64_t val = 7;
    cogo_spsc_try_write(q, &val);
    cogo_spsc_notify(q);
    POLL_UNTIL(atomic_load(&s_ref_done) == 1, 2000);
    CHECK(poll_ok, "consumer done");

    uint64_t sink;
    while (cogo_spsc_try_read(q, &sink)) {
    }
    cogo_spsc_destroy(q);
}

/* ---------------------------------------------------------------- */

int main(void)
{
    cogo_start(4, 0, NULL);
    printf("cogo spsc smoke:\n");
    RUN_TEST(test_create_validation, "create validation");
    RUN_TEST(test_try_fast_path, "try fast path");
    RUN_TEST(test_wrap, "wrap pow2 boundary");
    RUN_TEST(test_soak, "1P1C soak 2M");
    RUN_TEST(test_coro_consumer_park, "coro consumer park/notify");
    RUN_TEST(test_bursty_window, "bursty pre-suspend window");
    RUN_TEST(test_coro_producer_backpressure, "coro producer backpressure");
    RUN_TEST(test_odd_elem, "odd elem_size");
    RUN_TEST(test_notify_no_waiter, "notify without waiter");
    RUN_TEST(test_destroy_refuses_parked, "destroy refuses parked");

    cogo_scheduler_stop(cogo_default_scheduler());
    if (g_fail == 0) {
        printf("== ALL PASSED ==\n");
        return 0;
    }
    printf("== %d FAILURES ==\n", g_fail);
    return 1;
}
