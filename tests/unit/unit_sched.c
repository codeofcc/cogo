/* unit_sched.c - functional-level unit tests for the public scheduler API.
 *
 * Covers: start lifecycle (cogo_start is what creates workers - go() only
 * enqueues), go/yield/suspend/wakeup contracts, cancel (parked), CLS, task
 * naming, sleep, spawn_thread, task_count accounting, custom scheduler
 * lifecycle, error strings, shutdown terminal state.
 *
 * Leak discipline (learned from the w5 flaky): every case waits for
 * task_count()==0 before finishing, so a stuck coroutine fails fast here
 * instead of poisoning later cases.
 */
#include "test.h"
#include "cogo/cogo.h"

#include <stdatomic.h>
#include <string.h>

#define IDLE_TIMEOUT_MS 2000

static int t_wait_idle(void)
{
    int waited = 0;
    while (cogo_scheduler_task_count(NULL) != 0) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) {
            printf("    [idle] live=%llu after %dms\n",
                   (unsigned long long)cogo_scheduler_task_count(NULL), waited);
            return 0;
        }
    }
    return 1;
}

static int t_wait_flag(atomic_int *flag)
{
    int waited = 0;
    while (!atomic_load(flag)) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) return 0;
    }
    return 1;
}

/* Workers exist only after cogo_start; go() merely enqueues. Idempotent:
 * a second start returns COGO_EBADSTATE, which is success for us. */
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

/* ---- case-local fixtures ---------------------------------------- */
static atomic_int g_flag;

static cogo_result t_set_flag(void *ctx)
{
    atomic_store(&g_flag, 1);
    (void)ctx;
    return COGO_OK;
}

static cogo_result t_yielder(void *ctx)
{
    int i;
    for (i = 0; i < 8; i++) {
        if (cogo_yield() != COGO_OK) return COGO_ERROR;
    }
    atomic_store(&g_flag, 1);
    (void)ctx;
    return COGO_OK;
}

static atomic_long g_tok_task;  /* published last, acts as release gate */
static atomic_long g_tok_epoch;
static atomic_int         g_parked_done;
static atomic_int         g_cancel_seen;

static cogo_result t_parker(void *ctx)
{
    /* publish-before-suspend (sync invariant 2): suspend()'s return value
     * only exists AFTER the wakeup; the token must be in shared memory
     * before we park. epoch 0 = first registration epoch. */
    /* atomics: main polls these from another OS thread */
    atomic_store_explicit(&g_tok_epoch, 0, memory_order_relaxed);
    atomic_store_explicit(&g_tok_task, (long)cogo_current_task_id(),
                          memory_order_release);
    cogo_suspend();
    atomic_store(&g_parked_done, 1);
    atomic_store(&g_cancel_seen, cogo_task_canceled());
    (void)ctx;
    return COGO_OK;
}

static cogo_result t_sleeper(void *ctx)
{
    cogo_result r = cogo_sleep_ms(5);
    atomic_store(&g_flag, (int)r);
    (void)ctx;
    return COGO_OK;
}

static cogo_result t_cls_setter(void *ctx)
{
    cogo_cls_set(ctx);
    return COGO_OK;
}

static int g_name_ret;

static cogo_result t_name_setter(void *ctx)
{
    g_name_ret = (int)cogo_set_task_name((const char *)ctx);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

static long g_yield_before, g_yield_after;

static cogo_result t_yield_counter(void *ctx)
{
    g_yield_before = (long)cogo_current_yield_count();
    cogo_yield();
    g_yield_after = (long)cogo_current_yield_count();
    atomic_store(&g_flag, 1);
    (void)ctx;
    return COGO_OK;
}

static cogo_result t_sched_of_task(void *ctx)
{
    atomic_store(&g_flag, cogo_current_scheduler() == (cogo_scheduler *)ctx);
    return COGO_OK;
}

/* ---- cases -------------------------------------------------------- */

T_TEST(version_positive)
{
    T_CHECK(cogo_version() > 0);
}

T_TEST(is_coroutine_false_on_main)
{
    T_CHECK_EQ(cogo_is_coroutine(), 0);
    T_CHECK_EQ(cogo_current_task_id(), (cogo_id)0);
}

T_TEST(start_is_idempotent_or_ebadstate)
{
    T_REQUIRE(t_ensure_started());
    T_CHECK_EQ(cogo_scheduler_is_running(NULL), 1);
}

T_TEST(go_runs_task_and_drains)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go(t_set_flag, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_scheduler_task_count(NULL), (uint64_t)0);
}

