/*
 * cogo scheduler smoke test (milestone 2).
 * Covers: go / go_with / yield / suspend-wakeup (from thread and from
 * coroutine, incl. the SUSPENDING race) / cancel in all three states /
 * stack isolation through the scheduler / custom scheduler / spawn_thread /
 * stop-drains-queue / stats. Uses atomic counters + poll loops instead of
 * waitgroup (sync.h lands in milestone 3).
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 199309L /* nanosleep/CLOCK_MONOTONIC under -std=c11 */
#endif
#include <stdatomic.h>
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "cogo/cogo.h"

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

/* poll until cond, with timeout in ms; returns 1 on success */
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

/* ---------------------------------------------------------------- */
/* 1. cancel in READY state, before the scheduler even starts       */
/* ---------------------------------------------------------------- */

static atomic_int s_ready_ran = 0;
static cogo_result ready_task(void *ctx) { (void)ctx; atomic_store(&s_ready_ran, 1); 
    return COGO_OK;
}


static void test_cancel_ready(void)
{
    cogo_id id = cogo_go(ready_task, NULL);
    CHECK(id != 0, "go returned an id");
    CHECK(cogo_task_cancel(id) == COGO_OK, "cancel READY returns OK");
    cogo_start(getenv("SMOKE_WORKERS") ? atoi(getenv("SMOKE_WORKERS")) : 4, 0, NULL); /* only now do workers exist */
    msleep(50);
    CHECK(atomic_load(&s_ready_ran) == 0, "canceled-while-READY never ran");
    cogo_suspend_token tok = {id, 0};
    CHECK(cogo_token_is_valid(tok) == 0, "canceled id is invalid");
    /* lib state is now started for all later tests */
}

/* ---------------------------------------------------------------- */
/* 2. basic go + drain                                              */
/* ---------------------------------------------------------------- */

static atomic_int s_basic[8];
static cogo_result basic_task(void *ctx)
{
    int i = (int)(intptr_t)ctx;
    atomic_store(&s_basic[i], 42);
    cogo_yield();
    atomic_store(&s_basic[i], 43);

    return COGO_OK;
}


static void test_basic_go(void)
{
    for (int i = 0; i < 8; i++) {
        cogo_id id = cogo_go(basic_task, (void *)(intptr_t)i);
        CHECK(id != 0, "basic go id");
        /* NOTE: token validity is not asserted here: with >=1 workers the
         * task may already be DONE by now (epoch bumped) which is legitimate.
         * The cancel-ready test covers token semantics before workers exist. */
    }
    POLL_UNTIL(cogo_scheduler_task_count(NULL) == 0, 2000);
    CHECK(poll_ok, "8 basic tasks drain");
    for (int i = 0; i < 8; i++) {
        CHECK(atomic_load(&s_basic[i]) == 43, "basic task ran through yield");
    }
}

/* ---------------------------------------------------------------- */
/* 3. ping-pong yield + timing                                      */
/* ---------------------------------------------------------------- */

#define PP_ROUNDS 20000
static atomic_int s_pp_turn;
static cogo_us s_pp_start, s_pp_end;

static cogo_result pp_task(void *ctx)
{
    int mine = (int)(intptr_t)ctx;
    for (int i = 0; i < PP_ROUNDS; i++) {
        while (atomic_load(&s_pp_turn) != mine) {
            cogo_yield();
        }
        atomic_store(&s_pp_turn, 1 - mine);
    }
    s_pp_end = cogo_now_us();

    return COGO_OK;
}


static void test_yield_pingpong(void)
{
    atomic_store(&s_pp_turn, 0);
    s_pp_start = cogo_now_us();
    cogo_go(pp_task, (void *)(intptr_t)0);
    cogo_go(pp_task, (void *)(intptr_t)1);
    POLL_UNTIL(cogo_scheduler_task_count(NULL) == 0, 10000);
    CHECK(poll_ok, "ping-pong pair drains");
    cogo_us dt = s_pp_end - s_pp_start;
    /* 2 tasks x ROUNDS waits each; each wait costs >=1 yield pass */
    printf("  yield ping-pong: %d waits x2 in %llu us\n", PP_ROUNDS,
           (unsigned long long)dt);
    CHECK(dt > 0, "timer moved");
}

