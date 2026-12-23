/*
 * cogo/internal.h - INTERNAL structures shared by library source files.
 * Not installed, not part of any ABI. Do not include from outside the
 * library: consumer builds see only include/ (src/ is a PRIVATE include
 * path in CMakeLists.txt).
 *
 * Locking model (v0.1): ONE global mutex g_lock guards every scheduler's
 * run queue, every task's state, and the id registry. Each scheduler has
 * its own condvar that its workers idle on. This is deliberately simple;
 * the upgrade path (per-scheduler locks, lock-free queues) does not change
 * any structure layout or the public API.
 *
 * Task state machine (all transitions under g_lock):
 *
 *   go()            worker pop        suspend()/yield()      wakeup()/cancel()
 *   ----> READY ---------> RUNNING -----------------> SUSPENDING
 *            ^  |                            (jump out; handle INVALID)
 *            |  | body returns                     |
 *            |  v                                  v  worker witnesses the
 *            | DONE <-----------------  park: handle = t.fctx
 *            |     (epoch++, free on     wake_flag? -> READY (requeued)
 *            |      worker)              else    -> PARKED
 *            |                                                     |
 *            +---- cancel(READY): unlink, free                     |
 *                  cancel(PARKED/SUSPENDING): canceled=1,          |
 *                  epoch++, requeue (resumes seeing canceled) <----+
 *
 * handle is valid (safe to jump to) iff state is READY or PARKED.
 * It is written exactly once per suspension, by the worker that received
 * the jump-out - never by the suspending task itself.
 */
#ifndef COGO_INTERNAL_H
#define COGO_INTERNAL_H

/* nanosleep/CLOCK_MONOTONIC/sigwait/pthread_sigmask are hidden under
 * -std=c11 (strict ANSI) unless _POSIX_C_SOURCE >= 199506L is defined
 * before <time.h> is first included (199506 adds the POSIX.1b sigwait
 * family over 199309). Must sit here, at the top of the internal header:
 * context.h/cogo.h are included below and may pull <time.h> in first
 * (os.h's own define would be too late). Library sources all include
 * internal.h first. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 199506L
#endif

#include "context.h"
#include "cogo/cogo.h"
#include "cogo/timer.h"
#include "os.h"

#define COGO_MAX_THREADS 256

/* Internal hook mechanism selector. The public API exposes only
 * cogo_hook_target via cogo_hook_install(); the implementation currently
 * always uses the STATIC symbol-wrapper layer on POSIX. Kept here for
 * describe/state bookkeeping and future backends. */
typedef enum cogo_hook_mode {
    COGO_HOOK_AUTO = 0,
    COGO_HOOK_DYNAMIC = 1,
    COGO_HOOK_STATIC = 2,
    COGO_HOOK_NONE = 3
} cogo_hook_mode;

/* Saturating absolute deadline for the *_for entry points (now + delta).
 * cogo_us is int64_t: clamping to (cogo_us)UINT64_MAX yields -1, which IS
 * COGO_NO_DEADLINE ("forever") - a saturated timer_after landed at -1 in
 * the heap (always "due" -> fired on the next dispatch pass) and a
 * saturated suspend_for slept forever. Clamp to COGO_US_MAX instead, and
 * detect the overflow in the signed domain (now + delta overflows int64 =
 * UB). delta <= 0 is a past deadline and is returned as now + delta
 * (Callers hand COGO_NO_DEADLINE to the _for wrappers explicitly; every
 * now >= 0, so no underflow). */
static inline cogo_us cogo_deadline_add_us(cogo_us now, cogo_us delta_us)
{
    if (delta_us > 0 && delta_us > COGO_US_MAX - now) {
        return COGO_US_MAX;
    }
    return now + delta_us;
}

/* Millisecond variant: compare before scaling so a huge delta_ms cannot
 * overflow delta_ms * 1000. Negative deltas are rejected by the callers;
 * clamp them to "now" instead of multiplying into overflow. */
static inline cogo_us cogo_deadline_add_ms(cogo_us now, cogo_ms delta_ms)
{
    if (delta_ms > 0 && delta_ms > (COGO_US_MAX - now) / 1000) {
        return COGO_US_MAX;
    }
    if (delta_ms <= 0) {
        return now;
    }
    return now + delta_ms * 1000;
}

