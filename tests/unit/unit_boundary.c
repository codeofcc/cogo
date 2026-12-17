/* unit_boundary.c - contract-based boundary tests (README design position 9).
 *
 * Two families, asserted against the *declared* contract, never against
 * "it did not crash":
 *   b_*  in-contract boundary values: management-plane checks return their
 *        documented error codes; semantic results (EAGAIN, ECLOSED, EPERM,
 *        ETIMEDOUT, value-domain EINVAL) behave as declared.
 *   c_*  raw hot-path faults: chan/spsc data-plane entry points do NO pointer
 *        checks by design. Passing NULL or a destroyed object faults at the
 *        call site. Each probe runs in a fork()ed child; the parent requires
 *        an abnormal exit (signal or nonzero status, sanitizer-aware).
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/sync.h"
#include "cogo/timer.h"
#include "cogo/netio.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#define b_pipe(p) _pipe((p), 256, _O_BINARY)
#define b_close(fd) _close(fd)
#else
#include <sys/wait.h>
#include <unistd.h>
#define b_pipe(p) pipe(p)
#define b_close(fd) close(fd)
#endif

/* ---- raw-fault harness ------------------------------------------------ *
 * A c_* probe faults by design; each runs in a child process and the parent
 * requires an abnormal exit (POSIX: signal or nonzero status, sanitizer-
 * aware; Windows: nonzero exit code - an unhandled SEH fault terminates the
 * process with its exception code, e.g. 0xC0000005). POSIX forks directly;
 * Windows re-launches this same executable as `--fault-probe <name>` and
 * waits on it (CreateProcess; there is no fork). */

static void f_chan_push_null(void)      { cogo_chan_push(NULL, NULL); }
static void f_chan_try_pop_null(void)   { long v; cogo_chan_try_pop(NULL, &v); }
static void f_chan_size_null(void)      { cogo_chan_size(NULL); }
static void f_spsc_try_write_null(void) { cogo_spsc_try_write(NULL, NULL); }
static void f_spsc_try_read_null(void)  { long v; cogo_spsc_try_read(NULL, &v); }
static void f_spsc_size_null(void)      { cogo_spsc_size(NULL); }
static void f_chan_destroy_double(void)
{
    cogo_chan *c = cogo_chan_create("f", sizeof(long), 1, COGO_OWN_NONE,
                                    NULL, NULL);
    cogo_chan_close(c);
    cogo_chan_destroy(c);
    cogo_chan_destroy(c);            /* use-after-free: faults by design */
}

#if defined(_WIN32)
typedef struct {
    const char *name;
    void (*fn)(void);
} b_fault_probe;

static const b_fault_probe b_probes[] = {
    { "chan_push_null",      f_chan_push_null },
    { "chan_try_pop_null",   f_chan_try_pop_null },
    { "chan_size_null",      f_chan_size_null },
    { "spsc_try_write_null", f_spsc_try_write_null },
    { "spsc_try_read_null",  f_spsc_try_read_null },
    { "spsc_size_null",      f_spsc_size_null },
    { "chan_destroy_double", f_chan_destroy_double },
};

/* Runs in the child process (`--fault-probe <name>`): if the probe returns,
 * the child exits 0 and the parent flags the missing crash. */
static void cgo_b_fault_dispatch(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof b_probes / sizeof b_probes[0]; i++) {
        if (strcmp(b_probes[i].name, name) == 0) {
            b_probes[i].fn();
            return;
        }
    }
    exit(2);                         /* unknown probe: never pass by accident */
}