/* ---------------------------------------------------------------- */
/* 4. suspend + wakeup from a plain OS thread, with `then`          */
/* ---------------------------------------------------------------- */

static atomic_int s_then_ran, s_after_then, s_w4_resumed;
static _Atomic uint64_t s_tok4_id, s_tok4_epoch; /* published BEFORE suspend */
#define S_TOK4() ((cogo_suspend_token){atomic_load(&s_tok4_id), \
                                       atomic_load(&s_tok4_epoch)})
static cogo_suspend_token s_tok4_ret; /* what suspend() returned */

static cogo_result w4_task(void *ctx)
{
    (void)ctx;
    /* protocol step 1: publish where the notifier finds it. A live,
     * never-canceled task's epoch is 0 (it moves only on cancel/DONE). */
    atomic_store(&s_tok4_id, cogo_current_task_id());
    atomic_store(&s_tok4_epoch, 0);
    s_tok4_ret = cogo_suspend(); /* protocol step 2 */
    /* `then` must have run before we continue */
    atomic_store(&s_after_then, atomic_load(&s_then_ran));

    return COGO_OK;
}


static cogo_result w4_then(void *ctx) { atomic_store(&s_then_ran, *(int *)ctx); 
    return COGO_OK;
}


static void *w4_thread(void *arg)
{
    (void)arg;
    POLL_UNTIL(atomic_load(&s_tok4_id) != 0, 2000);
    CHECK(poll_ok, "waker saw token");
    int magic = 7;
    atomic_store(&s_w4_resumed,
                 cogo_wakeup(S_TOK4(), w4_then, &magic));
    return NULL;
}

static void test_suspend_wake_thread(void)
{
    cogo_th_t th;
    atomic_store(&s_then_ran, 0);
    atomic_store(&s_after_then, 0);
    atomic_store(&s_w4_resumed, 0);
    atomic_store(&s_tok4_id, 0);
    atomic_store(&s_tok4_epoch, 0);
    memset(&s_tok4_ret, 0, sizeof s_tok4_ret);

    cogo_go(w4_task, NULL);
    TH_CREATE(&th, w4_thread, NULL);
    TH_JOIN(&th);
    /* gate first: the wakeup only REQUEUES the task; wait until it has
     * actually been resumed and ran past the suspend point */
    POLL_UNTIL(atomic_load(&s_after_then) != 0, 2000);
    CHECK(poll_ok, "woken coroutine resumed");
    CHECK(atomic_load(&s_w4_resumed) == 1, "wakeup returned 1");
    cogo_suspend_token tok4 = S_TOK4();
    CHECK(s_tok4_ret.task_id == tok4.task_id && s_tok4_ret.epoch == 0,
          "suspend() returned the published token");
    CHECK(atomic_load(&s_then_ran) == 7, "then() ran with its ctx");
    CHECK(atomic_load(&s_after_then) == 7, "then ran BEFORE coroutine body");
    /* second wakeup on the already-running token must fail */
    CHECK(cogo_wakeup(S_TOK4(), NULL, NULL) == 0,
          "second wakeup returns 0");
}

/* ---------------------------------------------------------------- */
/* 5. suspend + wakeup from another coroutine                       */
/* ---------------------------------------------------------------- */

static cogo_suspend_token s_tok5; /* published by A before suspending */
static atomic_int s_w5_a_done, s_w5_b_ok;

static cogo_result w5_a(void *ctx)
{
    (void)ctx;
    s_tok5.task_id = cogo_current_task_id();
    s_tok5.epoch = 0;
    cogo_suspend();
    atomic_store(&s_w5_a_done, 1);

    return COGO_OK;
}


