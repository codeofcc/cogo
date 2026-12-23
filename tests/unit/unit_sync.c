/* unit_sync.c - functional-level unit tests for sync primitives:
 * mutex, cond, waitgroup, once, rwmutex (sync.h).
 *
 * Contracts locked here:
 *   mutex_lock from a coroutine suspends instead of spinning the worker;
 *   cond notify_one wakes exactly one parked waiter;
 *   wg waits until every cogo_waitgroup_go task finishes;
 *   once_run runs the body exactly once.
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/sync.h"
#include "cogo/netio.h"

#include <stdatomic.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#include <windows.h>
#else
#include <pthread.h>
#endif

#define IDLE_TIMEOUT_MS 2000

/* check helper usable inside coroutines (records via return, no longjmp) */
#define T_REQUIRE_C(c) do { if (!(c)) { return COGO_ERROR; } } while (0)

static atomic_int  g_flag;
static atomic_long g_val;
static atomic_long g_ret;
static atomic_int  g_workers_done;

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

/* ---- mutex ---------------------------------------------------------- */

static cogo_mutex g_mtx;
static atomic_int g_mtx_cs;      /* critical-section occupancy flag */

static cogo_result t_mtx_hammer(void *ctx)
{
    (void)ctx;
    int i;
    for (i = 0; i < 200; i++) {
        T_REQUIRE_C(cogo_mutex_lock(&g_mtx) == COGO_OK);
        if (atomic_fetch_add(&g_mtx_cs, 1) != 0) {
            atomic_store(&g_flag, 0); /* mutual exclusion violated */
            atomic_fetch_sub(&g_mtx_cs, 1);
            cogo_mutex_unlock(&g_mtx);
            return COGO_ERROR;
        }
        cogo_yield();
        atomic_fetch_sub(&g_mtx_cs, 1);
        cogo_mutex_unlock(&g_mtx);
    }
    atomic_fetch_add(&g_workers_done, 1);
    if (atomic_load(&g_workers_done) == 3) atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(mutex_lock_unlock_try)
{
    T_CHECK_EQ(cogo_mutex_init(&g_mtx), COGO_OK);
    T_CHECK_EQ(cogo_mutex_is_locked(&g_mtx), 0);
    T_CHECK_EQ(cogo_mutex_try_lock(&g_mtx), COGO_OK);
    T_CHECK_EQ(cogo_mutex_is_locked(&g_mtx), 1);
    T_CHECK_EQ(cogo_mutex_try_lock(&g_mtx), COGO_EBUSY); /* already held */
    T_CHECK_EQ(cogo_mutex_unlock(&g_mtx), COGO_OK);
    T_CHECK_EQ(cogo_mutex_is_locked(&g_mtx), 0);
    T_CHECK_EQ(cogo_mutex_destroy(&g_mtx), COGO_OK);
}

T_TEST(mutex_exclusion_across_coroutines)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&g_mtx), COGO_OK);
    atomic_store(&g_flag, 0);
    atomic_store(&g_workers_done, 0);
    atomic_store(&g_mtx_cs, 0);
    int k;
    for (k = 0; k < 3; k++) {
        T_REQUIRE_EQ(cogo_go(t_mtx_hammer, NULL) != (cogo_id)0, 1);
    }
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_flag), 1); /* no violation recorded */
    T_CHECK_EQ(cogo_mutex_destroy(&g_mtx), COGO_OK);
}

/* ---- cond ----------------------------------------------------------- */

static cogo_cond g_cond;
static cogo_mutex g_cmtx;

static cogo_result t_cond_waiter(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_mutex_lock(&g_cmtx) == COGO_OK);
    T_REQUIRE_C(cogo_cond_wait(&g_cond, &g_cmtx) == COGO_OK);
    cogo_mutex_unlock(&g_cmtx);
    atomic_fetch_add(&g_val, 1);
    if (atomic_load(&g_val) == 2) atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(cond_notify_all_wakes_waiters)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&g_cmtx), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&g_cond), COGO_OK);
    atomic_store(&g_flag, 0);
    atomic_store(&g_val, 0);

    T_REQUIRE_EQ(cogo_go(t_cond_waiter, NULL) != (cogo_id)0, 1);
    T_REQUIRE_EQ(cogo_go(t_cond_waiter, NULL) != (cogo_id)0, 1);
    {
        int waited = 0;
        while (cogo_cond_waiter_count(&g_cond) < 2) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= IDLE_TIMEOUT_MS);
        }
    }
    T_CHECK_EQ(cogo_cond_notify_all(&g_cond), 2); /* both woken */
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_val), 2);
    T_CHECK_EQ(cogo_cond_destroy(&g_cond), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&g_cmtx), COGO_OK);
}

static int t_cond_false_pred(void *ctx)
{
    (void)ctx;
    return 0;
}

static cogo_result t_cond_timeout_waiter(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_mutex_lock(&g_cmtx) == COGO_OK);
    /* nobody ever notifies: wait_for must return ETIMEDOUT, not hang */
    cogo_result r = cogo_cond_wait_for_ms(&g_cond, &g_cmtx, 50,
                                          t_cond_false_pred, NULL);
    cogo_mutex_unlock(&g_cmtx);
    atomic_store(&g_ret, (long)r);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(cond_wait_for_times_out)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&g_cmtx), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&g_cond), COGO_OK);
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    T_REQUIRE_EQ(cogo_go(t_cond_timeout_waiter, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_ETIMEDOUT); /* timed out, no notify */
    T_CHECK_EQ(cogo_cond_destroy(&g_cond), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&g_cmtx), COGO_OK);
}

static atomic_int g_pred_ready;
static int t_cond_ready_pred(void *ctx)
{
    (void)ctx;
    return atomic_load(&g_pred_ready);
}
static cogo_result t_cond_pred_waiter(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_mutex_lock(&g_cmtx) == COGO_OK);
    cogo_result r = cogo_cond_wait_until(&g_cond, &g_cmtx,
                                         cogo_now_us() + 2000 * 1000,
                                         t_cond_ready_pred, NULL);
    cogo_mutex_unlock(&g_cmtx);
    atomic_store(&g_ret, (long)r);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(cond_wait_pred_until_wakes)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&g_cmtx), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&g_cond), COGO_OK);
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    atomic_store(&g_pred_ready, 0);
    T_REQUIRE_EQ(cogo_go(t_cond_pred_waiter, NULL) != (cogo_id)0, 1);
    {
        int waited = 0;
        while (cogo_cond_waiter_count(&g_cond) < 1) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= IDLE_TIMEOUT_MS);
        }
    }
    T_REQUIRE_EQ(cogo_mutex_lock(&g_cmtx), COGO_OK);
    atomic_store(&g_pred_ready, 1);
    T_CHECK_EQ(cogo_cond_notify_all(&g_cond), 1);
    T_REQUIRE_EQ(cogo_mutex_unlock(&g_cmtx), COGO_OK);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), (long)COGO_OK);
    T_CHECK_EQ(cogo_cond_destroy(&g_cond), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&g_cmtx), COGO_OK);
}