/* timer.c: arm a TENTRY_WAKE for the current coroutine on the default
 * timer (shared by suspend_until and the chan deadline parks). Returns
 * {0,0} on failure; pair with cogo_timer_cancel and classify. */
cogo_timer_id cogo_timer_arm_wake(cogo_us deadline_us);

enum cogo_task_state {
    COGO_TASK_READY = 1,     /* in the run queue; handle valid            */
    COGO_TASK_RUNNING = 2,   /* executing on some worker; handle stale    */
    COGO_TASK_SUSPENDING = 3,/* inside suspend()/yield(), jumping out     */
    COGO_TASK_PARKED = 4,    /* parked on a wait; handle valid            */
    COGO_TASK_DONE = 5       /* body returned; waiting for worker to free */
};

typedef struct cogo_task cogo_task;
struct cogo_task {
    /* queue + registry links, g_lock held */
    struct cogo_task *qnext;
    struct cogo_task *reg_next;

    cogo_task_fn   fn;
    void          *ctx;
    void          *stack;
    uint32_t       stack_size;
    uint32_t       stack_total;   /* allocation bytes incl. guard pages;  */
                                  /* == stack_size without guard pages    */
    cogo_fctx      handle;        /* see state machine comment            */
    cogo_fctx      back;          /* ctx of the last resuming worker;     */
                                  /* yield/suspend/exit jump here. Lives  */
                                  /* in the task, NOT in TLS: TLS values  */
                                  /* that survive across jumps break on   */
                                  /* static glibc 2.27 multi-worker       */
                                  /* (libgo segfaults identically with    */
                                  /* clang AND gcc cross builds - not a   */
                                  /* codegen bug). Perf A/B (NOTES.md):   */
                                  /* ping-pong 0% diff; x86 all shapes    */
                                  /* within noise; concurrent migration   */
                                  /* ~8% FASTER (back rides the task cache*/
                                  /* line that settle already bounces, no */
                                  /* independent contention); only cost:  */
                                  /* self-yield on in-order arm64 +50ns.  */
                                  /* No order-of-magnitude gap -          */
                                  /* correctness wins. Do NOT move back   */
                                  /* into TLS.                            */
    cogo_scheduler *sched;
    cogo_id        id;
    uint64_t       epoch;         /* bumped on DONE and cancel-of-wait    */

#if defined(COGO_TSAN)
    void          *tsan_fiber;    /* TSan fiber handle (context.h);       */
                                  /* created with the task, destroyed     */
                                  /* with it. NULL outside -fsanitize=thread */
#define COGO_TSAN_FIBER_OF(t) ((t)->tsan_fiber)
#else
#define COGO_TSAN_FIBER_OF(t) ((void *)0)
#endif

    _Atomic uint64_t yield_count;
    _Atomic int    canceled;

    int            state;         /* cogo_task_state, g_lock held         */
    int            requeue_hint;  /* yield: park handler requeues us      */
    int            wake_flag;     /* wakeup landed during SUSPENDING      */
    int            suspended;     /* cogo_suspend() ran: bump epoch on    */
                                  /* re-dispatch (one-shot token)         */
    int            started;       /* jumped into at least once (g_lock)   */

    /* pending wakeup handover (cogo_wakeup's `then`), g_lock held */
    cogo_task_fn   then_fn;
    void          *then_ctx;

    void          *cls;           /* cogo_cls_get/set slot; zero-filled   */

    const char    *name;          /* not copied; must outlive the task    */
};

enum cogo_sched_state { COGO_SCHED_CREATED = 0, COGO_SCHED_RUNNING, COGO_SCHED_STOPPED };

/* Per-worker run queue: a CAS single-slot lane (Go's runnext) in front of
 * a small FIFO, plus the cv its popper idles on. Lock order is strictly
 * g_lock -> qs[].mu (never the reverse). The lane is the hot handoff: a
 * push CASes the task in and a pop exchanges it out with no mutex at all;
 * the FIFO+cv only serve overflow, foreign pushes and idle parking. */
typedef struct cogo_runq {
    cogo_os_mu           mu;        /* guards head/tail/len and cv sleeps */
    cogo_os_cv           cv;        /* popper parks here                  */
    cogo_task           *head, *tail;
    int                  len;       /* FIFO entries, mu held (lane extra) */
    _Atomic(cogo_task *) lane;      /* runnext slot (CAS in, exchange out)*/
    _Atomic int          sleepers;  /* poppers parked on cv               */
} cogo_runq;