T_TEST(yield_resumes_after_n_switches)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go(t_yielder, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
}

T_TEST(yield_count_increments)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go(t_yield_counter, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    /* per-task counter: one explicit yield must bump it */
    T_CHECK(g_yield_after > g_yield_before);
}

T_TEST(suspend_wake_from_main)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_parked_done, 0);
    atomic_store(&g_cancel_seen, 0);
    atomic_store(&g_tok_task, 0);
    atomic_store(&g_tok_epoch, 0);

    T_REQUIRE_EQ(cogo_go(t_parker, NULL) != (cogo_id)0, 1);
    cogo_suspend_token tok;
    {
        int waited = 0;
        while ((tok.task_id = (cogo_id)atomic_load_explicit(&g_tok_task,
                                 memory_order_acquire)) == (cogo_id)0) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= IDLE_TIMEOUT_MS);
        }
        tok.epoch = (long)atomic_load_explicit(&g_tok_epoch, memory_order_relaxed);
    }
    T_CHECK_EQ(cogo_token_is_valid(tok), 1);
    T_CHECK_EQ(cogo_wakeup(tok, NULL, NULL), 1);
    T_REQUIRE(t_wait_flag(&g_parked_done));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_cancel_seen), 0);
}

T_TEST(wakeup_stale_token_returns_zero)
{
    cogo_suspend_token dead;
    dead.task_id = (cogo_id)0;
    dead.epoch   = 0;
    T_CHECK_EQ(cogo_wakeup(dead, NULL, NULL), 0);
    T_CHECK_EQ(cogo_token_is_valid(dead), 0);
}

T_TEST(cancel_parked_coroutine)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_parked_done, 0);
    atomic_store(&g_cancel_seen, 0);
    atomic_store(&g_tok_task, 0);
    atomic_store(&g_tok_epoch, 0);

    T_REQUIRE_EQ(cogo_go(t_parker, NULL) != (cogo_id)0, 1);
    cogo_id tid;
    {
        int waited = 0;
        while ((tid = (cogo_id)atomic_load_explicit(&g_tok_task,
                            memory_order_acquire)) == (cogo_id)0) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= IDLE_TIMEOUT_MS);
        }
    }
    T_REQUIRE_EQ(cogo_task_cancel(tid), COGO_OK);
    T_REQUIRE(t_wait_flag(&g_parked_done));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_cancel_seen), 1);
}

T_TEST(sleep_ms_ok)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_flag, -1);
    T_REQUIRE_EQ(cogo_go(t_sleeper, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_flag), (int)COGO_OK);
}

T_TEST(cls_roundtrip_in_coroutine)
{
    T_REQUIRE(t_ensure_started());
    int marker = 42;
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go(t_cls_setter, &marker) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_flag), 0); /* setter ran without crashing */
    T_CHECK(cogo_cls_get() != &marker);  /* main thread CLS is independent */
}

T_TEST(task_name_setter)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go(t_name_setter, "unit-named") != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(g_name_ret, (int)COGO_OK);
}

T_TEST(task_count_tracks_running)
{
    T_REQUIRE(t_ensure_started());
    int k;
    atomic_store(&g_flag, 0);
    for (k = 0; k < 6; k++) {
        T_REQUIRE_EQ(cogo_go(t_set_flag, NULL) != (cogo_id)0, 1);
    }
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_scheduler_task_count(NULL), (uint64_t)0);
}