/* ---- waitgroup ------------------------------------------------------ */

static cogo_waitgroup g_wg;
static atomic_int     g_wg_done;

static cogo_result t_wg_task(void *ctx)
{
    (void)ctx;
    cogo_yield();
    atomic_fetch_add(&g_wg_done, 1);
    return COGO_OK;
}

T_TEST(wg_go_waits_for_all)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_waitgroup_init(&g_wg), COGO_OK);
    atomic_store(&g_wg_done, 0);
    int k;
    for (k = 0; k < 5; k++) {
        T_REQUIRE_EQ(cogo_waitgroup_go(&g_wg, t_wg_task, NULL), COGO_OK);
    }
    T_CHECK_EQ(cogo_waitgroup_wait(&g_wg), COGO_OK); /* blocks main in sched */
    T_CHECK_EQ(atomic_load(&g_wg_done), 5);
    /* reuse: another round of 3 */
    for (k = 0; k < 3; k++) {
        T_REQUIRE_EQ(cogo_waitgroup_go(&g_wg, t_wg_task, NULL), COGO_OK);
    }
    T_CHECK_EQ(cogo_waitgroup_wait(&g_wg), COGO_OK);
    T_CHECK_EQ(atomic_load(&g_wg_done), 8);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_waitgroup_destroy(&g_wg), COGO_OK);
}

/* issue 5e24ff2 #2: wait_ms must actually time out (was an
 * EUNSUPPORTED stub) and must return OK when done lands in time. */
static cogo_waitgroup g_wg_ms;
static atomic_int     g_wg_ms_fired;

static cogo_result t_wg_ms_late_done(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_sleep_ms(60) == COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_done(&g_wg_ms), COGO_OK);
    return COGO_OK;
}

T_TEST(wg_wait_ms_times_out)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_waitgroup_init(&g_wg_ms), COGO_OK);
    atomic_store(&g_wg_ms_fired, 0);
    T_REQUIRE_EQ(cogo_waitgroup_add(&g_wg_ms, 1), COGO_OK);
    /* nothing will ever call done: deadline must fire */
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&g_wg_ms, 40), COGO_ETIMEDOUT);
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&g_wg_ms, 0), COGO_ETIMEDOUT);
    T_REQUIRE_EQ(cogo_waitgroup_done(&g_wg_ms), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_destroy(&g_wg_ms), COGO_OK);
}

T_TEST(wg_wait_ms_wakes_on_done)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_waitgroup_init(&g_wg_ms), COGO_OK);
    atomic_store(&g_wg_ms_fired, 0);
    T_REQUIRE_EQ(cogo_waitgroup_add(&g_wg_ms, 1), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_go(&g_wg_ms, t_wg_ms_late_done, NULL),
                 COGO_OK);
    /* done lands ~60ms in; 400ms budget must return OK, not timeout */
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&g_wg_ms, 400), COGO_OK);
    T_CHECK_EQ(atomic_load(&g_wg_ms_fired), 0);
    T_REQUIRE_EQ(cogo_waitgroup_destroy(&g_wg_ms), COGO_OK);
}

/* 2f0870a scheduler-stop join hang: a slow wg task (a ticker outliving
 * the caller's wait_ms timeout) finished after the waitgroup blob's
 * stack frame was gone; the trampoline re-read the dead blob, treated
 * stack garbage as the impl pointer and futex-waited forever on
 * garbage->mu. The trampoline must release through the impl pointer it
 * grabbed while add() held a reference - the blob is never touched
 * again once the task is launched. */
static atomic_int g_wg_blob_fired;

static cogo_result t_wg_blob_slow(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_sleep_ms(120) == COGO_OK);
    atomic_store(&g_wg_blob_fired, 1);
    return COGO_OK;
}

static void t_wg_blob_dead_frame(void)   /* blob (wg) lives only here */
{
    cogo_waitgroup wg = {0};
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_go(&wg, t_wg_blob_slow, NULL), COGO_OK);
    /* timeout while the task is still sleeping: caller returns, the
       blob frame dies, the task's release happens later on the worker */
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 20), COGO_ETIMEDOUT);
}

T_TEST(wg_late_done_outlives_blob)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&g_wg_blob_fired, 0);
    t_wg_blob_dead_frame();              /* returns with task unfinished */
    /* worker must release the task without touching the dead frame */
    int waited = 0;
    while (!atomic_load(&g_wg_blob_fired)) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) T_REQUIRE(0);
    }
    T_REQUIRE(t_wait_idle());
}

/* issues/blob-init-zero-contract: garbage before init() used to be
 * dereferenced as an impl pointer (SEGV on -O2). With the SLOT_MAGIC
 * sentinel, a first word that is not our magic reads as uninitialized
 * and lazy-init rebuilds - a caller that forgot the zero-init still
 * works. One case per blob kind that shares the slot helpers. */
T_TEST(blob_garbage_init_rebuilds)
{
    T_REQUIRE(t_ensure_started());

    cogo_waitgroup wg;
    memset(&wg, 0xAA, sizeof wg);        /* classic stack garbage */
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg), COGO_OK);
    atomic_store(&g_wg_done, 0);
    T_REQUIRE_EQ(cogo_waitgroup_go(&wg, t_wg_task, NULL), COGO_OK);
    T_CHECK_EQ(cogo_waitgroup_wait(&wg), COGO_OK);
    T_CHECK_EQ(atomic_load(&g_wg_done), 1);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_waitgroup_destroy(&wg), COGO_OK);

    cogo_mutex m;
    memset(&m, 0x5A, sizeof m);
    T_REQUIRE_EQ(cogo_mutex_init(&m), COGO_OK);
    T_REQUIRE_EQ(cogo_mutex_lock(&m), COGO_OK);
    T_REQUIRE_EQ(cogo_mutex_unlock(&m), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&m), COGO_OK);

    cogo_cond c;
    memset(&c, 0x5A, sizeof c);
    T_REQUIRE_EQ(cogo_cond_init(&c), COGO_OK);
    T_CHECK_EQ(cogo_cond_destroy(&c), COGO_OK);
}

/* ---- once ----------------------------------------------------------- */

static cogo_once  g_once;
static atomic_int g_once_runs;

static cogo_result t_once_body(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&g_once_runs, 1);
    return COGO_OK;
}