struct cogo_scheduler {
    cogo_runq      qs[COGO_MAX_THREADS]; /* worker queues. Affinity model
                                         * (Go-like): a task is pushed to
                                         * the queue of the worker that
                                         * waker/creator runs on, lane
                                         * first - ping-pong pairs settle
                                         * onto one worker and hand off
                                         * through the lock-free lane. */
    cogo_os_thread *threads;      /* [max_threads], indexed by worker id  */
    void          *worker_args;  /* worker_arg[max_threads] (scheduler.c), owned */
                                 /* from start; freed in stop/rollback  */
    int           nthreads;       /* worker threads currently spawned,    */
                                  /* g_lock held (set 0 at stop drain)    */
    _Atomic int   nthreads_live;  /* snapshot workers read without g_lock */
    int           max_threads;    /* growth ceiling (dispatcher/g_lock)   */
    unsigned int  rr;             /* foreign-push round-robin, g_lock     */
    _Atomic int   state;          /* cogo_sched_state; workers read it    */
                                /* without g_lock (park/break check)      */
    _Atomic uint64_t live;        /* live coroutine count, g_lock held    */
    int           is_default;
    void         *timer_set;      /* lazy, owned by timer.c (opaque)      */
    cogo_os_thread dispatch_thread;
    int           dispatch_started; /* g_lock: dispatcher thread joined   */
    /* Per-worker dispatcher probes: running != 0 while the worker is      */
    /* inside a coroutine jump; mark_tick is refreshed at every jump entry */
    /* / return. A worker with running && now-mark_tick > cycle_timeout    */
    /* is "blocked" (long-running coroutine without a yield).             */
    _Atomic int      worker_running[COGO_MAX_THREADS];
    _Atomic uint64_t mark_tick[COGO_MAX_THREADS];
    /* start_here mode: worker slot 0 is the calling thread of
     * cogo_scheduler_start_here instead of a cogo_os_thread. There is no
     * handle to join/detach for it; stop waits for worker0_exited instead.
     * external_worker is written before RUNNING and never changes while
     * workers exist; worker0_exited is guarded by qs[0].mu. */
    int              external_worker;
    int              worker0_exited; /* qs[0].mu */
    cogo_os_cv       worker0_cv;     /* qs[0].mu: signals worker0_exited;
                                      * dedicated so a runq push's signal
                                      * cannot be stolen from a parked
                                      * worker by stop's waiter. */
};

/* g_lock ordering: nothing else may be held while taking it.
 * Secondary locks: a scheduler's qs[i].mu may be taken while g_lock is
 * held (pushes), but never the reverse. Workers hold qs[me].mu alone
 * (pop/steal/park); steal never takes g_lock and never touches a peer's
 * lane - the lane belongs to that worker's next wakeup. */
extern cogo_os_mu cogo_g_lock;

/* internal helpers for the sync layer (src/cogo/sync.c) */
int cogo_in_coroutine(void);              /* nonzero iff running as a coroutine */
cogo_suspend_token cogo_self_token(void); /* g_lock-guarded snapshot of {id,epoch} */

/* free every impl parked by the sync destroy() graveyard; call once after
 * all scheduler workers have joined (cogo_shutdown). */
void cogo_sync_zomb_reap(void);

/* guaranteed-delivery wake for sync primitives: unlike the public
 * cogo_wakeup, a notification landing while the target is still RUNNING
 * (pre-suspend window) leaves wake_flag set so the worker settle path
 * requeues it - a handoff must never be dropped. */
int cogo_wakeup_now(cogo_suspend_token token);

/* Same as cogo_wakeup_now with cogo_g_lock ALREADY held by the caller
 * (the locked body only; does not touch g_lock). Used by g_lock-rooted
 * waits (once) whose waiter nodes live on coroutine stacks and must be
 * woken before g_lock is released. */
int cogo_wakeup_now_locked(cogo_suspend_token token);

void cogo_fault_report(cogo_id id, cogo_result code, const char *name);
void cogo_set_last_error(const char *msg);

#endif /* COGO_INTERNAL_H */