static void cgo_b_fault_child(void (*fn)(void))
{
    size_t i;
    const char *name = NULL;
    for (i = 0; i < sizeof b_probes / sizeof b_probes[0]; i++) {
        if (b_probes[i].fn == fn) name = b_probes[i].name;
    }
    T_REQUIRE(name != NULL);

    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    T_REQUIRE(n > 0 && n < (DWORD)sizeof exe);
    char cmd[2 * MAX_PATH + 64];
    snprintf(cmd, sizeof cmd, "\"%s\" --fault-probe %s", exe, name);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    ZeroMemory(&pi, sizeof pi);
    si.cb = (DWORD)sizeof si;
    fflush(NULL);
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL,
                             &si, &pi);
    T_REQUIRE(ok);
    DWORD wr = WaitForSingleObject(pi.hProcess, 30000);
    DWORD ec = 0;
    if (wr == WAIT_OBJECT_0) (void)GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    T_CHECK(wr == WAIT_OBJECT_0 && ec != 0);
}
#else
static void cgo_b_fault_child(void (*fn)(void))
{
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) {
        fn();
        _exit(0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    /* abnormal = signal OR nonzero exit (ASan/TSan report via exit code) */
    int abnormal = WIFSIGNALED(st) ||
                   (WIFEXITED(st) && WEXITSTATUS(st) != 0);
    T_CHECK(abnormal);
}
#endif /* _WIN32 */

/* ---- b_*: in-contract boundary values ----------------------------------- */

T_TEST(b_sync_null_args)
{
    /* management plane keeps checks: documented error codes */
    cogo_mutex m;
    T_CHECK_EQ(cogo_mutex_try_lock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_destroy(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_is_locked(NULL), 0);

    T_CHECK_EQ(cogo_cond_notify_one(NULL), COGO_OK);
    T_CHECK_EQ(cogo_cond_notify_all(NULL), COGO_OK);
    T_CHECK_EQ(cogo_cond_waiter_count(NULL), 0);

    cogo_mutex_init(&m);
    T_CHECK_EQ(cogo_cond_wait(NULL, &m), COGO_EINVAL);
    cogo_mutex_destroy(&m);
}

T_TEST(b_wg_value_domain)
{
    /* semantic EINVAL, not defensiveness: negative delta is out of domain */
    cogo_waitgroup wg;
    cogo_waitgroup_init(&wg);
    T_CHECK_EQ(cogo_waitgroup_add(&wg, -1), COGO_EINVAL);
    T_CHECK_EQ(cogo_waitgroup_count(&wg), 0);
    T_CHECK_EQ(cogo_waitgroup_done(&wg), COGO_EINVAL);  /* count 0 -> -1 */
    T_CHECK_EQ(cogo_waitgroup_count(&wg), 0);

    cogo_waitgroup_add(&wg, 1);
    /* wait_ms(0) with work pending: zero budget expires immediately */
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 0), COGO_ETIMEDOUT);
    cogo_waitgroup_done(&wg);
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg, 0), COGO_OK);
    T_CHECK_EQ(cogo_waitgroup_destroy(&wg), COGO_OK);
}