static cogo_result t_once_task(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_once_run(&g_once, t_once_body, NULL) == COGO_OK);
    atomic_fetch_add(&g_val, 1);
    if (atomic_load(&g_val) == 3) atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(once_runs_exactly_once)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_once_init(&g_once), COGO_OK);
    atomic_store(&g_flag, 0);
    atomic_store(&g_val, 0);
    atomic_store(&g_once_runs, 0);
    int k;
    for (k = 0; k < 3; k++) {
        T_REQUIRE_EQ(cogo_go(t_once_task, NULL) != (cogo_id)0, 1);
    }
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_once_runs), 1); /* body ran exactly once */
    T_CHECK_EQ(atomic_load(&g_val), 3);       /* all 3 tasks completed */
}

/* ---- rwmutex -------------------------------------------------------- */

static cogo_rwmutex g_rw;

static cogo_result t_rwlock_holder(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_rwmutex_rlock(&g_rw) == COGO_OK);
    cogo_yield();
    cogo_rwmutex_runlock(&g_rw);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(rwmutex_rlock_wlock)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_rwmutex_init(&g_rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_try_rlock(&g_rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_try_rlock(&g_rw), COGO_OK);  /* readers share */
    T_CHECK_EQ(cogo_rwmutex_try_wlock(&g_rw), COGO_EBUSY);
    T_CHECK_EQ(cogo_rwmutex_runlock(&g_rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_runlock(&g_rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_try_wlock(&g_rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_try_rlock(&g_rw), COGO_EBUSY); /* writer excludes */
    T_CHECK_EQ(cogo_rwmutex_wunlock(&g_rw), COGO_OK);

    /* coroutine path */
    atomic_store(&g_flag, 0);
    T_REQUIRE_EQ(cogo_go(t_rwlock_holder, NULL) != (cogo_id)0, 1);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(cogo_rwmutex_destroy(&g_rw), COGO_OK);
}

/* ---- white-box: error paths, OS-thread contention, waiter-chain ----- */

T_TEST(sync_null_args_reject)
{
    cogo_mutex m;
    memset(&m, 0, sizeof m); /* sync objects must be zero-initialized */
    T_REQUIRE_EQ(cogo_mutex_init(&m), COGO_OK);
    T_CHECK_EQ(cogo_mutex_lock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_unlock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_cond_wait(NULL, &m), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_destroy(&m), COGO_OK);
}

/* OS thread and coroutine contend on one mutex, both directions:
 * co waits on an OS-held lock, then an OS thread waits on a co-held
 * lock (cv_wait) and is released by the coroutine's unlock (cv_signal). */
static cogo_mutex g_wb_mu;
static atomic_long g_wb_seq;
static atomic_long g_os_rc;

static cogo_result t_wb_co_locker(void *ctx)
{
    cogo_mutex *m = ctx;
    T_REQUIRE_C(cogo_mutex_lock(m) == COGO_OK);
    atomic_fetch_add(&g_wb_seq, 1);
    T_REQUIRE_C(cogo_mutex_unlock(m) == COGO_OK);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

#if defined(_WIN32)
static DWORD WINAPI t_wb_os_locker(LPVOID arg)   /* LPTHREAD_START_ROUTINE */
#else
static void *t_wb_os_locker(void *arg)
#endif
{
    (void)arg;
    cogo_result r = cogo_mutex_lock(&g_wb_mu);
    if (r == COGO_OK) {
        atomic_fetch_add(&g_wb_seq, 100); /* big offset: OS went second */
        r = cogo_mutex_unlock(&g_wb_mu);
    }
    atomic_store(&g_os_rc, (long)r);
    return 0;  /* NULL for pthread, 0/DWORD for CreateThread */
}

#if defined(_WIN32)
static HANDLE s_wb_thread;
static int t_wb_spawn(void) { s_wb_thread = CreateThread(NULL, 0, t_wb_os_locker, NULL, 0, NULL); return s_wb_thread != NULL; }
static void t_wb_join(void) { WaitForSingleObject(s_wb_thread, INFINITE); CloseHandle(s_wb_thread); }
#else
static pthread_t s_wb_thread;
static int t_wb_spawn(void) { return pthread_create(&s_wb_thread, NULL, t_wb_os_locker, NULL) == 0; }
static void t_wb_join(void) { pthread_join(s_wb_thread, NULL); }
#endif

T_TEST(sync_mutex_os_thread_contention)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&g_wb_mu), COGO_OK);

    /* direction A: OS thread holds; coroutine suspends on lock until unlock */
    atomic_store(&g_os_rc, -1);
    atomic_store(&g_wb_seq, 0);
    atomic_store(&g_flag, 0);
    T_REQUIRE(t_wb_spawn());
    cogo_sleep_us(50000); /* OS thread now holds the mutex */
    T_REQUIRE_EQ(cogo_go(t_wb_co_locker, &g_wb_mu) != (cogo_id)0, 1);
    cogo_sleep_us(30000); /* coroutine parks on the contended lock */
    t_wb_join();
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_os_rc), (long)COGO_OK);
    T_CHECK_EQ(atomic_load(&g_wb_seq), 101); /* OS first (100), co second (1) */

    /* direction B: coroutine holds; OS thread blocks in cv_wait until the
     * coroutine's unlock signals it */
    atomic_store(&g_os_rc, -1);
    atomic_store(&g_wb_seq, 0);
    T_REQUIRE_EQ(cogo_mutex_lock(&g_wb_mu), COGO_OK);
    atomic_fetch_add(&g_wb_seq, 1); /* co holds */
    T_REQUIRE(t_wb_spawn());
    cogo_sleep_us(80000); /* OS thread parks inside lock (cv_wait) */
    T_REQUIRE_EQ(cogo_mutex_unlock(&g_wb_mu), COGO_OK); /* cv_signal wake */
    t_wb_join();
    T_CHECK_EQ(atomic_load(&g_os_rc), (long)COGO_OK);
    T_CHECK_EQ(atomic_load(&g_wb_seq), 101); /* co first (1), OS second (100) */
    T_CHECK_EQ(cogo_mutex_destroy(&g_wb_mu), COGO_OK);
}

/* three cond waiters wake strictly in park order; the last notify_one
 * unlinks the tail node, exercising the tail-recompute branch */
static cogo_cond g_wb_cv;
static cogo_mutex g_wb_cmu;
static atomic_long g_wake_order[3]; /* slot -> wake sequence number */
static atomic_int g_slot_i;
static atomic_long g_wake_ctr;