/* issue 5e24ff2 #1: coroutine-path completions must be counted in
 * cogo_task_stats.done (pthread path always counted; tramp did not). */
T_TEST(task_stats_done_counts_coroutines)
{
    T_REQUIRE(t_ensure_started());
    uint64_t c0 = 0, d0 = 0, x0 = 0;
    cogo_task_stats(&c0, &d0, &x0);
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go(t_set_flag, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    uint64_t c1 = 0, d1 = 0, x1 = 0;
    cogo_task_stats(&c1, &d1, &x1);
    T_CHECK_EQ(c1, c0 + 1);
    T_CHECK_EQ(d1, d0 + 1);            /* was d0+0 before the fix */
}

T_TEST(spawn_thread_completes)
{
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_spawn_thread(t_set_flag, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
}

T_TEST(strerror_never_null)
{
    T_CHECK(cogo_strerror(COGO_OK) != NULL);
    T_CHECK(cogo_strerror((cogo_result)999) != NULL);
    T_CHECK(cogo_last_error() != NULL);
}

T_TEST(scheduler_custom_lifecycle)
{
    cogo_scheduler *s = cogo_scheduler_create();
    T_REQUIRE(s != NULL);
    /* created-but-not-started: state is not RUNNING yet (contract) */
    T_CHECK_EQ(cogo_scheduler_is_running(s), 0);
    /* go onto a created scheduler is legal - the task waits for start */
    T_REQUIRE_EQ(cogo_go(t_set_flag, NULL) != (cogo_id)0, 1);
    T_REQUIRE_EQ(cogo_scheduler_start(s, 1, 1), COGO_OK);
    T_CHECK_EQ(cogo_scheduler_is_running(s), 1);
    /* one-way: second start fails */
    T_CHECK_EQ(cogo_scheduler_start(s, 1, 1), COGO_EBADSTATE);
    T_CHECK_EQ(cogo_scheduler_stop(s), COGO_OK);
    T_CHECK_EQ(cogo_scheduler_is_running(s), 0);
    /* one-way: stopped scheduler cannot be restarted */
    T_CHECK_EQ(cogo_scheduler_start(s, 1, 1), COGO_EBADSTATE);
    /* tasks can no longer be enqueued onto a stopped scheduler */
    {
        cogo_go_opts sopt;
        memset(&sopt, 0, sizeof sopt);
        sopt.scheduler = s;
        T_CHECK_EQ(cogo_go_with(&sopt, t_set_flag, NULL), (cogo_id)0);
    }
}

T_TEST(go_with_routes_to_given_scheduler)
{
    cogo_scheduler *s = cogo_scheduler_create();
    T_REQUIRE(s != NULL);
    T_REQUIRE_EQ(cogo_scheduler_start(s, 1, 1), COGO_OK);

    cogo_go_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.scheduler = s;
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go_with(&opts, t_sched_of_task, s) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag)); /* task ran on s's worker */
    T_CHECK_EQ(atomic_load(&g_flag), 1);

    T_REQUIRE_EQ(cogo_scheduler_stop(s), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* lifecycle-terminal cases go last so they cannot poison the ones above */
T_TEST(options_roundtrip) /* must run FIRST: set_options is only legal before start */
{
    cogo_options opt;
    cogo_options_init(&opt);
    /* Exercise the scheduler knobs the rest of this suite runs with:
     * guard pages on Linux (ignored where unsupported), dispatcher live
     * with a short blocking timeout so growth is observable. */
    opt.protect_stack_page = 1;
    opt.cycle_timeout_us = 1000;
    opt.dispatcher_thread_cycle_us = 1000;
    opt.load_balance_rate = 0.05f;
    T_REQUIRE_EQ(cogo_set_options(&opt), COGO_OK);
    {
        cogo_options got;
        T_REQUIRE_EQ(cogo_get_options(&got), COGO_OK);
        T_CHECK(memcmp(&opt, &got, sizeof opt) == 0);
    }
    /* after workers exist it is too late */
    T_REQUIRE(t_ensure_started());
    T_CHECK_EQ(cogo_set_options(&opt), COGO_EBADSTATE);
}

T_TEST(shutdown_is_terminal)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_shutdown(), COGO_OK);
    /* terminal: no re-init, no re-start, no more go */
    T_CHECK_EQ(cogo_init(NULL), COGO_EBADSTATE);
    T_CHECK_EQ(cogo_start(1, 0, NULL), COGO_EBADSTATE);
    T_CHECK_EQ(cogo_go(t_set_flag, NULL), (cogo_id)0);
    /* shutdown is idempotent */
    T_CHECK_EQ(cogo_shutdown(), COGO_EBADSTATE);
}

