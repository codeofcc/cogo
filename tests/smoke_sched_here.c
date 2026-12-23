/*
 * cogo scheduler start_here smoke test.
 * Covers the blocking libgo Scheduler::Start()-style entry:
 *   - start_here runs queued coroutines on the calling OS thread and blocks
 *     until another thread calls cogo_scheduler_stop();
 *   - caller is worker 0, min_threads-1 additional workers are spawned
 *     (multi-worker barrier proves 3 distinct OS threads incl. the caller);
 *   - immediate stop still drains queued tasks; stop waits for caller exit;
 *   - caller returns as a plain OS thread and can start_here again;
 *   - calls from inside a coroutine / on an already-running scheduler fail
 *     with COGO_EBADSTATE without blocking;
 *   - default-scheduler convenience cogo_start_here + cores_out + shutdown.
 * No waitgroup/coroutine sleep: atomic counters + poll loops only.
 */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 199309L
#endif
#include <stdatomic.h>
#include <stdint.h>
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
#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            printf("FAIL: %s (line %d)\n", msg, __LINE__);                 \
            g_fail++;                                                      \
        }                                                                  \
    } while (0)

#if defined(_WIN32)
typedef HANDLE cogo_th_t;
#define TH_CREATE(th, fn, arg)                                             \
    (*(th) = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(fn), (arg), 0, NULL))
#define TH_JOIN(th)                                                        \
    do { WaitForSingleObject(*(th), INFINITE); CloseHandle(*(th)); } while (0)
static uint64_t thread_id_u64(void) { return (uint64_t)GetCurrentThreadId(); }
#else
typedef pthread_t cogo_th_t;
#define TH_CREATE(th, fn, arg) (pthread_create((th), NULL, (fn), (arg)))
#define TH_JOIN(thp) pthread_join((*(thp)), NULL)
static uint64_t thread_id_u64(void)
{
    return (uint64_t)(uintptr_t)pthread_self();
}
#endif