static cogo_result t_wb_cond_waiter(void *ctx)
{
    (void)ctx;
    int slot = atomic_fetch_add(&g_slot_i, 1);
    T_REQUIRE_C(cogo_mutex_lock(&g_wb_cmu) == COGO_OK);
    T_REQUIRE_C(cogo_cond_wait(&g_wb_cv, &g_wb_cmu) == COGO_OK);
    cogo_mutex_unlock(&g_wb_cmu);
    atomic_store(&g_wake_order[slot], atomic_fetch_add(&g_wake_ctr, 1) + 1);
    return COGO_OK;
}

T_TEST(sync_cond_notify_one_fifo_tail)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&g_wb_cmu), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&g_wb_cv), COGO_OK);
    atomic_store(&g_slot_i, 0);
    atomic_store(&g_wake_ctr, 0);
    int i;
    for (i = 0; i < 3; i++) {
        atomic_store(&g_wake_order[i], 0);
        T_REQUIRE_EQ(cogo_go(t_wb_cond_waiter, NULL) != (cogo_id)0, 1);
    }
    int waited = 0;
    while (cogo_cond_waiter_count(&g_wb_cv) < 3) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) T_REQUIRE(0);
    }
    for (i = 0; i < 3; i++) {
        T_CHECK_EQ(cogo_cond_notify_one(&g_wb_cv), 1); /* exactly one each */
        waited = 0;
        while (atomic_load(&g_wake_ctr) < (long)(i + 1)) {
            cogo_sleep_us(1000);
            if (++waited > IDLE_TIMEOUT_MS) T_REQUIRE(0);
        }
    }
    T_REQUIRE(t_wait_idle());
    for (i = 0; i < 3; i++) {
        T_CHECK_EQ(atomic_load(&g_wake_order[i]), (long)(i + 1)); /* FIFO */
    }
    T_CHECK_EQ(cogo_cond_destroy(&g_wb_cv), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&g_wb_cmu), COGO_OK);
}

/* ================= 白盒补充用例（WHITEBOX.md W-10/11/12/13/14/15） ================= */

static atomic_int wb_done;
static atomic_int wb_gate;

static cogo_result (*s_wb2_os_fn)(void *);
static void *s_wb2_os_arg;
#if defined(_WIN32)
static HANDLE s_wb2_os_thread;
static DWORD WINAPI wb2_os_trampoline(LPVOID a)
{
    (void)a;
    s_wb2_os_fn(s_wb2_os_arg);
    return 0;
}
static int wb2_os_spawn(void)
{
    s_wb2_os_thread = CreateThread(NULL, 0, wb2_os_trampoline, NULL, 0, NULL);
    return s_wb2_os_thread != NULL;
}
static void wb2_os_join(void)
{
    WaitForSingleObject(s_wb2_os_thread, INFINITE);
    CloseHandle(s_wb2_os_thread);
}
#else
static pthread_t s_wb2_os_thread;
static void *wb2_os_trampoline(void *a)
{
    (void)a;
    s_wb2_os_fn(s_wb2_os_arg);
    return NULL;
}
static int wb2_os_spawn(void)
{
    return pthread_create(&s_wb2_os_thread, NULL, wb2_os_trampoline, NULL) == 0;
}
static void wb2_os_join(void) { pthread_join(s_wb2_os_thread, NULL); }
#endif

/* W-11a: mutex_lock_for timeout then acquire */
static cogo_mutex wb_m;
static atomic_long wb_hold_ms;   /* how long the OS thread keeps the lock */
static atomic_int wb_os_locked;

static cogo_result wb_os_hold_lock(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_mutex_lock(&wb_m) == COGO_OK);
    atomic_store(&wb_os_locked, 1);
    long ms = atomic_load(&wb_hold_ms);
    for (long i = 0; i < ms; i++) cogo_sleep_us(1000);
    cogo_mutex_unlock(&wb_m);
    return COGO_OK;
}

static cogo_result wb_lockfor_task(void *ctx)
{
    (void)ctx;
    long r1 = (long)cogo_mutex_lock_for(&wb_m, 20 * 1000);   /* 20ms: must time out */
    atomic_store(&g_ret, (long)r1);
    long r2 = (long)cogo_mutex_lock_for(&wb_m, 300 * 1000);  /* 300ms: OS releases */
    atomic_store(&g_val, (long)r2);
    if (r2 == (long)COGO_OK) cogo_mutex_unlock(&wb_m);
    return COGO_OK;
}

T_TEST(wb_mutex_lock_for)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&wb_m), COGO_OK);
    atomic_store(&wb_hold_ms, 60);
    atomic_store(&wb_os_locked, 0);
    s_wb2_os_fn = wb_os_hold_lock;
    s_wb2_os_arg = NULL;
    T_REQUIRE(wb2_os_spawn());
    int w = 0;
    while (!atomic_load(&wb_os_locked) && w++ < 3000) cogo_sleep_us(1000);
    T_REQUIRE_EQ(atomic_load(&wb_os_locked), 1);
    atomic_store(&g_ret, -1);
    atomic_store(&g_val, -1);
    T_REQUIRE(cogo_go(wb_lockfor_task, NULL) != (cogo_id)0);
    w = 0;
    while (atomic_load(&g_val) == -1 && w++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ((cogo_result)atomic_load(&g_ret), COGO_ETIMEDOUT);   /* 20ms < 60ms hold */
    T_CHECK_EQ((cogo_result)atomic_load(&g_val), COGO_OK);          /* acquired after release */
    wb2_os_join();
    T_REQUIRE_EQ(cogo_mutex_destroy(&wb_m), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-11b: unlock by non-holder is EPERM (blob records the holder) */
static cogo_result wb_lock_then_flag(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_mutex_lock(&wb_m) == COGO_OK);
    atomic_store(&g_flag, 1);
    int w = 0;
    while (!atomic_load(&g_workers_done) && w++ < 5000) cogo_sleep_us(1000);
    T_REQUIRE_C(cogo_mutex_unlock(&wb_m) == COGO_OK);
    return COGO_OK;
}

T_TEST(wb_mutex_unlock_eperm)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&wb_m), COGO_OK);
    atomic_store(&g_flag, 0);
    atomic_store(&g_workers_done, 0);
    T_REQUIRE(cogo_go(wb_lock_then_flag, NULL) != (cogo_id)0);
    int w = 0;
    while (!atomic_load(&g_flag) && w++ < 3000) cogo_sleep_us(1000);
    T_REQUIRE_EQ(atomic_load(&g_flag), 1);          /* A holds it now */
    /* A holds: anyone else unlocking = EPERM (main thread = "anyone else") */
    T_CHECK_EQ(cogo_mutex_unlock(&wb_m), COGO_EPERM);
    atomic_store(&g_workers_done, 1);               /* let A finish */
    T_REQUIRE(t_wait_idle());
    /* nobody holds now (A released): unlock again = still EPERM (no holder) */
    T_CHECK_EQ(cogo_mutex_unlock(&wb_m), COGO_EPERM);
    T_REQUIRE_EQ(cogo_mutex_destroy(&wb_m), COGO_OK);
}