static cogo_result w5_b(void *ctx)
{
    (void)ctx;
    POLL_UNTIL(s_tok5.task_id != 0, 2000);
    CHECK(poll_ok, "B saw A's token");
    /* A publishes the token a few instructions before it grabs g_lock
     * to enter SUSPENDING. Under lock contention (workers free 1 MiB
     * stacks while holding it) B can win that race and observe A still
     * RUNNING, where the public one-shot contract drops the wakeup and
     * returns 0 - A would then park with nobody to wake it. Retry until
     * the wakeup lands; on the normal path the first call returns 1. */
    int rc = 0;
    POLL_UNTIL((rc = cogo_wakeup(s_tok5, NULL, NULL)) == 1, 2000);
    atomic_store(&s_w5_b_ok, rc);

    return COGO_OK;
}


static void test_suspend_wake_coroutine(void)
{
    atomic_store(&s_w5_a_done, 0);
    atomic_store(&s_w5_b_ok, 0);
    memset(&s_tok5, 0, sizeof s_tok5);

    cogo_go(w5_a, NULL);
    cogo_go(w5_b, NULL);
    POLL_UNTIL(atomic_load(&s_w5_a_done) && atomic_load(&s_w5_b_ok),
                     2000);
    CHECK(poll_ok, "A resumed and B finished");
    CHECK(atomic_load(&s_w5_b_ok) == 1, "B's wakeup returned 1");
}

/* ---------------------------------------------------------------- */
/* 6. wakeup-vs-park race: every suspension woken exactly once      */
/* ---------------------------------------------------------------- */

#define RACE_ROUNDS 5000
static _Atomic uint64_t s_tok6_id, s_tok6_epoch;
#define S_TOK6() ((cogo_suspend_token){atomic_load(&s_tok6_id), \
                                       atomic_load(&s_tok6_epoch)})
static atomic_llong s_race_round, s_race_woken;

static cogo_result race_task(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < RACE_ROUNDS; i++) {
        /* Publish the token for THIS suspension generation: epoch advances
         * on every resume after cogo_suspend() (one-shot tokens), so it is
         * no longer always 0. */
        cogo_suspend_token tok = cogo_self_token();
        atomic_store(&s_tok6_id, tok.task_id);
        atomic_store(&s_tok6_epoch, tok.epoch);
        cogo_suspend();
        atomic_fetch_add(&s_race_round, 1);
    }

    return COGO_OK;
}


static void *race_waker(void *arg)
{
    (void)arg;
    long long seen = 0;
    while (atomic_load(&s_race_round) < RACE_ROUNDS) {
        cogo_suspend_token t = S_TOK6(); /* id/epoch stable while alive;
                                          a torn read just fails once */
        if (t.task_id != 0) {
            if (cogo_wakeup(t, NULL, NULL)) {
                seen++;
            }
        }
    }
    atomic_store(&s_race_woken, seen);
    return NULL;
}

static void test_wakeup_race(void)
{
    atomic_store(&s_race_round, 0);
    atomic_store(&s_race_woken, 0);
    cogo_th_t th;
    cogo_go(race_task, NULL);
    TH_CREATE(&th, race_waker, NULL);
    POLL_UNTIL(atomic_load(&s_race_round) >= RACE_ROUNDS, 10000);
    CHECK(poll_ok, "race task finished all rounds");
    TH_JOIN(&th);
    CHECK(atomic_load(&s_race_woken) == RACE_ROUNDS,
          "each of R suspensions woken exactly once (SUSPENDING race)");
    printf("  wakeup race: %d suspend/wake pairs, woken=%lld\n", RACE_ROUNDS,
           atomic_load(&s_race_woken));
}

/* ---------------------------------------------------------------- */
/* 7. cancel PARKED: coroutine must resume and observe canceled     */
/* ---------------------------------------------------------------- */

