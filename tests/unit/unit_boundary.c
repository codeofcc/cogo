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
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

/* ---- raw-fault harness (POSIX) ----------------------------------------- */

#ifndef _WIN32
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
#endif /* !_WIN32 */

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

/* ---- c_*: raw hot-path faults (fork, POSIX only) ------------------------ */

#ifndef _WIN32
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
#endif /* !_WIN32 */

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
#ifndef _WIN32
    T_CASE(c_raw_chan_null_faults)
    T_CASE(c_raw_spsc_null_faults)
    T_CASE(c_raw_destroy_double_faults)
#endif
T_MAIN_END