/* W-10: mutex_lock canceled while parked - pin behavior */
static cogo_result wb_lock_park_task(void *ctx)
{
    (void)ctx;
    long r = (long)cogo_mutex_lock(&wb_m);
    atomic_store(&g_ret, r);
    if (r == (long)COGO_OK) cogo_mutex_unlock(&wb_m);
    return COGO_OK;
}

T_TEST(wb_mutex_lock_canceled)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&wb_m), COGO_OK);
    atomic_store(&wb_hold_ms, 300);                  /* OS holds long */
    atomic_store(&wb_os_locked, 0);
    s_wb2_os_fn = wb_os_hold_lock;
    s_wb2_os_arg = NULL;
    T_REQUIRE(wb2_os_spawn());
    int w = 0;
    while (!atomic_load(&wb_os_locked) && w++ < 3000) cogo_sleep_us(1000);
    atomic_store(&g_ret, -1);
    cogo_id id = cogo_go(wb_lock_park_task, NULL);
    T_REQUIRE(id != (cogo_id)0);
    cogo_sleep_us(30000);                            /* let it park on the lock */
    T_REQUIRE_EQ(cogo_task_cancel(id), COGO_OK);
    wb2_os_join();                                   /* release + reap thread */
    w = 0;
    while (atomic_load(&g_ret) == -1 && w++ < 5000) cogo_sleep_us(1000);
    cogo_result r = (cogo_result)atomic_load(&g_ret);
    /* documented shape: cancel wakes the parker; pinned as ECANCELED-or-OK */
    T_CHECK(r == COGO_ECANCELED || r == COGO_OK);
    T_REQUIRE_EQ(cogo_mutex_destroy(&wb_m), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-12: cond_wait canceled while parked -> ECANCELED (documented) */
static cogo_cond wb_cv;

static cogo_result wb_cond_wait_task(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_mutex_lock(&wb_m) == COGO_OK);
    cogo_result r = cogo_cond_wait(&wb_cv, &wb_m);
    atomic_store(&g_ret, (long)r);
    cogo_mutex_unlock(&wb_m);
    return COGO_OK;
}

T_TEST(wb_cond_wait_canceled)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_mutex_init(&wb_m), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&wb_cv), COGO_OK);
    atomic_store(&g_ret, -1);
    cogo_id id = cogo_go(wb_cond_wait_task, NULL);
    T_REQUIRE(id != (cogo_id)0);
    cogo_sleep_us(30000);                            /* parked on the cv */
    T_REQUIRE_EQ(cogo_task_cancel(id), COGO_OK);
    int w = 0;
    while (atomic_load(&g_ret) == -1 && w++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ((cogo_result)atomic_load(&g_ret), COGO_ECANCELED);
    T_REQUIRE_EQ(cogo_cond_destroy(&wb_cv), COGO_OK);
    T_REQUIRE_EQ(cogo_mutex_destroy(&wb_m), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-13: waitgroup_go_with == waitgroup_go */
static cogo_result wb_wg_task(void *ctx)
{
    (void)ctx;
    atomic_store(&wb_done, 1);
    return COGO_OK;
}

T_TEST(wb_wg_go_with)
{
    T_REQUIRE(t_ensure_started());
    cogo_waitgroup wg = {0};
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg), COGO_OK);
    atomic_store(&wb_done, 0);
    cogo_go_opts opts = { NULL, 0, "wb-wg-go-with" };
    T_REQUIRE_EQ(cogo_waitgroup_go_with(&wg, &opts, wb_wg_task, NULL), COGO_OK);
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 10000), COGO_OK);
    T_CHECK_EQ(atomic_load(&wb_done), 1);
    T_REQUIRE_EQ(cogo_waitgroup_destroy(&wg), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-14: 8 coroutines race one once_run: body runs exactly once, all OK */
static cogo_once wb_once;
static atomic_int wb_once_count;
static atomic_int wb_once_ok;

static cogo_result wb_once_init(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&wb_once_count, 1);
    cogo_sleep_us(5000);             /* widen the race window */
    return COGO_OK;
}

static cogo_result wb_once_caller(void *ctx)
{
    (void)ctx;
    cogo_result r = cogo_once_run(&wb_once, wb_once_init, NULL);
    if (r == COGO_OK) atomic_fetch_add(&wb_once_ok, 1);
    return COGO_OK;
}

T_TEST(wb_once_race_8)
{
    T_REQUIRE(t_ensure_started());
    memset(&wb_once, 0, sizeof wb_once);
    atomic_store(&wb_once_count, 0);
    atomic_store(&wb_once_ok, 0);
    cogo_waitgroup wg = {0};
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg), COGO_OK);
    for (int i = 0; i < 8; i++) {
        T_REQUIRE_EQ(cogo_waitgroup_go(&wg, wb_once_caller, NULL), COGO_OK);
    }
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 20000), COGO_OK);
    T_CHECK_EQ(atomic_load(&wb_once_count), 1);      /* exactly once */
    T_CHECK_EQ(atomic_load(&wb_once_ok), 8);         /* everyone OK */
    T_REQUIRE_EQ(cogo_waitgroup_destroy(&wg), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* W-15: rwmutex reader->writer handoff + wrong-owner/unheld EPERM */
static cogo_rwmutex wb_rw;
static atomic_int wb_r_held, wb_w_got, wb_w_released;

static cogo_result wb_rw_reader(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_rwmutex_rlock(&wb_rw) == COGO_OK);
    atomic_store(&wb_r_held, 1);
    int w = 0;
    while (!atomic_load(&wb_gate) && w++ < 5000) cogo_sleep_us(1000);
    T_REQUIRE_C(cogo_rwmutex_runlock(&wb_rw) == COGO_OK);
    return COGO_OK;
}

static cogo_result wb_rw_writer(void *ctx)
{
    (void)ctx;
    T_REQUIRE_C(cogo_rwmutex_wlock(&wb_rw) == COGO_OK);   /* parks behind reader */
    atomic_store(&wb_w_got, 1);
    cogo_sleep_us(5000);
    T_REQUIRE_C(cogo_rwmutex_wunlock(&wb_rw) == COGO_OK);
    atomic_store(&wb_w_released, 1);
    return COGO_OK;
}