static atomic_int s_parked_observed, s_parked_canceled;
static _Atomic uint64_t s_tok7_id, s_tok7_epoch;
#define S_TOK7() ((cogo_suspend_token){atomic_load(&s_tok7_id), \
                                       atomic_load(&s_tok7_epoch)})

static cogo_result parked_task(void *ctx)
{
    (void)ctx;
    atomic_store(&s_tok7_id, cogo_current_task_id());
    atomic_store(&s_tok7_epoch, 0);
    cogo_suspend();
    atomic_store(&s_parked_observed, 1);
    atomic_store(&s_parked_canceled, cogo_task_canceled());

    return COGO_OK;
}


static void test_cancel_parked(void)
{
    atomic_store(&s_parked_observed, 0);
    atomic_store(&s_parked_canceled, 0);
    atomic_store(&s_tok7_id, 0);
    atomic_store(&s_tok7_epoch, 0);

    cogo_id id = cogo_go(parked_task, NULL);
    msleep(20); /* let it park for real */
    CHECK(cogo_token_is_valid(S_TOK7()), "token valid while parked");
    CHECK(cogo_task_cancel(id) == COGO_OK, "cancel PARKED returns OK");
    POLL_UNTIL(atomic_load(&s_parked_observed), 2000);
    CHECK(poll_ok, "canceled parked task resumed");
    CHECK(atomic_load(&s_parked_canceled) == 1,
          "resumed task sees cogo_task_canceled()==1");
}

/* ---------------------------------------------------------------- */
/* 8. cancel RUNNING: cooperative poll                              */
/* ---------------------------------------------------------------- */

#define RUN_LOOPS 50000000 /* LLP64 ARM64 finishes 5M in <10ms */
static atomic_int s_run_exit;

static cogo_result running_task(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < RUN_LOOPS; i++) {
        if (cogo_task_canceled()) {
            atomic_store(&s_run_exit, 1);
            return COGO_OK; /* cooperative exit, returns OK */
        }
        if ((i & 1023) == 0) {
            cogo_yield();
        }
    }
    atomic_store(&s_run_exit, 2); /* finished without seeing cancel */
    return COGO_OK;
}


static void test_cancel_running(void)
{
    atomic_store(&s_run_exit, 0);
    cogo_id id = cogo_go(running_task, NULL);
    msleep(10);
    CHECK(cogo_task_cancel(id) == COGO_OK, "cancel RUNNING returns OK");
    POLL_UNTIL(atomic_load(&s_run_exit) != 0, 5000);
    CHECK(poll_ok, "running task exited");
    CHECK(atomic_load(&s_run_exit) == 1,
          "running task observed cancel cooperatively");
}

/* ---------------------------------------------------------------- */
/* 9. stale tokens and double cancel                                */
/* ---------------------------------------------------------------- */

static cogo_result quick_task(void *ctx) { (void)ctx; 
    return COGO_OK;
}


static void test_stale(void)
{
    cogo_id id = cogo_go(quick_task, NULL);
    cogo_suspend_token stale = {id, 0};
    POLL_UNTIL(cogo_scheduler_task_count(NULL) == 0, 2000);
    CHECK(poll_ok, "quick task done");
    CHECK(cogo_wakeup(stale, NULL, NULL) == 0, "stale token wakeup = 0");
    CHECK(cogo_task_cancel(id) == COGO_ENOENT, "cancel DONE = ENOENT");
    CHECK(cogo_task_cancel(0) == COGO_ENOENT, "cancel id 0 = ENOENT");
}

/* ---------------------------------------------------------------- */
/* 10. stack isolation through scheduler paths                      */
/* ---------------------------------------------------------------- */

#define CANARY_ROUNDS 200
static atomic_int s_canary_ok;