static void msleep(int ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

static int poll_cond(int *ready, atomic_int *counter, int target, int ms)
{
    for (int i = 0; i < ms; i++) {
        if (counter ? atomic_load(counter) >= target : *ready) {
            return 1;
        }
        msleep(1);
    }
    return counter ? atomic_load(counter) >= target : *ready;
}

static double now_ms(void)
{
#if defined(_WIN32)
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

/* ---------------------------------------------------------------- */
/* controller thread: waits, then stops the scheduler               */
/* ---------------------------------------------------------------- */

typedef struct {
    cogo_scheduler *s;
    atomic_int *completed;
    int target;
    int wait_running;   /* 1: wait for is_running instead of completed */
    int delay_ms;       /* extra sleep before stop (proves blocking) */
    atomic_int stop_called;
    cogo_result stop_ret;
} ctl_arg;

static void *ctl_main(void *p)
{
    ctl_arg *a = (ctl_arg *)p;
    if (a->wait_running) {
        for (int i = 0; i < 3000; i++) {
            if (cogo_scheduler_is_running(a->s)) {
                break;
            }
            msleep(1);
        }
    } else {
        poll_cond(NULL, a->completed, a->target, 10000);
    }
    if (a->delay_ms > 0) {
        msleep(a->delay_ms);
    }
    atomic_store(&a->stop_called, 1);
    a->stop_ret = cogo_scheduler_stop(a->s);
    return NULL;
}

static void start_controller(cogo_th_t *th, ctl_arg *a)
{
    /* caller has already filled a->s/completed/target/wait_running/delay_ms */
    atomic_store(&a->stop_called, 0);
    a->stop_ret = COGO_ERROR;
    TH_CREATE(th, ctl_main, a);
}

/* ---------------------------------------------------------------- */
/* 1. single worker: this is the caller thread; stop from thread    */
/* ---------------------------------------------------------------- */

#define BASIC_N 64

typedef struct {
    int idx;
    atomic_int *completed;
    atomic_int *coro_true;
    atomic_int *sched_true;
    uint64_t *tids;
    cogo_scheduler *expect_sched;
} task_ctx;

static cogo_result basic_task(void *p)
{
    task_ctx *c = (task_ctx *)p;
    if (cogo_is_coroutine()) {
        atomic_fetch_add(c->coro_true, 1);
    }
    if (cogo_current_scheduler() == c->expect_sched) {
        atomic_fetch_add(c->sched_true, 1);
    }
    c->tids[c->idx] = thread_id_u64();
    cogo_yield();
    cogo_yield();
    atomic_fetch_add(c->completed, 1);
    return COGO_OK;
}

static void test_single_worker(void)
{
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(s != NULL, "create custom scheduler");
    atomic_int completed = 0, coro_true = 0, sched_true = 0;
    task_ctx ctx[BASIC_N];
    uint64_t tids[BASIC_N];
    memset(tids, 0, sizeof tids);
    for (int i = 0; i < BASIC_N; i++) {
        ctx[i].idx = i;
        ctx[i].completed = &completed;
        ctx[i].coro_true = &coro_true;
        ctx[i].sched_true = &sched_true;
        ctx[i].tids = tids;
        ctx[i].expect_sched = s;
        cogo_go_opts o = {0};
        o.scheduler = s;
        CHECK(cogo_go_with(&o, basic_task, &ctx[i]) != 0,
              "queue task before start_here");
    }

    ctl_arg ca = {0};
    cogo_th_t cth;
    ca.s = s;
    ca.completed = &completed;
    ca.target = BASIC_N;
    ca.delay_ms = 60;
    start_controller(&cth, &ca);

    uint64_t caller_tid = thread_id_u64();
    double t0 = now_ms();
    cogo_result r = cogo_scheduler_start_here(s, 1, 1);
    double dt = now_ms() - t0;

    CHECK(r == COGO_OK, "start_here single returns OK");
    CHECK(dt >= 45.0, "start_here blocked until controller stop");
    CHECK(atomic_load(&completed) == BASIC_N, "all queued tasks ran");
    CHECK(atomic_load(&coro_true) == BASIC_N, "tasks ran as coroutines");
    CHECK(atomic_load(&sched_true) == BASIC_N, "tasks ran on expected sched");
    int on_caller = 0;
    for (int i = 0; i < BASIC_N; i++) {
        if (tids[i] == caller_tid) {
            on_caller++;
        }
    }
    CHECK(on_caller == BASIC_N,
          "start_here(1,1) ran every task on the calling thread");
    CHECK(atomic_load(&ca.stop_called) == 1,
          "controller called stop before start_here returned");
    TH_JOIN(&cth);
    CHECK(ca.stop_ret == COGO_OK, "controller stop returned OK");

    CHECK(!cogo_scheduler_is_running(s), "scheduler stopped after return");
    CHECK(!cogo_is_coroutine(), "caller is a plain thread after return");
    CHECK(cogo_current_scheduler() == NULL, "caller has no current sched");
}

/* ---------------------------------------------------------------- */
/* 2. multi worker: caller + 2 spawned workers run 3 tasks together */
/* ---------------------------------------------------------------- */

#define MULTI_N 3

typedef struct {
    int idx;
    atomic_int *entered;
    atomic_int *passed;
    atomic_int *barrier_ok;
    uint64_t *tids;
} multi_ctx;

static cogo_result multi_task(void *p)
{
    multi_ctx *c = (multi_ctx *)p;
    c->tids[c->idx] = thread_id_u64();
    atomic_fetch_add(c->entered, 1);
    cogo_us start = cogo_now_us();
    int all = 0;
    /* busy wait without yielding: needs all 3 workers genuinely parallel */
    while (cogo_now_us() - start < (cogo_us)3000000) {
        if (atomic_load(c->entered) >= MULTI_N) {
            all = 1;
            break;
        }
    }
    if (all) {
        atomic_fetch_add(c->barrier_ok, 1);
    }
    atomic_fetch_add(c->passed, 1);
    return COGO_OK;
}

static void test_multi_worker(void)
{
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(s != NULL, "create multi scheduler");
    atomic_int entered = 0, passed = 0, barrier_ok = 0;
    multi_ctx ctx[MULTI_N];
    uint64_t tids[MULTI_N];
    memset(tids, 0, sizeof tids);
    for (int i = 0; i < MULTI_N; i++) {
        ctx[i].idx = i;
        ctx[i].entered = &entered;
        ctx[i].passed = &passed;
        ctx[i].barrier_ok = &barrier_ok;
        ctx[i].tids = tids;
        cogo_go_opts o = {0};
        o.scheduler = s;
        CHECK(cogo_go_with(&o, multi_task, &ctx[i]) != 0,
              "queue multi task");
    }

    ctl_arg ca = {0};
    cogo_th_t cth;
    ca.s = s;
    ca.completed = &passed;
    ca.target = MULTI_N;
    ca.delay_ms = 40;
    start_controller(&cth, &ca);

    uint64_t caller_tid = thread_id_u64();
    double t0 = now_ms();
    cogo_result r = cogo_scheduler_start_here(s, MULTI_N, MULTI_N);
    double dt_ms = now_ms() - t0;

    CHECK(r == COGO_OK, "start_here multi returns OK");
    CHECK(dt_ms >= 30.0, "start_here multi blocked until stop");
    CHECK(atomic_load(&barrier_ok) == MULTI_N,
          "3 workers ran the 3 tasks concurrently (2 spawned + caller)");
    CHECK(atomic_load(&passed) == MULTI_N, "all multi tasks finished");
    int distinct = 0, caller_seen = 0;
    for (int i = 0; i < MULTI_N; i++) {
        if (tids[i] == caller_tid) {
            caller_seen = 1;
        }
        int dup = 0;
        for (int j = 0; j < i; j++) {
            if (tids[i] == tids[j]) {
                dup = 1;
            }
        }
        if (!dup) {
            distinct++;
        }
    }
    CHECK(distinct == MULTI_N, "multi tasks ran on 3 distinct OS threads");
    CHECK(caller_seen, "caller thread participated as worker 0");
    TH_JOIN(&cth);
    CHECK(ca.stop_ret == COGO_OK, "multi controller stop OK");
    CHECK(!cogo_is_coroutine(), "still plain thread after second start_here");
}

/* ---------------------------------------------------------------- */
/* 3. stop immediately after RUNNING: queued tasks still drain      */
/* ---------------------------------------------------------------- */

#define DRAIN_N 500
static atomic_int s_drain_count;

static cogo_result drain_task(void *p)
{
    (void)p;
    atomic_fetch_add(&s_drain_count, 1);
    return COGO_OK;
}

static void test_immediate_stop_drains(void)
{
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(s != NULL, "create drain scheduler");
    atomic_store(&s_drain_count, 0);
    for (int i = 0; i < DRAIN_N; i++) {
        cogo_go_opts o = {0};
        o.scheduler = s;
        CHECK(cogo_go_with(&o, drain_task, NULL) != 0, "queue drain task");
    }
    ctl_arg ca = {0};
    cogo_th_t cth;
    ca.s = s;
    ca.wait_running = 1;
    ca.delay_ms = 0;
    start_controller(&cth, &ca);

    cogo_result r = cogo_scheduler_start_here(s, 1, 1);
    CHECK(r == COGO_OK, "start_here drain returns OK");
    CHECK(atomic_load(&s_drain_count) == DRAIN_N,
          "immediate stop still drained all queued tasks");
    TH_JOIN(&cth);
    CHECK(ca.stop_ret == COGO_OK, "drain controller stop OK");
}

/* ---------------------------------------------------------------- */
/* 3b. stop while a task is suspended on a timer: stop waits for    */
/*     worker 0 to wake it, finish and drain; caller returns after  */
/* ---------------------------------------------------------------- */

static atomic_int s_sleep_done;

static cogo_result sleeping_task(void *p)
{
    (void)p;
    cogo_result r = cogo_sleep_ms(40);
    if (r == COGO_OK) {
        atomic_store(&s_sleep_done, 1);
    }
    return COGO_OK;
}

static void test_stop_waits_timer_drain(void)
{
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(s != NULL, "create sleep scheduler");
    atomic_store(&s_sleep_done, 0);
    cogo_go_opts o = {0};
    o.scheduler = s;
    CHECK(cogo_go_with(&o, sleeping_task, NULL) != 0, "queue sleeping task");

    ctl_arg ca = {0};
    cogo_th_t cth;
    ca.s = s;
    ca.wait_running = 1;
    ca.delay_ms = 0;
    start_controller(&cth, &ca);

    double t0 = now_ms();
    cogo_result r = cogo_scheduler_start_here(s, 1, 1);
    double dt = now_ms() - t0;
    CHECK(r == COGO_OK, "start_here with sleeping task returns OK");
    CHECK(dt >= 25.0, "stop waited for worker 0 to wake and drain");
    CHECK(atomic_load(&s_sleep_done) == 1,
          "suspended task finished after stop was requested");
    TH_JOIN(&cth);
    CHECK(ca.stop_ret == COGO_OK, "sleep drain controller stop OK");
}

/* ---------------------------------------------------------------- */
/* 3c. stop called from a coroutine on worker 0 itself (self path)  */
/* ---------------------------------------------------------------- */

static atomic_int s_self_stop_ret;

static cogo_result self_stop_task(void *p)
{
    cogo_scheduler *s = (cogo_scheduler *)p;
    cogo_result r = cogo_scheduler_stop(s);
    atomic_store(&s_self_stop_ret, (int)r);
    return COGO_OK;
}

static void test_stop_from_worker0_task(void)
{
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(s != NULL, "create self-stop scheduler");
    cogo_go_opts o = {0};
    o.scheduler = s;
    atomic_store(&s_self_stop_ret, -1);
    CHECK(cogo_go_with(&o, self_stop_task, s) != 0, "queue self-stop task");
    cogo_result r = cogo_scheduler_start_here(s, 1, 1);
    CHECK(r == COGO_OK, "start_here self-stop returns OK");
    CHECK(atomic_load(&s_self_stop_ret) == COGO_OK,
          "stop from worker0 coroutine returned OK");
    CHECK(!cogo_scheduler_is_running(s), "self-stopped scheduler not running");
    CHECK(!cogo_is_coroutine(), "caller plain after self-stop return");
}

/* ---------------------------------------------------------------- */
/* 4. rejection: inside coroutine and already-running scheduler     */
/* ---------------------------------------------------------------- */

static atomic_int s_reject_done;
static atomic_int s_reject_here_from_coro;
static atomic_int s_reject_start_here_from_coro;

static cogo_result reject_task(void *p)
{
    (void)p;
    cogo_result r1 = cogo_scheduler_start_here(cogo_default_scheduler(), 1, 1);
    cogo_result r2 = cogo_start_here(1, 0, NULL);
    atomic_store(&s_reject_here_from_coro, (int)r1);
    atomic_store(&s_reject_start_here_from_coro, (int)r2);
    atomic_store(&s_reject_done, 1);
    return COGO_OK;
}

static void test_rejections(void)
{
    cogo_scheduler *s = cogo_scheduler_create();
    CHECK(s != NULL, "create reject scheduler");
    CHECK(cogo_scheduler_start(s, 1, 0) == COGO_OK,
          "normal start for rejection test");
    cogo_go_opts o = {0};
    o.scheduler = s;
    atomic_store(&s_reject_done, 0);
    CHECK(cogo_go_with(&o, reject_task, NULL) != 0, "queue reject task");
    CHECK(poll_cond(NULL, &s_reject_done, 1, 2000),
          "reject task completed (start_here did not block inside coro)");
    CHECK(atomic_load(&s_reject_here_from_coro) == COGO_EBADSTATE,
          "scheduler_start_here inside coroutine = EBADSTATE");
    CHECK(atomic_load(&s_reject_start_here_from_coro) == COGO_EBADSTATE,
          "cogo_start_here inside coroutine = EBADSTATE");
    CHECK(cogo_scheduler_start_here(s, 1, 0) == COGO_EBADSTATE,
          "start_here on already-running scheduler = EBADSTATE");
    CHECK(cogo_scheduler_stop(s) == COGO_OK, "stop reject scheduler");

    CHECK(cogo_scheduler_start_here(NULL, 1, 0) == COGO_EINVAL,
          "start_here(NULL scheduler) = EINVAL");
}

/* ---------------------------------------------------------------- */
/* 5. default scheduler: cogo_start_here + cores_out + shutdown     */
/* ---------------------------------------------------------------- */

typedef struct {
    int idx;
    atomic_int *completed;
    uint64_t *tids;
} def_ctx;

static cogo_result def_task(void *p)
{
    def_ctx *c = (def_ctx *)p;
    c->tids[c->idx] = thread_id_u64();
    cogo_yield();
    atomic_fetch_add(c->completed, 1);
    return COGO_OK;
}

static void test_default_start_here(void)
{
    atomic_int completed = 0;
    def_ctx ctx[BASIC_N];
    uint64_t tids[BASIC_N];
    memset(tids, 0, sizeof tids);
    for (int i = 0; i < BASIC_N; i++) {
        ctx[i].idx = i;
        ctx[i].completed = &completed;
        ctx[i].tids = tids;
        CHECK(cogo_go(def_task, &ctx[i]) != 0, "queue default task");
    }

    ctl_arg ca = {0};
    cogo_th_t cth;
    ca.s = cogo_default_scheduler();
    ca.completed = &completed;
    ca.target = BASIC_N;
    ca.delay_ms = 40;
    start_controller(&cth, &ca);

    int cores = -1;
    uint64_t caller_tid = thread_id_u64();
    cogo_result r = cogo_start_here(1, 0, &cores);
    CHECK(r == COGO_OK, "cogo_start_here default returns OK");
    CHECK(cores == 1, "cores_out reports 1 worker incl caller");
    CHECK(atomic_load(&completed) == BASIC_N, "default tasks all ran");
    int on_caller = 0;
    for (int i = 0; i < BASIC_N; i++) {
        if (tids[i] == caller_tid) {
            on_caller++;
        }
    }
    CHECK(on_caller == BASIC_N,
          "default start_here ran tasks on caller thread");
    TH_JOIN(&cth);
    CHECK(ca.stop_ret == COGO_OK, "default controller stop OK");

    CHECK(cogo_start(1, 0, NULL) == COGO_EBADSTATE,
          "default already stopped after start_here");
    CHECK(cogo_shutdown() == COGO_OK, "shutdown after default start_here");
}

int main(void)
{
    double t0 = now_ms();
    printf("== cogo scheduler start_here smoke ==\n");
    fflush(stdout);

    printf("  [test] single worker on caller thread\n");
    test_single_worker();
    printf("  [test] multi worker incl caller\n");
    test_multi_worker();
    printf("  [test] immediate stop drains\n");
    test_immediate_stop_drains();
    printf("  [test] stop waits suspended timer task\n");
    test_stop_waits_timer_drain();
    printf("  [test] stop from worker0 coroutine\n");
    test_stop_from_worker0_task();
    printf("  [test] context/state rejections\n");
    test_rejections();
    printf("  [test] default cogo_start_here + shutdown\n");
    test_default_start_here();

    double dt = now_ms() - t0;
    printf("== %s (%d failures) in %.1f ms ==\n",
           g_fail ? "FAILED" : "ALL PASSED", g_fail, dt);
    return g_fail ? 1 : 0;
}