T_TEST(wb_rwmutex_chain)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE_EQ(cogo_rwmutex_init(&wb_rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_is_idle(&wb_rw), 1);
    /* unheld wunlock = EPERM */
    T_CHECK_EQ(cogo_rwmutex_wunlock(&wb_rw), COGO_EPERM);
    atomic_store(&wb_r_held, 0);
    atomic_store(&wb_w_got, 0);
    atomic_store(&wb_w_released, 0);
    atomic_store(&wb_gate, 0);
    T_REQUIRE(cogo_go(wb_rw_reader, NULL) != (cogo_id)0);
    int w = 0;
    while (!atomic_load(&wb_r_held) && w++ < 3000) cogo_sleep_us(1000);
    T_REQUIRE_EQ(atomic_load(&wb_r_held), 1);
    T_CHECK_EQ(cogo_rwmutex_is_idle(&wb_rw), 0);
    T_REQUIRE(cogo_go(wb_rw_writer, NULL) != (cogo_id)0);  /* parks */
    cogo_sleep_us(50000);
    T_CHECK_EQ(atomic_load(&wb_w_got), 0);                 /* still blocked */
    atomic_store(&wb_gate, 1);                             /* reader releases */
    w = 0;
    while (!atomic_load(&wb_w_released) && w++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_w_got), 1);                 /* writer got it */
    T_CHECK_EQ(atomic_load(&wb_w_released), 1);
    w = 0;
    while (!cogo_rwmutex_is_idle(&wb_rw) && w++ < 3000) cogo_sleep_us(1000);
    T_CHECK_EQ(cogo_rwmutex_is_idle(&wb_rw), 1);
    T_REQUIRE_EQ(cogo_rwmutex_destroy(&wb_rw), COGO_OK);
    T_REQUIRE(t_wait_idle());
}

/* ================= 白盒补充用例（WHITEBOX.md W-26: lock_until / cond stubs / suspend_until） ================= */

/* lock_until contract (sync.h): ETIMEDOUT leaves the mutex NOT acquired;
 * a grant that races the deadline resolves to COGO_OK; OS-thread calls
 * are COGO_EUNSUPPORTED (no deadline park on the OS path). */
static cogo_mutex wblu_mu;
static atomic_int  wblu_held;
static atomic_long wblu_r1, wblu_r2;
static atomic_int  wblu_done;

static cogo_result wblu_holder(void *ctx)
{
    (void)ctx;
    cogo_result r = cogo_mutex_lock(&wblu_mu);
    atomic_store(&wblu_held, r == COGO_OK ? 1 : -1);
    cogo_sleep_us(120 * 1000);
    atomic_store(&wblu_held, 2); /* released */
    cogo_mutex_unlock(&wblu_mu);
    return COGO_OK;
}

static cogo_result wblu_contender(void *ctx)
{
    (void)ctx;
    /* deadline short of the holder's release */
    atomic_store(&wblu_r1, (long)cogo_mutex_lock_until(&wblu_mu,
                                                      cogo_now_us() + 40 * 1000));
    /* generous deadline: grant lands once the holder releases */
    cogo_result r = cogo_mutex_lock_until(&wblu_mu, cogo_now_us() + 5000 * 1000);
    atomic_store(&wblu_r2, (long)r);
    if (r == COGO_OK) {
        cogo_mutex_unlock(&wblu_mu);
    }
    atomic_store(&wblu_done, 1);
    return COGO_OK;
}

T_TEST(wb_mutex_lock_until)
{
    T_REQUIRE_EQ(cogo_mutex_init(&wblu_mu), COGO_OK);
    /* OS-thread contract (run before any coroutine muddies the state) */
    T_CHECK_EQ(cogo_mutex_lock_until(&wblu_mu, cogo_now_us() + 1000),
               COGO_EUNSUPPORTED);
    T_CHECK_EQ(cogo_mutex_lock_until(NULL, cogo_now_us() + 1000), COGO_EINVAL);

    atomic_store(&wblu_held, 0);
    atomic_store(&wblu_r1, 0);
    atomic_store(&wblu_r2, 0);
    atomic_store(&wblu_done, 0);
    T_REQUIRE(cogo_go(wblu_holder, NULL) != (cogo_id)0);
    int w = 0;
    while (atomic_load(&wblu_held) != 1 && w++ < 2000) cogo_sleep_us(1000);
    T_REQUIRE_EQ(atomic_load(&wblu_held), 1); /* holder owns the mutex */

    T_REQUIRE(cogo_go(wblu_contender, NULL) != (cogo_id)0);
    w = 0;
    while (!atomic_load(&wblu_done) && w++ < 8000) cogo_sleep_us(1000);
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ((cogo_result)atomic_load(&wblu_r1), COGO_ETIMEDOUT);
    T_CHECK_EQ((cogo_result)atomic_load(&wblu_r2), COGO_OK);
    T_CHECK_EQ(cogo_mutex_is_locked(&wblu_mu), 0); /* contender unlocked */
    T_REQUIRE_EQ(cogo_mutex_destroy(&wblu_mu), COGO_OK);
}

/* Predicate-form cond waits are v0.1 stubs (sync.h comment). Locked here so
 * wiring the real implementation flips this loudly instead of silently. */
static int wbstub_pred(void *ctx)
{
    (void)ctx;
    return 0;
}

static int wbstub_pred_true(void *ctx)
{
    (void)ctx;
    return 1;
}

T_TEST(wb_cond_wait_pred_stubs)
{
    cogo_mutex m;
    cogo_cond cv;
    T_REQUIRE_EQ(cogo_mutex_init(&m), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&cv), COGO_OK);
    /* predicate forms require the mutex held */
    T_CHECK_EQ(cogo_cond_wait_for(&cv, &m, wbstub_pred_true, NULL),
               COGO_EPERM);
    T_REQUIRE_EQ(cogo_mutex_lock(&m), COGO_OK);
    T_CHECK_EQ(cogo_cond_wait_for(&cv, &m, wbstub_pred_true, NULL), COGO_OK);
    T_CHECK_EQ(cogo_cond_wait_until(&cv, &m, cogo_now_us() - 1000,
                                    wbstub_pred_true, NULL), COGO_OK);
    T_CHECK_EQ(cogo_cond_wait_until(&cv, &m, cogo_now_us() - 1000,
                                    wbstub_pred, NULL), COGO_ETIMEDOUT);
    T_CHECK_EQ(cogo_cond_wait_for_ms(&cv, &m, 0, wbstub_pred, NULL),
               COGO_ETIMEDOUT);
    T_CHECK_EQ(cogo_cond_wait_for_ms(&cv, &m, 0, wbstub_pred_true, NULL),
               COGO_OK);
    T_CHECK_EQ(cogo_cond_wait_for(&cv, &m, NULL, NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_cond_wait_for_ms(&cv, &m, -1, wbstub_pred_true, NULL),
               COGO_EINVAL);
    T_CHECK_EQ(cogo_cond_wait_until(&cv, &m, cogo_now_us(), NULL, NULL),
               COGO_EINVAL);
    /* OS-thread path: timed wait really sleeps and times out holding m */
    cogo_us t0 = cogo_now_us();
    T_CHECK_EQ(cogo_cond_wait_for_ms(&cv, &m, 20, wbstub_pred, NULL),
               COGO_ETIMEDOUT);
    T_CHECK(cogo_now_us() - t0 >= 10 * 1000);
    T_CHECK_EQ(cogo_mutex_is_locked(&m), 1);
    T_CHECK_EQ(cogo_mutex_unlock(&m), COGO_OK);
    T_CHECK_EQ(cogo_cond_destroy(&cv), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&m), COGO_OK);
}