static cogo_result canary_task(void *ctx)
{
    uint8_t pat = (uint8_t)(uintptr_t)ctx;
    uint8_t buf[8192];
    memset(buf, pat, sizeof buf);
    for (int i = 0; i < CANARY_ROUNDS; i++) {
        cogo_yield();
    }
    for (size_t j = 0; j < sizeof buf; j++) {
        if (buf[j] != pat) {
            printf("FAIL: canary %p corrupted at %zu (%02x != %02x)\n",
                   (void *)buf, j, buf[j], pat);
            g_fail++;
            return COGO_OK;
        }
    }
    atomic_fetch_add(&s_canary_ok, 1);
    return COGO_OK;
}


static void test_stack_isolation(void)
{
    atomic_store(&s_canary_ok, 0);
    cogo_go_opts o1 = {0}, o2 = {0};
    o1.stack_size = 64 * 1024;
    o1.name = "canary-A";
    o2.stack_size = 128 * 1024;
    o2.name = "canary-B";
    CHECK(cogo_go_with(&o1, canary_task, (void *)(uintptr_t)0xAA) != 0,
          "go_with 64K");
    CHECK(cogo_go_with(&o2, canary_task, (void *)(uintptr_t)0x55) != 0,
          "go_with 128K");
    POLL_UNTIL(atomic_load(&s_canary_ok) == 2, 10000);
    CHECK(poll_ok, "both canary tasks verified their stacks");
}

/* ---------------------------------------------------------------- */
/* 11. custom scheduler                                             */
/* ---------------------------------------------------------------- */

static cogo_scheduler *s_custom;
static atomic_int s_on_custom, s_default_id_ok;

static cogo_result custom_task(void *ctx)
{
    (void)ctx;
    if (cogo_current_scheduler() == s_custom) {
        atomic_store(&s_on_custom, 1);
    }
    /* a go() from inside must land on the SAME scheduler */
    cogo_id sub = cogo_go(quick_task, NULL);
    if (sub != 0) {
        atomic_store(&s_default_id_ok, 1);
    }

    return COGO_OK;
}


static void test_custom_scheduler(void)
{
    atomic_store(&s_on_custom, 0);
    atomic_store(&s_default_id_ok, 0);

    s_custom = cogo_scheduler_create();
    CHECK(s_custom != NULL, "scheduler_create");
    CHECK(cogo_scheduler_start(s_custom, 2, 0) == COGO_OK, "custom start");
    CHECK(cogo_scheduler_is_running(s_custom), "custom running");
    CHECK(cogo_scheduler_is_running(cogo_default_scheduler()),
          "default still running");

    cogo_go_opts o = {0};
    o.scheduler = s_custom;
    o.name = "on-custom";
    CHECK(cogo_go_with(&o, custom_task, NULL) != 0, "go_with custom");
    POLL_UNTIL(atomic_load(&s_on_custom), 2000);
    CHECK(poll_ok, "task ran on custom scheduler");

    /* task_count lives on the custom scheduler */
    POLL_UNTIL(cogo_scheduler_task_count(s_custom) == 0, 2000);
    CHECK(poll_ok, "custom scheduler drains");
    CHECK(cogo_scheduler_stop(s_custom) == COGO_OK, "custom stop");
    CHECK(!cogo_scheduler_is_running(s_custom), "custom not running");
    CHECK(cogo_scheduler_stop(s_custom) == COGO_EBADSTATE,
          "double stop = EBADSTATE");
}

/* ---------------------------------------------------------------- */
/* 12. stop drains the queue                                        */
/* ---------------------------------------------------------------- */

#define DRAIN_N 300
static atomic_int s_drained;

static cogo_result drain_task(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&s_drained, 1);

    return COGO_OK;
}


static void test_stop_drains(void)
{
    atomic_store(&s_drained, 0);
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(cogo_scheduler_start(s, 2, 0) == COGO_OK, "drain sched start");
    for (int i = 0; i < DRAIN_N; i++) {
        cogo_go_opts o = {0};
        o.scheduler = s;
        CHECK(cogo_go_with(&o, drain_task, NULL) != 0, "drain go");
    }
    /* stop immediately: workers must still drain everything queued */
    CHECK(cogo_scheduler_stop(s) == COGO_OK, "drain stop");
    CHECK(atomic_load(&s_drained) == DRAIN_N,
          "stop drained all queued tasks");
    /* go on a stopped scheduler must fail */
    cogo_go_opts o = {0};
    o.scheduler = s;
    CHECK(cogo_go_with(&o, quick_task, NULL) == 0, "go on stopped = 0");
}