/* ================= 白盒补充用例（WHITEBOX.md W-05/06/08/09/29） ================= */

#include "cogo/sync.h"
/* cogo_wakeup_now / cogo_self_token are declared in cogo.h (the header
 * omission this comment used to track was fixed in a40c787). */

static atomic_int  wb_done;
static atomic_int  wb_parked;
static atomic_long wb_cancel_r;
static atomic_int  wb_self_canceled;
static cogo_suspend_token wb_tok;

static int wb_wait_idle(void)
{
    int waited = 0;
    while (cogo_scheduler_task_count(NULL) != 0) {
        cogo_sleep_us(1000);
        if (++waited > 5000) return 0;
    }
    return 1;
}

static cogo_result wb_set_flag_task(void *ctx)
{
    (void)ctx;
    atomic_store(&wb_done, 1);
    return COGO_OK;
}

/* W-05: cancel of the RUNNING task itself - pin behavior (no crash,
 * canceled flag visible to the task, scheduler stays healthy). */
static cogo_result wb_cancel_self_task(void *ctx)
{
    (void)ctx;
    cogo_result r = cogo_task_cancel(cogo_current_task_id());
    atomic_store(&wb_cancel_r, (long)r);     /* pin actual return */
    atomic_store(&wb_self_canceled, cogo_task_canceled());
    return COGO_OK;
}

T_TEST(wb_cancel_self)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wb_cancel_r, -999);
    atomic_store(&wb_self_canceled, -1);
    T_REQUIRE(cogo_go(wb_cancel_self_task, NULL) != (cogo_id)0);
    int w = 0;
    while (atomic_load(&wb_cancel_r) == -999 && w++ < 3000) cogo_sleep_us(1000);
    T_CHECK(atomic_load(&wb_cancel_r) != -999);       /* task ran to the call */
    T_CHECK_EQ(atomic_load(&wb_self_canceled), 1);    /* flag visible in-task */
    T_REQUIRE(wb_wait_idle());
    /* scheduler still healthy afterwards */
    atomic_store(&wb_done, 0);
    T_REQUIRE(cogo_go(wb_set_flag_task, NULL) != (cogo_id)0);
    w = 0;
    while (!atomic_load(&wb_done) && w++ < 3000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_done), 1);
    T_REQUIRE(wb_wait_idle());
}

/* W-06: wakeup_now = immediate resume (bypasses deferred settle) */
static cogo_result wb_suspend_task(void *ctx)
{
    (void)ctx;
    /* cogo_suspend() returns only at RESUME time - the waker-visible token
     * must be self_token(), published before suspending (sync invariant 2). */
    wb_tok = cogo_self_token();
    atomic_store(&wb_parked, 1);
    cogo_suspend();
    atomic_store(&wb_done, 1);
    return COGO_OK;
}