/* suspend_until (cogo.h): ETIMEDOUT when the deadline arrives with no
 * wakeup; woken path returns COGO_OK. */
static atomic_long wbsu_r;
static atomic_int  wbsu_done;

static cogo_result wbsu_timeout_task(void *ctx)
{
    (void)ctx;
    atomic_store(&wbsu_r, (long)cogo_suspend_until(cogo_now_us() + 60 * 1000,
                                                   NULL));
    atomic_store(&wbsu_done, 1);
    return COGO_OK;
}

T_TEST(wb_suspend_until_timeout)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wbsu_r, 0);
    atomic_store(&wbsu_done, 0);
    T_REQUIRE(cogo_go(wbsu_timeout_task, NULL) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&wbsu_done));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ((cogo_result)atomic_load(&wbsu_r), COGO_ETIMEDOUT);
}

/* woken path: another thread's cogo_wakeup_now(token) resumes the parked
 * coroutine and reports 1 ("this call resumed you"). */
static cogo_suspend_token wbsu_tok;
static atomic_int         wbsu_tok_set;

static cogo_result wbsu_wake_task(void *ctx)
{
    (void)ctx;
    cogo_suspend_token tok = cogo_self_token();
    wbsu_tok = tok; /* token read after the atomic publish below */
    atomic_store(&wbsu_tok_set, 1);
    atomic_store(&wbsu_r, (long)cogo_suspend_until(COGO_NO_DEADLINE, NULL));
    atomic_store(&wbsu_done, 1);
    return COGO_OK;
}

T_TEST(wb_suspend_until_woken)
{
    T_REQUIRE(t_ensure_started());
    atomic_store(&wbsu_r, 0);
    atomic_store(&wbsu_done, 0);
    atomic_store(&wbsu_tok_set, 0);
    T_REQUIRE(cogo_go(wbsu_wake_task, NULL) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&wbsu_tok_set)); /* token published, task parked */
    cogo_sleep_us(10000);                  /* let it actually park */
    T_CHECK_EQ(cogo_wakeup_now(wbsu_tok), 1);
    T_REQUIRE(t_wait_flag(&wbsu_done));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ((cogo_result)atomic_load(&wbsu_r), COGO_OK);
}

/* ---- 全面白盒：OS 线程上下文的同步原语路径（W-31） -------------------
 * cond/wg/once/rwmutex/spsc_read/net_poll 的 `!me.coro` / `!in_coroutine`
 * 方向（OS 线程合法语义）从未被套件走过；这里逐条显式走通。 */
static cogo_result wbos_once_init_fn(void *ctx)
{
    (void)ctx;
    cogo_sleep_us(80 * 1000); /* the OTHER thread must enter once_run meanwhile */
    return COGO_OK;
}

static cogo_cond  wbos_cond;
static cogo_mutex wbos_mu;

/* Portable OS-thread spawn/join for the W-31 OS-thread cases (pthread on
 * POSIX, CreateThread on Windows: same shape as t_wb_spawn/wb2_os_spawn) */
#if defined(_WIN32)
typedef HANDLE wb_os_th_t;
typedef struct { void *(*fn)(void *); void *ret; } wb_os_th_box;
static DWORD WINAPI wb_os_th_entry(LPVOID p)
{
    wb_os_th_box *b = (wb_os_th_box *)p;
    b->ret = b->fn(NULL);
    return 0;
}
static int wb_os_th_start(wb_os_th_t *t, wb_os_th_box *b, void *(*fn)(void *))
{
    b->fn = fn;
    b->ret = NULL;
    *t = CreateThread(NULL, 0, wb_os_th_entry, b, 0, NULL);
    return *t != NULL;
}
static void wb_os_th_join(wb_os_th_t *t, wb_os_th_box *b, void **ret)
{
    WaitForSingleObject(*t, INFINITE);
    CloseHandle(*t);
    if (ret) *ret = b->ret;
}
#else
typedef pthread_t wb_os_th_t;
typedef int wb_os_th_box;
static int wb_os_th_start(wb_os_th_t *t, wb_os_th_box *b, void *(*fn)(void *))
{
    (void)b;
    return pthread_create(t, NULL, fn, NULL) == 0;
}
static void wb_os_th_join(wb_os_th_t *t, wb_os_th_box *b, void **ret)
{
    (void)b;
    pthread_join(*t, ret);
}
#endif

static void *wbos_cond_notifier(void *arg)
{
    (void)arg;
    cogo_sleep_us(40 * 1000);
    cogo_cond_notify_one(&wbos_cond);
    return NULL;
}

T_TEST(wb_os_thread_cond_wait)
{
    T_REQUIRE_EQ(cogo_mutex_init(&wbos_mu), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&wbos_cond), COGO_OK);
    T_REQUIRE_EQ(cogo_mutex_lock(&wbos_mu), COGO_OK); /* OS-thread lock path */
    wb_os_th_t t;
    wb_os_th_box tb;
    T_REQUIRE(wb_os_th_start(&t, &tb, wbos_cond_notifier));
    /* OS-thread cond_wait: release m, block on the cv, retake m */
    T_CHECK_EQ(cogo_cond_wait(&wbos_cond, &wbos_mu), COGO_OK);
    T_CHECK_EQ(cogo_mutex_unlock(&wbos_mu), COGO_OK);
    wb_os_th_join(&t, &tb, NULL);
    T_CHECK_EQ(cogo_cond_destroy(&wbos_cond), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&wbos_mu), COGO_OK);
}

static cogo_waitgroup wbos_wg;

static void *wbos_wg_doner(void *arg)
{
    (void)arg;
    cogo_sleep_us(40 * 1000);
    cogo_waitgroup_add(&wbos_wg, -1);
    return NULL;
}