T_TEST(b_chan_create_domain)
{
    cogo_chan *c1 = cogo_chan_create("b", 0, 1, COGO_OWN_NONE, NULL, NULL);
    T_CHECK(c1 == NULL);                       /* elem_size 0 -> NULL */

    cogo_chan *c2 = cogo_chan_create("b", COGO_CHAN_MAX_ELEM, 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_CHECK(c2 != NULL);                       /* MAX itself is legal */
    if (c2) { T_CHECK_EQ(cogo_chan_close(c2), COGO_OK); T_CHECK_EQ(cogo_chan_destroy(c2), COGO_OK); }

    cogo_chan *c3 = cogo_chan_create("b", COGO_CHAN_MAX_ELEM + 1, 1,
                                     COGO_OWN_NONE, NULL, NULL);
    T_CHECK(c3 == NULL);                       /* over max -> NULL */

    cogo_chan *c4 = cogo_chan_create("b", sizeof(void *), 1,
                                     COGO_OWN_SHARE, NULL, NULL);
    T_CHECK(c4 == NULL);                       /* OWN_SHARE needs elem_destroy */
}

T_TEST(b_chan_close_idempotent)
{
    cogo_chan *c = cogo_chan_create("b", sizeof(long), 2, COGO_OWN_NONE,
                                    NULL, NULL);
    T_REQUIRE(c != NULL);
    long v = 1;
    T_REQUIRE_EQ(cogo_chan_push(c, &v), COGO_OK);
    T_CHECK_EQ(cogo_chan_close(c), COGO_OK);
    T_CHECK_EQ(cogo_chan_close(c), COGO_OK);   /* idempotent */
    T_CHECK_NE(cogo_chan_is_closed(c), 0);
    T_CHECK_EQ(cogo_chan_try_push(c, &v), COGO_ECLOSED);
    /* close refuses everything, including already-buffered elements
     * (OWN_NONE caller loses the pointer; OWN_* payloads are destroyed) */
    T_CHECK_EQ(cogo_chan_try_pop(c, &v), COGO_ECLOSED);
    T_CHECK_EQ(cogo_chan_destroy(c), COGO_OK);
}

T_TEST(b_chan_rendezvous_try)
{
    cogo_chan *c = cogo_chan_create("b", sizeof(long), 0, COGO_OWN_NONE,
                                    NULL, NULL);
    T_REQUIRE(c != NULL);
    long v = 1;
    T_CHECK_EQ(cogo_chan_try_push(c, &v), COGO_EAGAIN);
    T_CHECK_EQ(cogo_chan_try_pop(c, &v), COGO_EAGAIN);
    T_CHECK_EQ(cogo_chan_close(c), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(c), COGO_OK);
}

T_TEST(b_spsc_domain)
{
    T_CHECK(cogo_spsc_create(0, sizeof(long)) == NULL);
    cogo_spsc *q1 = cogo_spsc_create(1, sizeof(long));
    T_REQUIRE(q1 != NULL);
    T_CHECK_EQ(cogo_spsc_capacity(q1), (size_t)1);   /* pow2(1) == 1 */
    T_CHECK_EQ(cogo_spsc_destroy(q1), COGO_OK);

    cogo_spsc *q7 = cogo_spsc_create(7, sizeof(long));
    T_REQUIRE(q7 != NULL);
    T_CHECK_EQ(cogo_spsc_capacity(q7), (size_t)8);   /* rounded up */
    T_CHECK_EQ(cogo_spsc_destroy(q7), COGO_OK);
}

T_TEST(b_rwm_state_rules)
{
    /* zero blob destroy = OK (nothing to leak) */
    cogo_rwmutex rw;
    memset(&rw, 0, sizeof(rw));
    T_CHECK_EQ(cogo_rwmutex_destroy(&rw), COGO_OK);

    /* destroy while a reader holds it -> EBADSTATE; after release -> OK */
    cogo_rwmutex_init(&rw);
    T_REQUIRE_EQ(cogo_rwmutex_rlock(&rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_destroy(&rw), COGO_EBADSTATE);
    T_CHECK_EQ(cogo_rwmutex_runlock(&rw), COGO_OK);
    T_CHECK_EQ(cogo_rwmutex_destroy(&rw), COGO_OK);
}

T_TEST(b_once_contracts)
{
    /* NULL init: management-plane check, documented EINVAL */
    cogo_once o;
    cogo_once_init(&o);
    T_CHECK_EQ(cogo_once_run(&o, NULL, NULL), COGO_EINVAL);
}

static cogo_once b_once42;
static cogo_result b_init42(void *ctx) { (void)ctx; return (cogo_result)42; }
T_TEST(b_once_propagate)
{
    cogo_once_init(&b_once42);
    T_CHECK_EQ(cogo_once_run(&b_once42, b_init42, NULL), 42);
    /* failed init resets state: a retry may run again */
    T_CHECK_EQ(cogo_once_run(&b_once42, b_init42, NULL), 42);
}

static cogo_once b_osdead;
static cogo_result b_osdead_init(void *ctx)
{ (void)ctx; return cogo_once_run(&b_osdead, b_osdead_init, NULL); }
T_TEST(b_once_os_self_deadlock_detected)
{
    cogo_once_init(&b_osdead);
    T_CHECK_EQ(cogo_once_run(&b_osdead, b_osdead_init, NULL), COGO_EINTERNAL);
}

T_TEST(b_token_domain)
{
    cogo_suspend_token z = {0, 0};
    T_CHECK_EQ(cogo_token_is_valid(z), 0);
    T_CHECK_EQ(cogo_wakeup(z, NULL, NULL), COGO_OK);
    T_CHECK_EQ(cogo_wakeup_now(z), 0);

    /* garbage id: registry miss, never a fault */
    cogo_suspend_token g = {99999999, 7};
    T_CHECK_EQ(cogo_token_is_valid(g), 0);
    T_CHECK_EQ(cogo_wakeup(g, NULL, NULL), COGO_OK);
    T_CHECK_EQ(cogo_wakeup_now(g), 0);
}

T_TEST(b_diag_never_null)
{
    T_CHECK(cogo_last_error() != NULL);              /* always a string */
    T_CHECK(cogo_strerror(COGO_OK) != NULL);
    T_CHECK(cogo_strerror(999) != NULL);             /* unknown code: text */
    T_CHECK_EQ(cogo_scheduler_task_count(NULL), 0);  /* NULL -> default sched */

    /* outside-coroutine TLS/global domain */
    T_CHECK_EQ(cogo_is_coroutine(), 0);
    T_CHECK_EQ(cogo_current_task_id(), (uint64_t)0);
    T_CHECK(cogo_cls_get() == NULL);
    cogo_cls_set((void *)0);                          /* OS-thread fallback */
    T_CHECK(cogo_current_scheduler() == NULL);
}

T_TEST(b_timer_domain)
{
    cogo_scheduler *s = cogo_scheduler_create();
    T_REQUIRE(s != NULL);
    T_REQUIRE_EQ(cogo_scheduler_start(s, 1, 1), COGO_OK);
    cogo_timer_set *ts = cogo_scheduler_timer(s);

    cogo_timer_set_stop(ts);
    cogo_timer_id id = cogo_timer_after_ms(ts, 5, NULL, NULL);
    T_CHECK_EQ(id.id, (uint64_t)0);                  /* stopped set: no id */
    T_CHECK_EQ(cogo_timer_cancel(ts, id), COGO_OK);

    /* stale ids: benign no-ops, never faults */
    cogo_timer_id stale = {123456, 1};
    T_CHECK_EQ(cogo_timer_cancel(ts, stale), COGO_OK);
    T_CHECK_EQ(cogo_timer_reschedule(ts, stale, cogo_now_us() + 1000), COGO_OK);

    T_CHECK_EQ(cogo_scheduler_stop(s), COGO_OK);
    /* no destroy API by design: scheduler memory is released at process end
     * (known, accepted leak - see README/ASan notes) */
}

T_TEST(b_deadline_domain)
{
    /* already-expired deadline: expired() reports, reset() fails, cancel x2 */
    cogo_deadline *d = cogo_deadline_new(cogo_now_us() - 1000);
    T_REQUIRE(d != NULL);
    T_CHECK_EQ(cogo_deadline_expired(d), 1);
    T_CHECK_EQ(cogo_deadline_reset(d, cogo_now_us() + 60000), COGO_ETIMEDOUT);
    T_CHECK_EQ(cogo_deadline_cancel(d), COGO_OK);
    T_CHECK_EQ(cogo_deadline_cancel(d), COGO_ENOENT);  /* gone: semantic */
    cogo_deadline_free(d);

    cogo_deadline *n = cogo_deadline_new(COGO_NO_DEADLINE);
    T_CHECK(n != NULL);                              /* infinite deadline legal */
    if (n) cogo_deadline_free(n);
}

T_TEST(b_pacer_domain)
{
    /* interval 0 (or negative) = disabled pacer: due is NO_DEADLINE,
     * advance is a benign no-op */
    cogo_pacer *p = cogo_pacer_new(0);
    T_REQUIRE(p != NULL);
    T_CHECK_EQ(cogo_pacer_advance(p), COGO_OK);
    T_CHECK_EQ(cogo_pacer_due_us(p), (cogo_us)COGO_NO_DEADLINE);
    cogo_pacer_destroy(p);

    cogo_pacer *n = cogo_pacer_new((cogo_us)-5);
    T_REQUIRE(n != NULL);
    T_CHECK_EQ(cogo_pacer_due_us(n), (cogo_us)COGO_NO_DEADLINE);
    cogo_pacer_destroy(n);
}

T_TEST(b_fd_domain)
{
    T_CHECK_EQ(cogo_fd_unregister(9999), COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_set_recv_timeout(9999, 1000), COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_get_recv_timeout(9999), (cogo_us)COGO_NO_DEADLINE);
    T_CHECK_EQ(cogo_fd_set_nonblocking(-1, 1), COGO_EINVAL);
}

T_TEST(b_coro_only_on_os_thread)
{
    /* [CORO] entry points refuse plainly on an OS thread: documented codes,
     * never a hang, never a fault */
    cogo_mutex m;
    cogo_mutex_init(&m);
    T_CHECK_EQ(cogo_mutex_lock_for(&m, 1000), COGO_EUNSUPPORTED);
    cogo_mutex_destroy(&m);

    cogo_chan *c = cogo_chan_create("b", sizeof(long), 1, COGO_OWN_NONE,
                                    NULL, NULL);
    T_REQUIRE(c != NULL);
    long v;
    cogo_us dl = cogo_now_us() + 1000;
    T_CHECK_EQ(cogo_chan_push_until(c, &v, dl), COGO_EUNSUPPORTED);
    T_CHECK_EQ(cogo_chan_pop_until(c, &v, dl), COGO_EUNSUPPORTED);
    T_CHECK_EQ(cogo_chan_close(c), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(c), COGO_OK);

    cogo_suspend_token t;
    T_CHECK_EQ(cogo_suspend_for(1000, &t), COGO_EPERM);
}

/* ---- c_*: raw hot-path faults (child process, all platforms) ------------ */

T_TEST(c_raw_chan_null_faults)
{
    cgo_b_fault_child(f_chan_push_null);
    cgo_b_fault_child(f_chan_try_pop_null);
    cgo_b_fault_child(f_chan_size_null);
}
T_TEST(c_raw_spsc_null_faults)
{
    cgo_b_fault_child(f_spsc_try_write_null);
    cgo_b_fault_child(f_spsc_try_read_null);
    cgo_b_fault_child(f_spsc_size_null);
}
T_TEST(c_raw_destroy_double_faults)
{
    cgo_b_fault_child(f_chan_destroy_double);
}

/* ---- 全面白盒：NULL/参数 guard sweep（分支闭环 W-30） ----------------
 * 管理面函数的拒绝分支（if (!x) -> EINVAL/OK/0/1/NULL）在既有用例里
 * 大多只走过放行方向；这里把每个导出函数的 guard 拒绝方向显式吃掉。
 * 断言全部取自源码 guard 的 return 表达式（WHITEBOX §16 对照表）。 */
static cogo_result wbng_once_probe(void *ctx)
{
    (void)ctx;
    return COGO_OK;
}

T_TEST(b_null_guards)
{
    /* blob contract: init() requires FRESH (all-zero) storage - a reused
     * stack slot can carry garbage that a lazy init may misread as an
     * in-flight BUSY (see WHITEBOX 16, slot-reuse hazard). memset first. */
    cogo_waitgroup wg0;
    memset(&wg0, 0, sizeof(wg0)); /* fresh-blob contract, see WHITEBOX 16 */
    cogo_options opt_saved, opt;
    char report[64];

    /* sync.h management plane */
    T_CHECK_EQ(cogo_mutex_init(NULL), COGO_EINVAL);
    /* NOTE: destroy(NULL) is EINVAL - the `if (!impl) return COGO_OK` inside
     * is the *uninitialized-slot* direction, NULL is rejected by the first
     * guard (probed, not assumed). */
    T_CHECK_EQ(cogo_mutex_destroy(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_is_locked(NULL), 0);
    T_CHECK_EQ(cogo_cond_init(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_cond_destroy(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_cond_notify_one(NULL), 0);
    T_CHECK_EQ(cogo_cond_notify_all(NULL), 0);
    T_CHECK_EQ(cogo_cond_waiter_count(NULL), 0);
    T_CHECK_EQ(cogo_cond_wait(NULL, NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_once_init(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_once_run(NULL, wbng_once_probe, NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_init(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_destroy(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_is_idle(NULL), 1);
    T_CHECK_EQ(cogo_waitgroup_init(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_waitgroup_add(NULL, 1), COGO_EINVAL);
    T_CHECK_EQ(cogo_waitgroup_count(NULL), 0);
    T_CHECK_EQ(cogo_waitgroup_wait(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_waitgroup_wait_ms(NULL, 0), COGO_EINVAL);
    T_CHECK_EQ(cogo_waitgroup_destroy(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_lock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_try_lock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_mutex_unlock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_rlock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_try_rlock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_wlock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_try_wlock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_runlock(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_rwmutex_wunlock(NULL), COGO_EINVAL);
    T_REQUIRE_EQ(cogo_waitgroup_init(&wg0), COGO_OK);
    T_CHECK_EQ(cogo_waitgroup_wait_ms(&wg0, -1), COGO_EINVAL);
    T_CHECK_EQ(cogo_waitgroup_destroy(&wg0), COGO_OK);

    /* blob ops are lazy-init: an all-zero blob is a FRESH slot, not an
     * error (probed). add() materializes the impl (count becomes 1), so
     * wait_ms times out and destroy refuses with EBADSTATE - the impl is
     * left behind (graveyard frees it at process exit). */
    {
        cogo_waitgroup wz;
        cogo_mutex mz;
        cogo_rwmutex rz;
        memset(&wz, 0, sizeof(wz));
        memset(&mz, 0, sizeof(mz));
        memset(&rz, 0, sizeof(rz));
        T_CHECK_EQ(cogo_mutex_lock(&mz), COGO_OK);      /* lazy init */
        T_CHECK_EQ(cogo_mutex_unlock(&mz), COGO_OK);
        T_CHECK_EQ(cogo_rwmutex_rlock(&rz), COGO_OK);   /* lazy init */
        T_CHECK_EQ(cogo_rwmutex_wunlock(&rz), COGO_EPERM); /* rlock held */
        T_CHECK_EQ(cogo_waitgroup_add(&wz, 1), COGO_OK);    /* lazy init */
        T_CHECK_EQ(cogo_waitgroup_count(&wz), 1);
        T_CHECK_EQ(cogo_waitgroup_wait_ms(&wz, 0), COGO_ETIMEDOUT);
        T_CHECK_EQ(cogo_waitgroup_destroy(&wz), COGO_EBADSTATE); /* count=1 */
    }

    /* timer.h management plane */
    T_CHECK_EQ(cogo_deadline_reset(NULL, 0), COGO_EINVAL);
    T_CHECK_EQ(cogo_deadline_cancel(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_deadline_expired(NULL), 1);
    T_CHECK_EQ(cogo_pacer_destroy(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_pacer_set_interval(NULL, 1000), COGO_EINVAL);
    T_CHECK_EQ(cogo_pacer_advance(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_timer_pending(NULL), 0);
    T_CHECK_EQ(cogo_timer_reschedule(NULL, (cogo_timer_id){0, 0}, 0), 0);
    T_CHECK(cogo_timer_after_ms(NULL, -1, NULL, NULL).id == 0);
    T_CHECK(cogo_scheduler_timer(NULL) == NULL);
    T_CHECK_EQ(cogo_timer_set_stop(NULL), COGO_EINVAL);

    /* chan/spsc management plane */
    T_CHECK_EQ(cogo_chan_close(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_chan_destroy(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_spsc_destroy(NULL), COGO_EINVAL);

    /* scheduler management plane (no scheduler started here) */
    T_CHECK_EQ(cogo_scheduler_start(NULL, 1, 1), COGO_EINVAL);
    T_CHECK_EQ(cogo_scheduler_stop(NULL), COGO_EINVAL);
    cogo_options_init(NULL);                    /* no-op on NULL */
    T_CHECK_EQ(cogo_set_options(NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_get_options(NULL), COGO_EINVAL);
    /* set_options(&ok) is only legal before library init; once any lazy
     * init has run it is EBADSTATE (probed) - the OK direction is covered
     * by the set-before-init probe in WHITEBOX 16, not by a suite case. */
    T_REQUIRE_EQ(cogo_get_options(&opt_saved), COGO_OK);
    cogo_options_init(&opt);
    T_CHECK_EQ(cogo_set_options(&opt), COGO_EBADSTATE);
    T_CHECK_EQ(cogo_task_cancel((cogo_id)0), COGO_ENOENT);
    T_CHECK_EQ(cogo_yield(), COGO_OK);          /* outside a coroutine: no-op */
    T_CHECK_EQ(cogo_set_task_name("x"), COGO_EPERM);
    T_CHECK(cogo_suspend().task_id == 0);       /* outside a coroutine: zero token */

    /* netio fd-plane guards: bad fd / zero events / NULL report */
    T_CHECK_EQ(cogo_fd_is_nonblocking(-1), 0);
    T_CHECK_EQ(cogo_fd_on_close(-1), COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_register(-1), COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_set_send_timeout(-1, 1000), COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_wait(-1, COGO_EV_READ, COGO_NO_DEADLINE, NULL),
               COGO_EINVAL);
    {
        int p[2];
        T_REQUIRE(b_pipe(p) == 0);
        T_CHECK_EQ(cogo_fd_wait(p[0], 0, COGO_NO_DEADLINE, NULL),
                   COGO_EINVAL);                 /* events == 0 */
        b_close(p[0]); b_close(p[1]);
    }
    T_CHECK_EQ(cogo_netio_describe(NULL, sizeof(report)), COGO_EINVAL);
    T_CHECK_EQ(cogo_netio_describe(report, 0), COGO_EINVAL);
    T_CHECK_EQ(cogo_netio_hook_active(NULL), 0);
}

T_MAIN_BEGIN
    T_CASE(b_sync_null_args)
    T_CASE(b_wg_value_domain)
    T_CASE(b_chan_create_domain)
    T_CASE(b_chan_close_idempotent)
    T_CASE(b_chan_rendezvous_try)
    T_CASE(b_spsc_domain)
    T_CASE(b_rwm_state_rules)
    T_CASE(b_once_contracts)
    T_CASE(b_once_propagate)
    T_CASE(b_once_os_self_deadlock_detected)
    T_CASE(b_token_domain)
    T_CASE(b_diag_never_null)
    T_CASE(b_timer_domain)
    T_CASE(b_deadline_domain)
    T_CASE(b_pacer_domain)
    T_CASE(b_fd_domain)
    T_CASE(b_coro_only_on_os_thread)
    T_CASE(b_null_guards)
    T_CASE(c_raw_chan_null_faults)
    T_CASE(c_raw_spsc_null_faults)
    T_CASE(c_raw_destroy_double_faults)
#if defined(_WIN32)
T_MAIN_END_EX(cgo_b_fault_dispatch)
#else
T_MAIN_END
#endif