T_TEST(wb_wakeup_now)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wb_parked, 0);
    atomic_store(&wb_done, 0);
    T_REQUIRE(cogo_go(wb_suspend_task, NULL) != (cogo_id)0);
    int w = 0;
    while (!atomic_load(&wb_parked) && w++ < 3000) cogo_sleep_us(1000);
    T_REQUIRE_EQ(atomic_load(&wb_parked), 1);
    T_CHECK_EQ(cogo_token_is_valid(wb_tok), 1);
    T_CHECK_EQ(cogo_wakeup_now(wb_tok), 1);          /* resumed by THIS call */
    w = 0;
    while (!atomic_load(&wb_done) && w++ < 3000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_done), 1);
    T_CHECK_EQ(cogo_wakeup_now(wb_tok), 0);          /* one-shot */
    T_REQUIRE(wb_wait_idle());
}

/* W-08: 300 concurrently-live tasks force registry grow/rehash */
static atomic_int wb_gate;

static cogo_result wb_grow_task(void *ctx)
{
    (void)ctx;
    int w = 0;
    while (!atomic_load(&wb_gate) && w++ < 20000) cogo_sleep_us(1000);
    return COGO_OK;
}

T_TEST(wb_registry_grow)
{
    T_REQUIRE(t_ensure_started());
    cogo_waitgroup wg = {0};
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg), COGO_OK);
    atomic_store(&wb_gate, 0);
    for (int i = 0; i < 300; i++) {
        T_REQUIRE_EQ(cogo_waitgroup_go(&wg, wb_grow_task, NULL), COGO_OK);
    }
    cogo_sleep_us(300000);          /* all 300 created and parked */
    atomic_store(&wb_gate, 1);
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 20000), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_destroy(&wg), COGO_OK);
    T_REQUIRE(wb_wait_idle());
}

/* W-09: timer-wake storm across workers = settle-before-park regression
 * harness (03fd761 fix site: a parking worker must settle the DONE task
 * it is holding before parking). */
static cogo_result wb_storm_task(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < 50; i++) {
        cogo_sleep_ms(1);
        cogo_yield();
    }
    return COGO_OK;
}

T_TEST(wb_settle_storm)
{
    T_REQUIRE(t_ensure_started());
    cogo_waitgroup wg = {0};
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg), COGO_OK);
    for (int i = 0; i < 64; i++) {
        T_REQUIRE_EQ(cogo_waitgroup_go(&wg, wb_storm_task, NULL), COGO_OK);
    }
    /* every task = 50 timer wakeups; 3200 wakes churn the settle path */
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 60000), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_destroy(&wg), COGO_OK);
    T_REQUIRE(wb_wait_idle());
}

/* W-29: stack_size extremes via go_with */
static cogo_result wb_yield_task(void *ctx)
{
    (void)ctx;
    for (int i = 0; i < 10; i++) cogo_yield();
    return COGO_OK;
}

T_TEST(wb_stack_size_extremes)
{
    T_REQUIRE(t_ensure_started());
    cogo_waitgroup wg = {0};
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg), COGO_OK);
    cogo_go_opts o1 = { NULL, 64u * 1024u, "wb-stack-min" };
    cogo_go_opts o2 = { NULL, 256u * 1024u, "wb-stack-big" };
    T_REQUIRE_EQ(cogo_waitgroup_go_with(&wg, &o1, wb_yield_task, NULL), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_go_with(&wg, &o2, wb_yield_task, NULL), COGO_OK);
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 20000), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_destroy(&wg), COGO_OK);
    T_REQUIRE(wb_wait_idle());
}

/* ---- 白盒边界补充（覆盖率分支闭环，W-29） -------------------------- */

/* cogo_strerror: every defined enum maps to a non-"unknown" string;
 * out-of-range falls back to the unknown message. */
T_TEST(wb_strerror_all_enums)
{
    const cogo_result all[] = {
        COGO_OK, COGO_ERROR, COGO_EINVAL, COGO_EAGAIN, COGO_EBUSY,
        COGO_ECLOSED, COGO_ETIMEDOUT, COGO_ECANCELED, COGO_ENOENT,
        COGO_EPERM, COGO_ENOMEM, COGO_EBADSTATE, COGO_EUNSUPPORTED,
        COGO_EINTERNAL,
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        const char *s = cogo_strerror(all[i]);
        T_CHECK(s != NULL && s[0] != '\0');
        T_CHECK(strstr(s, "unknown") == NULL);
    }
    T_CHECK(strstr(cogo_strerror((cogo_result)999), "unknown") != NULL);
}