/* ---------------------------------------------------------------- */
/* 13. spawn_thread                                                 */
/* ---------------------------------------------------------------- */

static atomic_int s_thread_done;

static cogo_result thread_task(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&s_thread_done, 1);

    return COGO_OK;
}


static void test_spawn_thread(void)
{
    atomic_store(&s_thread_done, 0);
    for (int i = 0; i < 4; i++) {
        CHECK(cogo_spawn_thread(thread_task, NULL) != 0, "spawn_thread id");
    }
    POLL_UNTIL(atomic_load(&s_thread_done) == 4, 2000);
    CHECK(poll_ok, "4 thread tasks ran on real threads");
    CHECK(!cogo_is_coroutine(), "main is not a coroutine");
    CHECK(cogo_current_scheduler() == NULL, "no current scheduler on main");
    CHECK(cogo_current_task_id() == 0, "no task id on main");
}

/* ---------------------------------------------------------------- */
/* 14. stats + shutdown                                             */
/* ---------------------------------------------------------------- */

static void test_stats_shutdown(void)
{
    uint64_t created = 0, done = 0, canceled = 0;
    cogo_task_stats(&created, &done, &canceled);
    CHECK(created > 0, "stats created > 0");
    CHECK(canceled >= 3, "stats canceled counted (ready/parked/running)");
    POLL_UNTIL(cogo_scheduler_task_count(NULL) == 0, 2000);
    CHECK(poll_ok, "default drained before shutdown");

    CHECK(cogo_shutdown() == COGO_OK, "shutdown OK");
    CHECK(cogo_shutdown() == COGO_EBADSTATE, "double shutdown = EBADSTATE");
    CHECK(cogo_go(quick_task, NULL) == 0, "go after shutdown = 0");
    CHECK(cogo_start(1, 0, NULL) == COGO_EBADSTATE, "start after shutdown");
}

/* ---------------------------------------------------------------- */

static double now_ms(void)
{
#ifdef _WIN32 /* MSVC: no clock_gettime (zig's gnu-compat headers have it, MSVC does not) */
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
#endif
}

#define RUN_TEST(fn, label)                                                  \
    do {                                                                     \
        printf("  [test] %s\n", label);                                      \
        fflush(stdout);                                                      \
        fn();                                                                \
    } while (0)

int main(void)
{
    double t0 = now_ms();
    printf("== cogo scheduler smoke ==\n");
    fflush(stdout);

    RUN_TEST(test_cancel_ready, "cancel-ready (before start)");
    RUN_TEST(test_basic_go, "basic go/yield");
    RUN_TEST(test_yield_pingpong, "yield ping-pong");
    RUN_TEST(test_suspend_wake_thread, "suspend+wake from thread");
    RUN_TEST(test_suspend_wake_coroutine, "suspend+wake from coroutine");
    RUN_TEST(test_wakeup_race, "wakeup race");
    RUN_TEST(test_cancel_parked, "cancel parked");
    RUN_TEST(test_cancel_running, "cancel running");
    RUN_TEST(test_stale, "stale tokens");
    RUN_TEST(test_stack_isolation, "stack isolation");
    RUN_TEST(test_custom_scheduler, "custom scheduler");
    RUN_TEST(test_stop_drains, "stop drains");
    RUN_TEST(test_spawn_thread, "spawn_thread");
    RUN_TEST(test_stats_shutdown, "stats+shutdown");

    double dt = now_ms() - t0;
    printf("== %s (%d failures) in %.1f ms ==\n",
           g_fail ? "FAILED" : "ALL PASSED", g_fail, dt);
    return g_fail ? 1 : 0;
}