T_TEST(wb_os_thread_waitgroup_wait)
{
    T_REQUIRE_EQ(cogo_waitgroup_init(&wbos_wg), COGO_OK);
    T_REQUIRE_EQ(cogo_waitgroup_add(&wbos_wg, 1), COGO_OK);
    wb_os_th_t t;
    wb_os_th_box tb;
    T_REQUIRE(wb_os_th_start(&t, &tb, wbos_wg_doner));
    /* OS-thread wait: count != 0 -> block on cv_os until done */
    T_CHECK_EQ(cogo_waitgroup_wait(&wbos_wg), COGO_OK);
    wb_os_th_join(&t, &tb, NULL);
    T_CHECK_EQ(cogo_waitgroup_destroy(&wbos_wg), COGO_OK);
}

static cogo_once wbos_once;
static int wbos_once_loser_done;

static void *wbos_once_runner(void *arg)
{
    (void)arg;
    /* runs first and slowly; the main thread's once_run must park on the
     * OS condvar until this returns */
    cogo_result r = cogo_once_run(&wbos_once, wbos_once_init_fn, NULL);
    if (r == COGO_OK) {
        wbos_once_loser_done = 1;
    }
    return NULL;
}

T_TEST(wb_os_thread_once_competes)
{
    T_REQUIRE_EQ(cogo_once_init(&wbos_once), COGO_OK);
    wb_os_th_t t;
    wb_os_th_box tb;
    T_REQUIRE(wb_os_th_start(&t, &tb, wbos_once_runner));
    cogo_sleep_us(15 * 1000); /* let the runner take BUSY and start sleeping */
    T_CHECK_EQ(cogo_once_run(&wbos_once, wbos_once_init_fn, NULL), COGO_OK);
    wb_os_th_join(&t, &tb, NULL);
    T_CHECK_EQ(wbos_once_loser_done, 1);
}

/* once re-entry from its own init = EINTERNAL (once_is_self_run) */
static cogo_once wbos_once2;

static cogo_result wbos_once_reenter(void *ctx)
{
    (void)ctx;
    return cogo_once_run(&wbos_once2, wbos_once_reenter, NULL);
}

T_TEST(wb_os_thread_once_reentry)
{
    T_REQUIRE_EQ(cogo_once_init(&wbos_once2), COGO_OK);
    T_CHECK_EQ(cogo_once_run(&wbos_once2, wbos_once_reenter, NULL),
               COGO_EINTERNAL);
}

static cogo_rwmutex wbos_rwm;

static void *wbos_rwm_rlocker(void *arg)
{
    (void)arg;
    cogo_sleep_us(40 * 1000);
    if (cogo_rwmutex_rlock(&wbos_rwm) != COGO_OK) { /* blocked by wlock */
        return (void *)1;
    }
    cogo_sleep_us(20 * 1000);
    cogo_rwmutex_runlock(&wbos_rwm);
    return NULL;
}

T_TEST(wb_os_thread_rwmutex)
{
    T_REQUIRE_EQ(cogo_rwmutex_init(&wbos_rwm), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_is_idle(&wbos_rwm), 1);
    T_REQUIRE_EQ(cogo_rwmutex_wlock(&wbos_rwm), COGO_OK); /* OS-thread path */
    T_CHECK_EQ(cogo_rwmutex_is_idle(&wbos_rwm), 0);
    wb_os_th_t t;
    wb_os_th_box tb;
    T_REQUIRE(wb_os_th_start(&t, &tb, wbos_rwm_rlocker));
    cogo_sleep_us(80 * 1000); /* rlocker blocks on the writer */
    T_CHECK_EQ(cogo_rwmutex_wunlock(&wbos_rwm), COGO_OK);
    void *ret = NULL;
    wb_os_th_join(&t, &tb, &ret);
    T_CHECK(ret == NULL); /* rlock acquired after wunlock, then released */
    T_CHECK_EQ(cogo_rwmutex_is_idle(&wbos_rwm), 1);
    T_CHECK_EQ(cogo_rwmutex_destroy(&wbos_rwm), COGO_OK);
}

T_TEST(wb_os_thread_spsc_read_and_net_poll)
{
    cogo_spsc *q = cogo_spsc_create(8, 8);
    T_REQUIRE(q != NULL);
    uint64_t v = 0;   /* element size is 8 bytes (was int: stack overflow) */
    /* OS thread, empty queue: direct try_read -> EAGAIN (no park) */
    T_CHECK_EQ(cogo_spsc_read(q, &v), COGO_EAGAIN);
    T_REQUIRE(cogo_spsc_try_write(q, &v) == 1);
    T_CHECK_EQ(cogo_spsc_read(q, &v), COGO_OK);
    T_CHECK_EQ(cogo_spsc_destroy(q), COGO_OK);

    /* OS thread, no coroutine: net_poll is a plain poll passthrough */
    T_CHECK_EQ(cogo_net_poll(NULL, 0, 0), 0);
}

T_MAIN_BEGIN
T_CASE(mutex_lock_unlock_try)
T_CASE(mutex_exclusion_across_coroutines)
T_CASE(cond_notify_all_wakes_waiters)
T_CASE(cond_wait_for_times_out)
T_CASE(cond_wait_pred_until_wakes)
T_CASE(wg_go_waits_for_all)
T_CASE(wg_wait_ms_times_out)
T_CASE(wg_wait_ms_wakes_on_done)
T_CASE(wg_late_done_outlives_blob)
T_CASE(blob_garbage_init_rebuilds)
T_CASE(once_runs_exactly_once)
T_CASE(rwmutex_rlock_wlock)
T_CASE(sync_null_args_reject)
T_CASE(sync_mutex_os_thread_contention)
T_CASE(sync_cond_notify_one_fifo_tail)
    T_CASE(wb_mutex_lock_for)
    T_CASE(wb_mutex_unlock_eperm)
    T_CASE(wb_os_thread_cond_wait)
    T_CASE(wb_os_thread_waitgroup_wait)
    T_CASE(wb_os_thread_once_competes)
    T_CASE(wb_os_thread_once_reentry)
    T_CASE(wb_os_thread_rwmutex)
    T_CASE(wb_os_thread_spsc_read_and_net_poll)
    T_CASE(wb_mutex_lock_canceled)
    T_CASE(wb_cond_wait_canceled)
    T_CASE(wb_wg_go_with)
    T_CASE(wb_once_race_8)
    T_CASE(wb_rwmutex_chain)
    T_CASE(wb_mutex_lock_until)
    T_CASE(wb_cond_wait_pred_stubs)
    T_CASE(wb_suspend_until_timeout)
    T_CASE(wb_suspend_until_woken)
T_MAIN_END