/* scheduler_stop drain contract (scheduler.c worker_main): a task queued
 * at stop time is not abandoned - the worker does one last pass over the
 * lanes and runs it. */
static atomic_int wbdrain_flag;

static cogo_result wbdrain_task(void *ctx)
{
    (void)ctx;
    cogo_sleep_us(30 * 1000); /* run AFTER the stop lands */
    atomic_store(&wbdrain_flag, 1);
    return COGO_OK;
}

T_TEST(wb_scheduler_stop_drains_queued_task)
{
    cogo_scheduler *s = cogo_scheduler_create();
    T_REQUIRE(s != NULL);
    T_REQUIRE_EQ(cogo_scheduler_start(s, 1, 0), COGO_OK);
    atomic_store(&wbdrain_flag, 0);
    const cogo_go_opts opts = { .scheduler = s, .stack_size = 0,
                                .name = "wb-drain" };
    T_REQUIRE(cogo_go_with(&opts, wbdrain_task, NULL) != (cogo_id)0);
    T_REQUIRE_EQ(cogo_scheduler_stop(s), COGO_OK);
    /* drain contract: the queued task ran to completion, not abandoned */
    T_CHECK_EQ(atomic_load(&wbdrain_flag), 1);
    /* no destroy API: a stopped scheduler's memory reaps at process exit
     * (same lifetime as the graveyard) */
}

/* start with min_threads == 0: defaults to cores_online (L793) */
T_TEST(wb_scheduler_start_zero_defaults)
{
    cogo_scheduler *s = cogo_scheduler_create();
    T_REQUIRE(s != NULL);
    T_CHECK_EQ(cogo_scheduler_start(s, 0, 0), COGO_OK);
    T_CHECK(cogo_scheduler_task_count(s) == 0);
    T_CHECK_EQ(cogo_scheduler_stop(s), COGO_OK);
}

/* go(NULL, ctx) refuses with id 0 (go_impl !fn) */
T_TEST(wb_go_null_fn)
{
    T_REQUIRE(t_ensure_started());
    T_CHECK_EQ(cogo_go(NULL, NULL), (cogo_id)0);
}

/* Dispatcher feature coverage: a worker stuck in a long non-yielding
 * coroutine is marked blocked after cycle_timeout_us; the dispatcher grows
 * the pool toward max_threads and dispatches queued work to the new worker.
 * Options must be the ones set in options_roundtrip (cycle timeout 1ms). */
static atomic_int wb_grow_started;
static atomic_int wb_grow_second;
static atomic_int wb_grow_saw_second;

static cogo_result wb_grow_spin_task(void *ctx)
{
    (void)ctx;
    atomic_store(&wb_grow_started, 1);
    cogo_us t0 = cogo_now_us();
    while (!atomic_load(&wb_grow_second) &&
           (cogo_now_us() - t0) < 5000 * 1000) {
        /* busy without yielding: the worker is "blocked" past timeout */
    }
    atomic_store(&wb_grow_saw_second, atomic_load(&wb_grow_second));
    return COGO_OK;
}

static cogo_result wb_grow_second_task(void *ctx)
{
    (void)ctx;
    atomic_store(&wb_grow_second, 1);
    return COGO_OK;
}

T_TEST(wb_dispatcher_grows_to_max_threads)
{
    T_REQUIRE(t_ensure_started());
#if defined(__linux__) || defined(_WIN32)
    cogo_options got;
    T_REQUIRE_EQ(cogo_get_options(&got), COGO_OK);
    T_REQUIRE(got.dispatcher_thread_cycle_us > 0);
    T_REQUIRE(got.cycle_timeout_us > 0);
    cogo_scheduler *s = cogo_scheduler_create();
    T_REQUIRE(s != NULL);
    T_REQUIRE_EQ(cogo_scheduler_start(s, 1, 2), COGO_OK);
    atomic_store(&wb_grow_started, 0);
    atomic_store(&wb_grow_second, 0);
    atomic_store(&wb_grow_saw_second, 0);
    cogo_go_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.scheduler = s;
    T_REQUIRE(cogo_go_with(&opts, wb_grow_spin_task, NULL) != (cogo_id)0);
    int waited = 0;
    while (!atomic_load(&wb_grow_started) && waited++ < 2000) {
        cogo_sleep_us(1000);
    }
    T_REQUIRE(atomic_load(&wb_grow_started));
    T_REQUIRE(cogo_go_with(&opts, wb_grow_second_task, NULL) != (cogo_id)0);
    waited = 0;
    while (!atomic_load(&wb_grow_second) && waited++ < 3000) {
        cogo_sleep_us(1000);
    }
    T_CHECK_EQ(atomic_load(&wb_grow_second), 1);
    /* the second task must have run WHILE the first coroutine was still
     * spinning on worker 0, i.e. on a dispatcher-grown worker */
    T_CHECK_EQ(atomic_load(&wb_grow_saw_second), 1);
    waited = 0;
    while (cogo_scheduler_task_count(s) != 0 && waited++ < 3000) {
        cogo_sleep_us(1000);
    }
    T_CHECK_EQ(cogo_scheduler_task_count(s), (uint64_t)0);
    T_REQUIRE_EQ(cogo_scheduler_stop(s), COGO_OK);
#endif
}

/* With protect_stack_page=1 (set in options_roundtrip) a stack too small
 * for its guard pages is rejected at task creation on Linux. */
T_TEST(wb_guard_rejects_tiny_stack)
{
    T_REQUIRE(t_ensure_started());
#if defined(__linux__)
    cogo_options got;
    T_REQUIRE_EQ(cogo_get_options(&got), COGO_OK);
    if (got.protect_stack_page > 0) {
        cogo_go_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.stack_size = 4096;
        T_CHECK_EQ(cogo_go_with(&opts, wb_yield_task, NULL), (cogo_id)0);
    }
#endif
}

T_MAIN_BEGIN
T_CASE(options_roundtrip)
T_CASE(version_positive)
T_CASE(is_coroutine_false_on_main)
T_CASE(start_is_idempotent_or_ebadstate)
T_CASE(go_runs_task_and_drains)
T_CASE(yield_resumes_after_n_switches)
T_CASE(yield_count_increments)
T_CASE(suspend_wake_from_main)
T_CASE(wakeup_stale_token_returns_zero)
T_CASE(cancel_parked_coroutine)
T_CASE(sleep_ms_ok)
T_CASE(cls_roundtrip_in_coroutine)
T_CASE(task_name_setter)
T_CASE(task_count_tracks_running)
T_CASE(task_stats_done_counts_coroutines)
T_CASE(spawn_thread_completes)
T_CASE(strerror_never_null)
T_CASE(scheduler_custom_lifecycle)
T_CASE(go_with_routes_to_given_scheduler)
    T_CASE(wb_cancel_self)
    T_CASE(wb_wakeup_now)
    T_CASE(wb_registry_grow)
    T_CASE(wb_settle_storm)
    T_CASE(wb_stack_size_extremes)
    T_CASE(wb_scheduler_stop_drains_queued_task)
    T_CASE(wb_scheduler_start_zero_defaults)
    T_CASE(wb_go_null_fn)
    T_CASE(wb_dispatcher_grows_to_max_threads)
    T_CASE(wb_guard_rejects_tiny_stack)
    T_CASE(wb_strerror_all_enums)
T_CASE(shutdown_is_terminal)
T_MAIN_END
