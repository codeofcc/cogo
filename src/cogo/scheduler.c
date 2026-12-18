/*
 * cogo/scheduler.c - coroutines, scheduler threads, suspend/wakeup.
 *
 * v0.1 scope and deliberate limits (see NOTES.md):
 *   - one global lock; per-scheduler condvars
 *   - fixed thread pool at min_threads (max > min accepted, growth is v0.2)
 *   - suspend_until/for and sleep_* arrive with the timer module
 *   - created schedulers are never freed (the public API has no destroy)
 */
#include "internal.h"
#include "os.h"

#include <stdatomic.h>

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(_WIN32)
#include <signal.h>
#endif
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* globals                                                             */
/* ------------------------------------------------------------------ */

cogo_os_mu cogo_g_lock = COGO_OS_MU_INIT;

enum { LIB_UNINIT = 0, LIB_READY, LIB_SHUTDOWN };
static int g_lib_state = LIB_UNINIT;              /* g_lock */
static int g_any_started = 0;                     /* g_lock */
static int g_custom_running = 0;                  /* custom schedulers RUNNING, g_lock */
static cogo_options g_options;                    /* g_lock */
static int g_options_set = 0;                     /* g_lock */

static cogo_scheduler g_default_sched;            /* static, never freed */

static _Atomic uint64_t g_id_counter = 0;         /* ids start at 1 */
static _Atomic uint64_t g_stat_created = 0, g_stat_done = 0, g_stat_canceled = 0;

/* id -> task registry: chained hash, g_lock held. A task unregisters when
 * its TCB is about to be freed; wakeup() only ever dereferences a task it
 * found here, under g_lock, so a freed task can never be reached. */
static cogo_task **g_reg_buckets;                 /* g_lock */
static size_t g_reg_cap = 0;                      /* g_lock */
/* First-level buckets live in BSS so the very first cogo_go() cannot fail
 * before the registry exists (an OOM there used to leave cap==0 and index
 * g_reg_buckets with SIZE_MAX).  Larger tables are heap-allocated. */
static cogo_task *g_reg_static[256];
static size_t g_reg_count = 0;                    /* g_lock */

/* per-thread coroutine state (scheduler-level). These are only read right
 * after being re-seeded on the same thread - never relied on across a
 * context switch. The resume context itself lives in task->back, NOT here:
 * see internal.h for the full rationale (TLS values that survive across
 * jumps break on static glibc 2.27 multi-worker; measured perf cost of the
 * task field is negligible in realistic shapes). TODO: tls_task/tls_sched/
 * tls_err are still TLS-based; same hazard class, migrate eventually. */
static COGO_THREAD_LOCAL cogo_task      *tls_task = NULL;
/* Snapshot of the RUNNING task's {id, epoch}, seeded on every resume and
 * cleared when the task leaves the CPU. Safe because cancel() never bumps
 * the epoch of a RUNNING task (only READY/SUSPENDING/PARKED), so the
 * snapshot cannot go stale while the coroutine is executing. Replaces the
 * g_lock round-trip the old cogo_self_token did on every sync call. */
static COGO_THREAD_LOCAL cogo_suspend_token tls_token = {0, 0};
/* cogo_cls slot for non-coroutine (plain OS thread) contexts. */
static COGO_THREAD_LOCAL void           *tls_cls_os = NULL;
static COGO_THREAD_LOCAL cogo_scheduler *tls_sched = NULL;
/* This thread's worker identity, if it runs a scheduler worker: the queue
 * index inside tls_worker_sch. Affinity-follow-waker pushes (wakeups and
 * requeues land on the waker's own queue, lane first) read these instead
 * of any per-task home - tasks have no home by design. -1/NULL outside. */
static COGO_THREAD_LOCAL int             tls_worker_id = -1;
static COGO_THREAD_LOCAL cogo_scheduler *tls_worker_sch = NULL;
#if defined(COGO_TSAN)
/* This worker's own TSan fiber handle.  Adopted on thread entry via
 * cogo_tsan_fiber_current() (the OS thread's implicit fiber): lock/alloc
 * metadata for the worker's own execution stays in one fiber this way.
 * Lives in TLS because every jump-back runs on the worker that owns it
 * (same-thread read, never crosses jumps). */
static COGO_THREAD_LOCAL void *tls_worker_fiber = NULL;
#else
/* Keeps the 4 cogo_ctx_jump call sites uniform; TSan jumps through it. */
#define tls_worker_fiber ((void *)0)
#endif

static COGO_THREAD_LOCAL char tls_err[160];

void cogo_set_last_error(const char *msg)
{
    snprintf(tls_err, sizeof tls_err, "%s", msg);
}

/* printf-style write into this thread's last_error buffer (tls_err). */
static void set_errf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tls_err, sizeof tls_err, fmt, ap);
    va_end(ap);
}

/* ---- per-thread stack cache (Go per-P mcache model) --------------- */
/* Coroutine stacks are uniform, large (default 64KiB) allocations with a
 * strictly paired alloc/free lifecycle. The worker that POPS a task
 * takes its stack from ITS OWN thread-local list and the worker that
 * finishes it returns it there - a stack buffer never crosses threads.
 * History (2026-12-11, A/B'd on the bench): a producer-side allocation
 * (with or without a global recycled list) put the 64KiB malloc/free on
 * 3-way concurrent glibc arena paths; arena-segment grow/trim churn
 * (strace: 1MiB heap-segment mmap/munmap storms, brk 4.5x) made spawn
 * ~2x slower than the all-under-g_lock baseline. The per-thread cache
 * removes the shared allocator from the hot path entirely: after
 * warm-up a spawn run makes no 64KiB malloc calls at all.
 * Bounded: at most COGO_STACK_TLS_CAP buffers per thread (overflow
 * frees to malloc). Workers drain their list at exit; non-worker
 * threads never put (the cancel/failure paths free directly), so
 * nothing leaks. */

#define COGO_STACK_TLS_CAP 8

typedef struct cogo_stack_node {
    struct cogo_stack_node *next;
    uint32_t size;
} cogo_stack_node;

static COGO_THREAD_LOCAL cogo_stack_node *tls_stack_fl;
static COGO_THREAD_LOCAL unsigned tls_stack_n;
static COGO_THREAD_LOCAL uint32_t tls_stack_fl_size;

/* Drain the per-thread stack cache: worker exit and size-class switch. */
static void stack_release(void *stack)
{
    if (!stack) {
        return;
    }
    if (g_options.stack_malloc_fn && g_options.stack_free_fn) {
        g_options.stack_free_fn(stack);
    } else {
        free(stack);
    }
}

static void tls_stack_drop_all(void)
{
    cogo_stack_node *n = tls_stack_fl;
    while (n) {
        cogo_stack_node *nx = n->next;
        free(n);
        n = nx;
    }
    tls_stack_fl = NULL;
    tls_stack_n = 0;
    tls_stack_fl_size = 0;
}

/* worker-side, after pop before the task runs. NULL = nothing usable
 * (cache empty or size class switched); the caller mallocs. */
static void *tls_stack_take(uint32_t size)
{
    if (tls_stack_fl && tls_stack_fl_size == size) {
        cogo_stack_node *n = tls_stack_fl;
        tls_stack_fl = n->next;
        tls_stack_n--;
        return (void *)n;
    }
    if (tls_stack_fl) {
        tls_stack_drop_all();
    }
    return NULL;
}

/* worker-side, from the DONE settle. */
static void tls_stack_put(void *stack, uint32_t size)
{
    cogo_stack_node *n = (cogo_stack_node *)stack;
    if (tls_stack_fl && tls_stack_fl_size != size) {
        tls_stack_drop_all();
    }
    if (tls_stack_n < COGO_STACK_TLS_CAP) {
        n->next = tls_stack_fl;
        n->size = size;
        tls_stack_fl = n;
        tls_stack_n++;
        tls_stack_fl_size = size;
    } else {
        free(n);
    }
}

/* First-call defaults (g_lock held): options -> defaults, state -> READY. */
static void lazy_init_locked(void)
{
    if (g_lib_state == LIB_UNINIT) {
        cogo_options_init(&g_options);
        g_lib_state = LIB_READY;
    }
}

/* ------------------------------------------------------------------ */
/* registry: id -> task lookup, all under g_lock                       */
/* ------------------------------------------------------------------ */

/* Knuth multiplicative hash; cap is a power of two. */
static size_t reg_hash(cogo_id id, size_t cap)
{
    return (size_t)((id * 2654435761u) & (cap - 1));
}

/* Quadruple the buckets. On calloc failure keep the old table - chaining
 * just gets longer, correctness is unaffected. */
static void reg_grow_locked(void)
{
    if (!g_reg_buckets) {
        g_reg_buckets = g_reg_static;
        g_reg_cap = sizeof(g_reg_static) / sizeof(g_reg_static[0]);
        return;
    }
    size_t new_cap = g_reg_cap * 4;
    cogo_task **nb = calloc(new_cap, sizeof *nb);
    if (!nb) {
        return; /* keep the old table; chaining just gets longer */
    }
    for (size_t i = 0; i < g_reg_cap; i++) {
        cogo_task *t = g_reg_buckets[i];
        while (t) {
            cogo_task *next = t->reg_next;
            size_t h = reg_hash(t->id, new_cap);
            t->reg_next = nb[h];
            nb[h] = t;
            t = next;
        }
    }
    if (g_reg_buckets != g_reg_static) {
        free(g_reg_buckets);
    }
    g_reg_buckets = nb;
    g_reg_cap = new_cap;
}

/* Grow at load factor 2.0 (chaining tolerates it; grow is an optimization,
 * never a correctness requirement). */
static void reg_insert_locked(cogo_task *t)
{
    if (g_reg_count + 1 > g_reg_cap * 2) {
        reg_grow_locked();
    }
    size_t h = reg_hash(t->id, g_reg_cap);
    t->reg_next = g_reg_buckets[h];
    g_reg_buckets[h] = t;
    g_reg_count++;
}

/* NULL if the table is empty or the id is not present (stale/finished ids
 * are legal input, callers treat NULL as "already gone"). */
static cogo_task *reg_find_locked(cogo_id id)
{
    if (!g_reg_cap) {
        return NULL;
    }
    cogo_task *t = g_reg_buckets[reg_hash(id, g_reg_cap)];
    while (t && t->id != id) {
        t = t->reg_next;
    }
    return t;
}

/* Tolerates a task that is already absent (idempotent unlink). */
static void reg_remove_locked(cogo_task *t)
{
    if (!g_reg_cap) {
        return;
    }
    cogo_task **pp = &g_reg_buckets[reg_hash(t->id, g_reg_cap)];
    while (*pp && *pp != t) {
        pp = &(*pp)->reg_next;
    }
    if (*pp) {
        *pp = t->reg_next;
        g_reg_count--;
    }
}

/* ------------------------------------------------------------------ */
/* run queues (g_lock -> qs[].mu, one-way)                             */
/* ------------------------------------------------------------------ */

/* FIFO ops, q->mu held. */
static void runq_fifo_push(cogo_runq *q, cogo_task *t)
{
    t->qnext = NULL;
    if (q->tail) {
        q->tail->qnext = t;
    } else {
        q->head = t;
    }
    q->tail = t;
}

/* FIFO pop: take the head (NULL when empty). */
static cogo_task *runq_fifo_pop(cogo_runq *q)
{
    cogo_task *t = q->head;
    if (!t) {
        return NULL;
    }
    q->head = t->qnext;
    if (!q->head) {
        q->tail = NULL;
    }
    t->qnext = NULL;
    return t;
}

/* queue index to push to on scheduler s: the caller's own worker queue
 * when the caller runs on one of s's workers (affinity-follow-waker, the
 * Go runqput/runnext model - ping-pong pairs settle onto one worker and
 * hand off through the lock-free lane), else a round-robin pick for
 * foreign OS threads. Callers hold g_lock. */
static int runq_waker(cogo_scheduler *s)
{
    return (tls_worker_sch == s) ? tls_worker_id : -1;
}

/* push a READY task. g_lock held. lane_ok=0 forces the FIFO: used by
 * go() - a lane-resident task must be started, so cancel's scan of
 * never-started tasks only has to walk FIFOs. */
static void runq_push_locked(cogo_scheduler *s, int waker, cogo_task *t,
                             int lane_ok)
{
    int nt = s->nthreads;
    int me = (waker >= 0 && waker < nt) ? waker
             : (nt > 0 ? (int)(s->rr++ % (unsigned)nt) : 0);
    cogo_runq *q = &s->qs[me];

    if (lane_ok) {
#ifndef COGO_RUNQ_NO_LANE
        cogo_task *old = NULL;
        if (atomic_compare_exchange_strong_explicit(&q->lane, &old, t,
                memory_order_release, memory_order_relaxed)) {
            /* the task sits in the lane; only a parked popper needs
             * waking, and it exchanges the lane first thing after
             * wakeup. sleepers is bumped before the parked popper's
             * final empty check (both under q->mu), so a push that
             * reads 0 knows nobody is between check and sleep. */
            if (atomic_load_explicit(&q->sleepers, memory_order_acquire)
                    > 0) {
                cogo_os_mu_lock(&q->mu);
                cogo_os_cv_signal(&q->cv);
                cogo_os_mu_unlock(&q->mu);
            }
            return;
        }
#endif /* COGO_RUNQ_NO_LANE */
    }
    cogo_os_mu_lock(&q->mu);
    runq_fifo_push(q, t);
    /* signal only when someone is actually parked: sleepers changes under
     * mu, so this read is race-free and a signal with no sleeper (the
     * common spawn-style case) never costs a futex syscall. */
    if (atomic_load_explicit(&q->sleepers, memory_order_relaxed) > 0) {
        cogo_os_cv_signal(&q->cv);
    }
    cogo_os_mu_unlock(&q->mu);
}

/* non-blocking pop: lane -> own FIFO -> one steal pass. Never parks,
 * never takes g_lock (safe to call with g_lock held: g_lock -> qs[].mu
 * is the legal order). Returns NULL when nothing is immediately
 * available - the caller decides between park and retry. */
static cogo_task *runq_try_pop(cogo_scheduler *s, int me, int nt)
{
    cogo_runq *q = &s->qs[me];
    cogo_task *t = NULL;
#ifndef COGO_RUNQ_NO_LANE
    t = atomic_exchange_explicit(&q->lane, NULL, memory_order_acquire);
    if (t) {
        return t;
    }
#endif
    t = NULL;
    cogo_os_mu_lock(&q->mu);
    t = runq_fifo_pop(q);
    cogo_os_mu_unlock(&q->mu);
    if (t) {
        return t;
    }
#ifndef COGO_RUNQ_NO_STEAL
    for (int k = 1; k < nt; k++) {
        cogo_runq *o = &s->qs[(me + k) % nt];
        /* mu mandatory: our lockless fast path below (and a peer's steal)
         * races this same FIFO otherwise - two poppers could both return
         * the same task (double-run). */
        cogo_os_mu_lock(&o->mu);
        t = runq_fifo_pop(o);
        cogo_os_mu_unlock(&o->mu);
        if (t) {
            return t;
        }
    }
#endif
    return NULL;
}

/* pop for worker `me` (nt = worker count snapshot taken at start).
 * Lane first, then own FIFO, then one steal pass over peer FIFOs (never
 * a peer's lane - that belongs to its next wakeup), then park on the cv
 * until a push lands or the scheduler stops. Never takes g_lock.
 * Returns NULL only when the scheduler is stopped and everything this
 * worker can reach has been drained. */
static cogo_task *runq_pop(cogo_scheduler *s, int me, int nt)
{
    cogo_runq *q = &s->qs[me];
    cogo_task *t = runq_try_pop(s, me, nt);
    int wake_peers = 0;
    if (t) {
        return t;
    }

    /* No spin-before-park: it was A/B'd (2026-12-11) and lost outright -
     * spawn +6x vs this park-immediately form and a cond livelock under
     * CPU pressure (spinning workers starve the producers' OS threads).
     * The park+signal handoff is cheap: the signal only fires when a
     * worker is actually parked (sleepers gate), and the producer's
     * push rate paces the wakeups. */

    cogo_os_mu_lock(&q->mu);
    atomic_fetch_add_explicit(&q->sleepers, 1, memory_order_relaxed);
    /* Park loop: re-check lane + FIFO under mu every wakeup and only
     * leave with a task or a stopped scheduler. Returning NULL while
     * running would make the worker break with tasks still queued
     * (spurious wakeups and cancel's queue-side unlink both land here). */
    for (;;) {
#ifndef COGO_RUNQ_NO_LANE
        t = atomic_exchange_explicit(&q->lane, NULL, memory_order_acquire);
        if (t) {
            break;
        }
#endif
        t = runq_fifo_pop(q);
        if (t) {
            break;
        }
        if (atomic_load_explicit(&s->state, memory_order_acquire)
                == COGO_SCHED_STOPPED) {
            /* Stop-drain contract (README "stop waits"): keep the worker
             * alive while any task is still live on this scheduler -
             * including coroutines parked on a deadline; their wake
             * requeues into THIS scheduler and must find a worker. A task
             * parked with no deadline keeps its worker forever, exactly
             * as the documented libgo caveat says. */
            if (atomic_load_explicit(&s->live, memory_order_acquire) == 0) {
                wake_peers = 1;
                break;
            }
        }
        cogo_os_cv_wait(&q->cv, &q->mu); /* releases mu while parked */
    }
    atomic_fetch_sub_explicit(&q->sleepers, 1, memory_order_relaxed);
    cogo_os_mu_unlock(&q->mu);

    if (wake_peers) {
        /* Stop-drain final wake: this worker observed live==0 after stop,
         * so no further task can ever appear on this scheduler. A peer
         * whose stop-broadcast landed while it was still busy (and which
         * then parked seeing live>0) would sleep forever. Locking each
         * qs[k].mu closes the check-then-wait window: a peer either saw
         * live==0 and is leaving, or is inside cv_wait and wakes now. */
        for (int k = 0; k < nt; k++) {
            cogo_runq *o = &s->qs[k];
            cogo_os_mu_lock(&o->mu);
            cogo_os_cv_bcast(&o->cv);
            cogo_os_mu_unlock(&o->mu);
        }
    }

    if (!t && atomic_load_explicit(&s->state, memory_order_acquire)
              == COGO_SCHED_STOPPED) {
        /* stopped: peers may have exited already - one last drain pass
         * over their lanes and FIFOs so nothing queued is abandoned */
#ifndef COGO_RUNQ_NO_LANE
        for (int k = 0; k < nt; k++) {
            cogo_runq *o = &s->qs[(me + k) % nt];
            t = atomic_exchange_explicit(&o->lane, NULL,
                                         memory_order_acquire);
            if (t) {
                return t;
            }
        }
#endif
#ifndef COGO_RUNQ_NO_STEAL
        for (int k = 1; k < nt; k++) {
            cogo_runq *o = &s->qs[(me + k) % nt];
            cogo_os_mu_lock(&o->mu);
            t = runq_fifo_pop(o);
            cogo_os_mu_unlock(&o->mu);
            if (t) {
                return t;
            }
        }
#endif
    }
    return t;
}

/* ------------------------------------------------------------------ */
/* faults                                                              */
/* ------------------------------------------------------------------ */

void cogo_fault_report(cogo_id id, cogo_result code, const char *name)
{
    cogo_options o;
    cogo_os_mu_lock(&cogo_g_lock);
    o = g_options;
    cogo_os_mu_unlock(&cogo_g_lock);

    switch (o.fault_policy) {
    case COGO_FAULT_LOG:
        fprintf(o.debug_output ? o.debug_output : stderr,
                "cogo: task %llu%s%s fault: %s\n",
                (unsigned long long)id, name ? " (" : "", name ? name : "",
                cogo_strerror(code));
        break;
    case COGO_FAULT_HOOK:
        if (o.fault_hook) {
            o.fault_hook(id, code, NULL, o.fault_hook_ctx);
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* task trampoline                                                     */
/* ------------------------------------------------------------------ */

/* First jump into a task: seed TLS identity, run the body, record DONE
 * under g_lock, then one-way jump back to the worker (which frees the
 * task). Never returns. */
static void task_tramp(cogo_transfer t)
{
    cogo_task *self = t.data;

    self->back = t.fctx;    /* seeded from the bridge transfer */
    tls_task = self;
    tls_sched = self->sched;
    tls_token.task_id = self->id;
    tls_token.epoch = self->epoch;

    cogo_result r = self->fn(self->ctx);
    cogo_os_mu_lock(&cogo_g_lock);
    self->state = COGO_TASK_DONE;
    self->epoch++;
    reg_remove_locked(self);
    self->sched->live--; /* atomic; workers read without g_lock */
    /* Canceled tasks were already counted at the cancel point (g_stat_
     * canceled); counting done here too would break the stats invariant
     * done + canceled <= created (observed live: smoke_sync "done+canceled
     * <= created" failed on every run since the cancel-stats went in). */
    if (!self->canceled) {
        atomic_fetch_add(&g_stat_done, 1);
    }
    cogo_os_mu_unlock(&cogo_g_lock);

    if (r != COGO_OK) {
        cogo_fault_report(self->id, r, self->name);
    }

    /* one-way exit; the worker that receives this frees us */
    cogo_ctx_jump(self->back, self, tls_worker_fiber);
    /* unreachable */
}

/* ------------------------------------------------------------------ */
/* worker threads                                                      */
/* ------------------------------------------------------------------ */

/* Per-worker worker context: queue index + worker-count snapshot (nthreads
 * is written under g_lock after the threads spawn, so workers take it from
 * here rather than racing the read). */
typedef struct {
    cogo_scheduler *s;
    int idx;
    int nt;
} worker_arg;

/* Settle a task that just jumped back to this worker (g_lock held):
 * free it if DONE, requeue it (READY, own queue - lane first) when a
 * wakeup/cancel landed during the SUSPENDING window, else park it.
 *
 * Call sites: the pop-success window (merged with the next assemble)
 * and - critically - BEFORE entering runq_pop's park. wakeup_now()
 * delivers to a SUSPENDING task by setting wake_flag alone (no push),
 * trusting this settle to requeue; parking with the settle still
 * pending strands the task in SUSPENDING forever (every worker
 * idle-parked, task in no queue, wake_flag unread). */
static void worker_settle_locked(cogo_scheduler *s, cogo_task *S,
                                 cogo_fctx back_fctx)
{
    tls_task = NULL;
    tls_sched = NULL;
    tls_token.task_id = 0;
    tls_token.epoch = 0;

    if (S->state == COGO_TASK_DONE) {
#if defined(COGO_TSAN)
        cogo_tsan_fiber_free(S->tsan_fiber);
#endif
        if (S->stack) {
            if (g_options.stack_malloc_fn) {
                stack_release(S->stack); /* stack_free_fn paired with malloc */
            } else {
                tls_stack_put(S->stack, S->stack_size);
            }
        }
        free(S);
    } else {
        S->handle = back_fctx; /* the only place a handle is written */
        /* a canceled task must resume so its waiter can observe it */
        if (S->requeue_hint || S->wake_flag || S->canceled) {
            S->requeue_hint = 0;
            S->wake_flag = 0;
            S->state = COGO_TASK_READY;
            runq_push_locked(s, tls_worker_id, S, 1);
        } else {
            S->state = COGO_TASK_PARKED;
        }
    }
}

/* Worker main loop: pop (settle first, park when empty) - the full pop/
 * park/settle protocol is documented on the runq invariants above. */
static void *worker_main(void *arg)
{
    /* arg points into the start-owned worker_arg[] (s->worker_args);
     * the array is freed in scheduler_stop / the start rollback path
     * after every worker has been joined - never here. */
    worker_arg wa = *(worker_arg *)arg;
    cogo_scheduler *s = wa.s;
    tls_worker_id = wa.idx;
    tls_worker_sch = s;
#if defined(COGO_TSAN)
    /* Adopt THIS OS stack's implicit fiber as the jump-back target.
     * Lock/alloc metadata for the worker's own execution is recorded in
     * that fiber by TSan already, so returning to it stays consistent;
     * creating a fresh fiber here instead would fork the worker's
     * metadata across two fibers. */
    tls_worker_fiber = cogo_tsan_fiber_current();
#endif

    /* The task jumped back from on the previous iteration, carried into
     * the loop-top settle pass. Settle runs under g_lock (the state
     * machine invariants are all g_lock-protected, exactly as before);
     * only the requeue destination changed: the settling worker's own
     * queue, lane-first, instead of the shared FIFO. Pop runs lockless:
     * lane -> own FIFO -> steal a peer's FIFO -> park on the per-worker
     * cv. A ping-pong pair converges onto one worker and hands off
     * through the lane with no global-lock admission at all. */
    cogo_task *settled = NULL;
    cogo_transfer back;

    for (;;) {
        /* pop OUTSIDE g_lock: the queues are the per-worker runqs (lane
         * CAS + own-FIFO mu + steal), none of which need g_lock. Keeping
         * the g_lock window to settle+assemble only minimizes hold time
         * and therefore contention with the producers' go() path. */
        cogo_task *T = runq_try_pop(s, wa.idx, wa.nt);
        if (!T) {
            /* About to park: reconcile the pending settle FIRST. A
             * wakeup landing while the task is SUSPENDING sets wake_flag
             * alone (no push) and trusts this settle to requeue - and
             * this is the last g_lock window before the park. g_lock ->
             * qs[].mu order holds: settle here, park after. */
            if (settled) {
                cogo_os_mu_lock(&cogo_g_lock);
                worker_settle_locked(s, settled, back.fctx);
                settled = NULL;
                cogo_os_mu_unlock(&cogo_g_lock);
            }
            T = runq_pop(s, wa.idx, wa.nt);
            if (!T) {
                /* NULL only when stopped and drained (runq_pop parks
                 * internally otherwise) */
                break;
            }
        }

        cogo_os_mu_lock(&cogo_g_lock);
        if (settled) {
            cogo_task *S = settled;
            worker_settle_locked(s, S, back.fctx);
            settled = NULL;
        }

#ifdef COGO_RUNQ_PROBE
        if (T->state != COGO_TASK_READY) {
            fprintf(stderr, "PROBE: pop task state=%d (expected READY=%d), "
                            "worker=%d\n", T->state, COGO_TASK_READY,
                            wa.idx);
            abort();
        }
#endif
        /* A resumed cogo_suspend() starts a new suspension generation: a
         * token from the previous park stays consumed (old tokens fail
         * the epoch check in cogo_wakeup). Yields do NOT bump: a token
         * captured via cogo_self_token() remains valid across yields
         * until the actual suspend it is meant to wake. */
        if (T->suspended) {
            T->epoch++;
            T->suspended = 0;
        }
        T->state = COGO_TASK_RUNNING;
        T->started = 1;

        cogo_task_fn then_fn = T->then_fn;
        void *then_ctx = T->then_ctx;
        T->then_fn = NULL;
        T->then_ctx = NULL;

        tls_task = T;
        tls_sched = T->sched;
        tls_token.task_id = T->id;
        tls_token.epoch = T->epoch;

        settled = T; /* the next loop-top pass settles this task */
        cogo_os_mu_unlock(&cogo_g_lock);

        /* `then` runs on the resuming thread, before the coroutine
         * continues; it must not suspend (public contract). */
        if (then_fn) {
            then_fn(then_ctx);
        }

        /* First run of this task takes the stack from THIS worker's TLS
         * cache (fill_task_stack): T is RUNNING, exclusively owned by
         * this worker, so the racy fields are safe to write unlocked. */
        if (!T->stack) {
            T->stack = tls_stack_take(T->stack_size);
            if (!T->stack) {
                T->stack = malloc(T->stack_size);
            }
            if (!T->stack) {
                /* stack OOM: retire without running; waiters observe
                 * DONE. Count as canceled to keep done+canceled<=created. */
                cogo_os_mu_lock(&cogo_g_lock);
                T->state = COGO_TASK_DONE;
                T->canceled = 1;
                T->epoch++;
                reg_remove_locked(T);
                T->sched->live--; /* atomic */
                atomic_fetch_add(&g_stat_canceled, 1);
                cogo_os_mu_unlock(&cogo_g_lock);
                stack_release(T->stack);
                free(T);
                tls_task = NULL;
                tls_sched = NULL;
                tls_token.task_id = 0;
                tls_token.epoch = 0;
                settled = NULL;
                continue;
            }
            T->handle = cogo_ctx_make((char *)T->stack + T->stack_size,
                                      T->stack_size, task_tramp);
#if defined(COGO_TSAN)
            T->tsan_fiber = cogo_tsan_fiber_new();
#endif
        }
        cogo_fctx h = T->handle;

        back = cogo_ctx_jump(h, T, COGO_TSAN_FIBER_OF(T));
        /* back from the task: parked, yielded, or finished - the loop
         * top re-locks and settles it together with the next pop. */
    }
    tls_stack_drop_all();
    /* tls_worker_fiber is the implicit fiber of this OS thread - TSan
     * owns its lifetime; nothing to free here. */
    return NULL;
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* sysconf(_SC_NPROCESSORS_ONLN) / GetSystemInfo; at least 1. */
static int cores_online(void)
{
#if defined(_WIN32)
    /* Win32 API equivalent of sysconf(_SC_NPROCESSORS_ONLN). */
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    long n = (long)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    return n > 0 ? (int)n : 1;
}

cogo_scheduler *cogo_default_scheduler(void)
{
    cogo_os_mu_lock(&cogo_g_lock);
    lazy_init_locked();
    g_default_sched.is_default = 1;
    cogo_os_mu_unlock(&cogo_g_lock);
    return &g_default_sched;
}

cogo_scheduler *cogo_scheduler_create(void)
{
    cogo_scheduler *s = calloc(1, sizeof *s);
    if (!s) {
        set_errf("scheduler_create: out of memory");
        return NULL;
    }
    /* qs[] mutexes/cvs come up zero-initialized (calloc), matching the
     * static default scheduler; nothing to init explicitly. */
    cogo_os_mu_lock(&cogo_g_lock);
    lazy_init_locked();
    cogo_os_mu_unlock(&cogo_g_lock);
    return s;
}

cogo_result cogo_scheduler_start(cogo_scheduler *s, int min_threads,
                                 int max_threads)
{
    if (!s) {
        set_errf("scheduler_start: NULL scheduler");
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&cogo_g_lock);
    lazy_init_locked();
    if (g_lib_state == LIB_SHUTDOWN) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("scheduler_start: library is shut down");
        return COGO_EBADSTATE;
    }
    if (s->state != COGO_SCHED_CREATED) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("scheduler_start: scheduler already started or stopped");
        return COGO_EBADSTATE;
    }
    if (min_threads == 0) {
        min_threads = cores_online();
    }
    if (max_threads == 0) {
        max_threads = min_threads;
    }
#if defined(COGO_TSAN)
    /*
     * TSan build: force a single worker.  llvm-21's TSan fiber runtime
     * SEGVs when a created fiber migrates between OS threads (pure-API
     * repro: experiments/diag_fc4.c - create_fiber on main, switch from
     * worker A, resume from worker B -> DEADLYSIGNAL inside TSan itself).
     * Single-worker form (diag_fc2/fc3) is clean, so under TSan we run
     * one worker and accept losing migration-coverage there; the plain
     * builds keep the real pool.  Revisit when the runtime is fixed.
     */
    if (min_threads > 1) {
        min_threads = 1;
    }
    max_threads = min_threads;
#endif
    if (min_threads < 1 || max_threads < min_threads) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("scheduler_start: bad thread bounds (%d, %d)", min_threads,
                 max_threads);
        return COGO_EINVAL;
    }
    if (min_threads > COGO_MAX_THREADS) {
        min_threads = COGO_MAX_THREADS;
    }
#if defined(_WIN32)
    /* 1 ms timer resolution: the default 15.6 ms system tick makes every
     * cond-timeout deadline (timer dispatch, suspend_until) late by up to
     * one tick (measured pacer behind2 = 14.7 ms). Symmetric end in stop. */
    timeBeginPeriod(1);
    /* Multi-worker is safe again as of m9: the context layer is fcontext
     * everywhere (the thread-bound Win32 Fiber backend with its
     * double-run scheduler-fiber crash is gone - see context.c). */
#endif
    s->threads = calloc((size_t)min_threads, sizeof *s->threads);
    if (!s->threads) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("scheduler_start: out of memory");
        return COGO_ENOMEM;
    }
    worker_arg *wargs = calloc((size_t)min_threads, sizeof *wargs);
    if (!wargs) {
        free(s->threads);
        s->threads = NULL;
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("scheduler_start: out of memory");
        return COGO_ENOMEM;
    }
    int spawned = 0;
    for (; spawned < min_threads; spawned++) {
        wargs[spawned].s = s;
        wargs[spawned].idx = spawned;
        wargs[spawned].nt = min_threads;
        if (cogo_os_thread_create(&s->threads[spawned], worker_main,
                                  &wargs[spawned]) != 0) {
            break;
        }
    }
    if (spawned < min_threads) {
        /* roll back: stop what we spawned (workers exit when their queue
         * and every peer FIFO drain), join, then restore CREATED so the
         * caller may retry with a smaller bound. The previous code only
         * broadcast the cv while leaving state CREATED - the woken
         * worker re-checked the loop condition and went right back to
         * sleep, hanging the join below. */
        s->nthreads = spawned;
        s->state = COGO_SCHED_STOPPED;
        for (int i = 0; i < spawned; i++) {
            /* Broadcast under qs[i].mu: workers check state under mu and
             * then wait on cv, so a signal without mu can land in that
             * gap and be lost, leaving join stuck forever. */
            cogo_os_mu_lock(&s->qs[i].mu);
            cogo_os_cv_bcast(&s->qs[i].cv);
            cogo_os_mu_unlock(&s->qs[i].mu);
        }
        cogo_os_thread *threads = s->threads;
        s->threads = NULL;
        cogo_os_mu_unlock(&cogo_g_lock);
        for (int i = 0; i < spawned; i++) {
            cogo_os_thread_join(threads[i]);
        }
        free(threads);
        free(wargs); /* joined workers no longer touch it */
        cogo_os_mu_lock(&cogo_g_lock);
        s->nthreads = 0; /* no workers remain; stop must see an empty pool */
        s->state = COGO_SCHED_CREATED; /* retryable again */
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("scheduler_start: thread create failed at %d", spawned);
        return COGO_ERROR;
    }

    s->nthreads = min_threads;
    s->max_threads = max_threads;
    s->worker_args = wargs; /* freed in scheduler_stop after the joins */
    s->state = COGO_SCHED_RUNNING;
    g_any_started = 1;
    if (!s->is_default) {
        g_custom_running++;
    }
    cogo_os_mu_unlock(&cogo_g_lock);
    return COGO_OK;
}

cogo_result cogo_start(int min_threads, int max_threads, int *cores_out)
{
    cogo_scheduler *s = cogo_default_scheduler();
    cogo_result r = cogo_scheduler_start(s, min_threads, max_threads);
    if (cores_out) {
        if (r == COGO_OK) {
            cogo_os_mu_lock(&cogo_g_lock);
            *cores_out = s->nthreads;
            cogo_os_mu_unlock(&cogo_g_lock);
        } else {
            *cores_out = 0;
        }
    }
    return r;
}

cogo_result cogo_scheduler_stop(cogo_scheduler *s)
{
    if (!s) {
        set_errf("scheduler_stop: NULL scheduler");
        return COGO_EINVAL;
    }
    /* If called from a coroutine running on this scheduler's own worker, we
     * cannot pthread_join ourselves (EDEADLK ignored -> remaining workers
     * wait for our task while we wait in join: deadlock).  Detach that one
     * thread; it finishes its current coroutine, drains, and exits on its
     * own because state is STOPPED. */
    int self_idx = (tls_worker_sch == s) ? tls_worker_id : -1;
    cogo_os_mu_lock(&cogo_g_lock);
    if (s->state == COGO_SCHED_STOPPED) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("scheduler_stop: already stopped");
        return COGO_EBADSTATE;
    }
    if (s->state == COGO_SCHED_RUNNING && !s->is_default &&
        g_custom_running > 0) {
        g_custom_running--;
    }
    s->state = COGO_SCHED_STOPPED;
    int n = s->nthreads;
    for (int i = 0; i < n; i++) {
        cogo_os_mu_lock(&s->qs[i].mu);
        cogo_os_cv_bcast(&s->qs[i].cv);
        cogo_os_mu_unlock(&s->qs[i].mu);
    }
    cogo_os_thread *threads = s->threads;
    s->threads = NULL;
    s->nthreads = 0;
    cogo_os_mu_unlock(&cogo_g_lock);
    /* join outside the lock; workers drain remaining queued tasks and
     * exit when the queue is empty (a coroutine parked forever keeps its
     * worker - documented libgo caveat, unchanged here). */
    for (int i = 0; i < n; i++) {
        if (i == self_idx) {
            cogo_os_thread_detach(threads[i]);
        } else {
            cogo_os_thread_join(threads[i]);
        }
    }
    free(threads);
    free(s->worker_args); /* worker_arg[] owned since start; joined now */
    s->worker_args = NULL;
#if defined(_WIN32)
    timeEndPeriod(1); /* symmetric with timeBeginPeriod in start */
#endif
    return COGO_OK;
}

int cogo_scheduler_is_running(cogo_scheduler *s)
{
    if (!s) {
        s = &g_default_sched; /* NULL = the default scheduler */
    }
    cogo_os_mu_lock(&cogo_g_lock);
    int r = (s->state == COGO_SCHED_RUNNING);
    cogo_os_mu_unlock(&cogo_g_lock);
    return r;
}

uint64_t cogo_scheduler_task_count(cogo_scheduler *s)
{
    if (!s) {
        s = &g_default_sched; /* NULL = the default scheduler */
    }
    cogo_os_mu_lock(&cogo_g_lock);
    uint64_t n = s->live;
    cogo_os_mu_unlock(&cogo_g_lock);
    return n;
}

int cogo_is_coroutine(void)
{
    return tls_task != NULL;
}

cogo_scheduler *cogo_current_scheduler(void)
{
    return tls_task ? tls_sched : NULL;
}

cogo_id cogo_current_task_id(void)
{
    return tls_token.task_id;
}

/* Coroutine-local storage. The slot rides the task (see internal.h), so it
 * is migration-safe by construction - the same reason `back` lives there. */
void *cogo_cls_get(void)
{
    if (tls_task) {
        return tls_task->cls;
    }
    return tls_cls_os;
}

void cogo_cls_set(void *p)
{
    if (tls_task) {
        tls_task->cls = p;
    } else {
        tls_cls_os = p;
    }
}

uint64_t cogo_current_yield_count(void)
{
    return tls_task ? atomic_load(&tls_task->yield_count) : 0;
}

/* ------------------------------------------------------------------ */
/* go / spawn_thread                                                   */
/* ------------------------------------------------------------------ */

/* Allocate a task header (g_lock held). stack < 4096 is refused (NULL).
 * Two stack shapes: custom stack_malloc_fn -> allocate + make context HERE;
 * default -> stack/handle stay NULL and the popping worker allocates them
 * (per-P mcache, see the stack-cache block comment). */
static cogo_task *task_alloc_locked(cogo_scheduler *s, cogo_task_fn fn,
                                    void *ctx, uint32_t stack_size,
                                    const char *name)
{
    cogo_task *t = calloc(1, sizeof *t);
    if (!t) {
        return NULL;
    }
    if (stack_size == 0) {
        stack_size = g_options.stack_size;
    }
    if (stack_size < 4096) {
        free(t);
        return NULL;
    }
    t->stack_size = stack_size;
    t->fn = fn;
    t->ctx = ctx;
    t->name = name;
    t->sched = s;
    t->id = atomic_fetch_add(&g_id_counter, 1) + 1;
    t->state = COGO_TASK_READY;
    if (g_options.stack_malloc_fn) {
        /* custom allocator: allocate at create time, as before */
        t->stack = g_options.stack_malloc_fn(stack_size);
        if (!t->stack) {
            free(t);
            return NULL;
        }
        t->handle = cogo_ctx_make((char *)t->stack + stack_size, stack_size,
                                  task_tramp);
        if (!t->handle) {
            stack_release(t->stack);
            free(t);
            return NULL;
        }
#if defined(COGO_TSAN)
        t->tsan_fiber = cogo_tsan_fiber_new();
        if (!t->tsan_fiber) {
            stack_release(t->stack);
            free(t);
            return NULL;
        }
#endif
    }
    /* malloc path: stack + context are taken by the worker that pops
     * the task (worker_main) so the 64KiB buffer never crosses threads;
     * until then stack/handle/tsan_fiber stay NULL (calloc) and every
     * consumer guards on stack != NULL (cancel, failure, settle). */
    return t;
}

/* Shared body of cogo_go / cogo_go_with: validate fn, resolve opts, then
 * the lockless alloc + g_lock commit described inline below. Returns the
 * task id, 0 on failure (cogo_last_error() says why). */
static cogo_id go_impl(cogo_scheduler *s, const cogo_go_opts *opts,
                       cogo_task_fn fn, void *ctx)
{
    if (!fn) {
        set_errf("go: NULL function");
        return 0;
    }
    uint32_t stack_size = 0;
    const char *name = NULL;
    if (opts) {
        stack_size = opts->stack_size;
        name = opts->name;
        if (opts->scheduler) {
            s = opts->scheduler;
        }
    }

    /* Fast path (library already initialized): allocate the task WITHOUT
     * g_lock. task_alloc touches only thread-safe globals (g_options,
     * g_id_counter, calloc) - never scheduler state; the 64KiB stack is
     * allocated later by the worker that pops the task. The racy state
     * reads only decide whether to pre-allocate; every decision that
     * matters is re-checked under g_lock, and a wasted task is freed
     * there. */
    cogo_task *t = NULL;
    if (s && g_lib_state == LIB_READY && s->state != COGO_SCHED_STOPPED) {
        t = task_alloc_locked(s, fn, ctx, stack_size, name);
    }
    cogo_os_mu_lock(&cogo_g_lock);
    lazy_init_locked();
    if (g_lib_state == LIB_SHUTDOWN) {
        cogo_os_mu_unlock(&cogo_g_lock);
        if (t) {
            stack_release(t->stack);
            free(t);
        }
        set_errf("go: library is shut down");
        return 0;
    }
    if (!s) {
        s = &g_default_sched;
    }
    if (s->state == COGO_SCHED_STOPPED) {
        cogo_os_mu_unlock(&cogo_g_lock);
        if (t) {
            stack_release(t->stack);
            free(t);
        }
        set_errf("go: scheduler is stopped");
        return 0;
    }
    if (!t) {
        t = task_alloc_locked(s, fn, ctx, stack_size, name);
        if (!t) {
            cogo_os_mu_unlock(&cogo_g_lock);
            set_errf("go: cannot allocate task (size %u)", stack_size);
            return 0;
        }
    }
    reg_insert_locked(t);
    s->live++; /* atomic; workers read without g_lock */
    atomic_fetch_add(&g_stat_created, 1);
    /* Lane-first, like every other push. A never-started task CAN now sit
     * in a lane, so cancel's READY scan must check the lane slot (via
     * CAS) before walking the FIFOs, and the stop-path drain exchanges
     * the lane too - both are in place. */
    runq_push_locked(s, runq_waker(s), t, 1);
    cogo_id id = t->id;
    cogo_os_mu_unlock(&cogo_g_lock);
    return id;
}

cogo_id cogo_go(cogo_task_fn fn, void *ctx)
{
    /* scheduler of the current coroutine, else the default scheduler */
    return go_impl(tls_task ? tls_task->sched : NULL, NULL, fn, ctx);
}

cogo_id cogo_go_with(const cogo_go_opts *opts, cogo_task_fn fn, void *ctx)
{
    cogo_scheduler *s = NULL;
    if (opts && opts->scheduler) {
        s = opts->scheduler;
    } else if (tls_task) {
        s = tls_task->sched;
    }
    return go_impl(s, opts, fn, ctx);
}

typedef struct {
    cogo_task_fn fn;
    void *ctx;
    cogo_id id;
} thread_arg;

/* Body of cogo_spawn_thread's detached thread: run fn, count it done,
 * fault-report non-OK returns, exit. Never touches scheduler state. */
static void *thread_main(void *p)
{
    thread_arg a = *(thread_arg *)p;
    free(p);

    cogo_result r = a.fn(a.ctx);
    atomic_fetch_add(&g_stat_done, 1);
    if (r != COGO_OK) {
        cogo_fault_report(a.id, r, NULL);
    }
    return NULL;
}

cogo_id cogo_spawn_thread(cogo_task_fn fn, void *ctx)
{
    if (!fn) {
        set_errf("spawn_thread: NULL function");
        return 0;
    }
    thread_arg *a = malloc(sizeof *a);
    if (!a) {
        set_errf("spawn_thread: out of memory");
        return 0;
    }
    a->fn = fn;
    a->ctx = ctx;
    a->id = atomic_fetch_add(&g_id_counter, 1) + 1;
    cogo_id id = a->id; /* read BEFORE create: the detached thread frees a */

    cogo_os_thread th;
    int rc = cogo_os_thread_create(&th, thread_main, a);
    if (rc != 0) {
        free(a);
        set_errf("spawn_thread: thread create failed (%d)", rc);
        return 0;
    }
    cogo_os_thread_detach(th);
    atomic_fetch_add(&g_stat_created, 1);
    return id;
}

void cogo_task_stats(uint64_t *created, uint64_t *done, uint64_t *canceled)
{
    if (created) {
        *created = atomic_load(&g_stat_created);
    }
    if (done) {
        *done = atomic_load(&g_stat_done);
    }
    if (canceled) {
        *canceled = atomic_load(&g_stat_canceled);
    }
}

/* ------------------------------------------------------------------ */
/* cancel                                                              */
/* ------------------------------------------------------------------ */

cogo_result cogo_task_cancel(cogo_id task_id)
{
    if (task_id == 0) {
        set_errf("task_cancel: bad id");
        return COGO_ENOENT;
    }
    cogo_result r;
    cogo_task *to_free = NULL;

    cogo_os_mu_lock(&cogo_g_lock);
    cogo_task *T = reg_find_locked(task_id);
    if (!T) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("task_cancel: no task %llu", (unsigned long long)task_id);
        return COGO_ENOENT;
    }
    int was_canceled = T->canceled;   /* cancel is idempotent: count once */
    switch (T->state) {
    case COGO_TASK_READY: {
        if (T->wake_flag) {
            /* held by a waker that is running `then` right now; it will
             * be queued after and must run to observe the cancel */
            T->canceled = 1;
            T->epoch++;
            if (!was_canceled) {
                atomic_fetch_add(&g_stat_canceled, 1);
            }
            r = COGO_OK;
            break;
        }
        if (T->started) {
            /* a YIELDED task sitting in the queue: it has a live stack
             * parked mid-coroutine. Freeing it here would silently kill
             * the coroutine before it can observe the cancel (the
             * contract says cancellation wakes the coroutine). Leave it
             * queued: the resume lands, cogo_task_canceled() turns 1,
             * the body unwinds cooperatively. */
            T->canceled = 1;
            T->epoch++;
            if (!was_canceled) {
                atomic_fetch_add(&g_stat_canceled, 1);
            }
            r = COGO_OK;
            break;
        }
        /* queued, never started: hunt it across every lane slot (CAS)
         * and every worker FIFO. If it is in none, it is mid-handoff:
         * dequeued by a worker that has
         * not yet marked it started. Leave that to the worker - the
         * body will jump in, observe the cancel and unwind; the settle
         * pass frees it, same as the started branch above. */
        cogo_scheduler *s = T->sched;
        /* Scan EVERY queue slot, not nthreads: before cogo_start (and
         * after stop) nthreads is 0 while go() still lands tasks in
         * qs[0]'s lane (runq_push_locked falls back to slot 0) - the
         * smoke cancel-ready-before-start test hit exactly that. The
         * extra slots are inert (no worker touches them), so walking
         * them under their mu is free of races. */
        int nt = COGO_MAX_THREADS;
        int found = 0;
        /* A never-started task can sit in a lane (go pushes lane-first):
         * try to take it out of every lane slot atomically before
         * walking the FIFOs. CAS expected=T -> NULL wins only if the
         * task is still parked in that slot; a loss means a worker has
         * consumed it (mid-handoff) or it was never there. */
        for (int i = 0; i < nt && !found; i++) {
            cogo_task *expected = T;
            if (atomic_compare_exchange_strong_explicit(&s->qs[i].lane,
                    &expected, NULL, memory_order_acq_rel,
                    memory_order_acquire)) {
                found = 1;
            }
        }
        for (int i = 0; i < nt && !found; i++) {
            cogo_runq *q = &s->qs[i];
            cogo_os_mu_lock(&q->mu);
            cogo_task **pp = &q->head;
            while (*pp && *pp != T) {
                pp = &(*pp)->qnext;
            }
            if (*pp) {
                *pp = T->qnext;
                if (q->tail == T) {
                    cogo_task *qq = q->head;
                    q->tail = NULL;
                    while (qq) {
                        q->tail = qq;
                        qq = qq->qnext;
                    }
                }
                found = 1;
            }
            cogo_os_mu_unlock(&q->mu);
        }
        if (found) {
            T->state = COGO_TASK_DONE;
            T->epoch++;
            if (!was_canceled) {
                atomic_fetch_add(&g_stat_canceled, 1);
            }
            T->canceled = 1;
            reg_remove_locked(T);
            s->live--; /* atomic */
            to_free = T;
        } else {
            /* mid-handoff: it will run to its first cancel check */
            T->canceled = 1;
            T->epoch++;
            if (!was_canceled) {
                atomic_fetch_add(&g_stat_canceled, 1);
            }
        }
        r = COGO_OK;
        break;
    }
    case COGO_TASK_SUSPENDING:
    case COGO_TASK_PARKED:
        T->canceled = 1;
        T->epoch++;
        if (T->state == COGO_TASK_PARKED) {
            T->state = COGO_TASK_READY;
            runq_push_locked(T->sched, runq_waker(T->sched), T, 1);
        }
        /* SUSPENDING: the worker finishing the park requeues canceled
         * tasks (worker checks T->canceled), so this always resumes. */
        if (!was_canceled) {
            atomic_fetch_add(&g_stat_canceled, 1);
        }
        r = COGO_OK;
        break;
    case COGO_TASK_RUNNING:
        if (!was_canceled) {
            atomic_fetch_add(&g_stat_canceled, 1);
        }
        T->canceled = 1;
        r = COGO_OK; /* runs to completion; poll cogo_task_canceled() */
        break;
    default: /* DONE */
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("task_cancel: task %llu already finished",
                 (unsigned long long)task_id);
        return COGO_ENOENT;
    }
    cogo_os_mu_unlock(&cogo_g_lock);

    if (to_free) {
#if defined(COGO_TSAN)
        cogo_tsan_fiber_free(to_free->tsan_fiber);
#endif
        if (to_free->stack) {
            stack_release(to_free->stack);
        }
        free(to_free);
    }
    return r;
}

int cogo_task_canceled(void)
{
    cogo_task *self = tls_task;
    return self ? atomic_load_explicit(&self->canceled, memory_order_relaxed)
                : 0;
}

/* ------------------------------------------------------------------ */
/* yield / suspend / wakeup                                            */
/* ------------------------------------------------------------------ */

cogo_result cogo_yield(void)
{
    cogo_task *self = tls_task;
    if (!self) {
        return COGO_OK; /* no-op outside a coroutine */
    }
    cogo_os_mu_lock(&cogo_g_lock);
    self->state = COGO_TASK_SUSPENDING;
    self->requeue_hint = 1;
    cogo_os_mu_unlock(&cogo_g_lock);
    atomic_fetch_add(&self->yield_count, 1);

    cogo_transfer t = cogo_ctx_jump(self->back, self, tls_worker_fiber);
    self->back = t.fctx;
    return COGO_OK;
}

cogo_suspend_token cogo_suspend(void)
{
    cogo_suspend_token tok = {0, 0};


    cogo_task *self = tls_task;
    if (!self) {
        set_errf("suspend outside a coroutine");
        return tok;
    }
    cogo_os_mu_lock(&cogo_g_lock);
    tok.task_id = self->id;
    tok.epoch = self->epoch;
    self->suspended = 1;
    self->state = COGO_TASK_SUSPENDING;
    cogo_os_mu_unlock(&cogo_g_lock);
    atomic_fetch_add(&self->yield_count, 1);

    cogo_transfer t = cogo_ctx_jump(self->back, self, tls_worker_fiber);
    self->back = t.fctx;
    return tok;
}

int cogo_wakeup(cogo_suspend_token token, cogo_task_fn then, void *then_ctx)
{
    if (token.task_id == 0) {
        return 0;
    }
    int resumed = 0, held = 0;
    cogo_os_mu_lock(&cogo_g_lock);
    cogo_task *T = reg_find_locked(token.task_id);
    if (T && T->epoch == token.epoch) {
        switch (T->state) {
        case COGO_TASK_PARKED:
            /* hold the task out of the run queue while `then` runs on
             * this (waking) thread, so the handoff lands strictly
             * before the coroutine body continues */
            T->state = COGO_TASK_READY;
            T->wake_flag = 1;
            held = 1;
            resumed = 1;
            break;
        case COGO_TASK_SUSPENDING:
            /* not fully parked yet: the worker finishing the park sees
             * wake_flag and requeues instead of parking. One-shot: a
             * second wakeup on the SAME suspension must return 0. */
            if (!T->wake_flag) {
                T->wake_flag = 1;
                resumed = 1;
            }
            break;
        default:
            /* READY (already queued - it will run and reconcile its own
             * state), RUNNING (body executing on some worker; the public
             * one-shot contract says an unread wakeup is dropped), DONE
             * (dead; reg cleanup owns it). Internal emitters that need a
             * guaranteed delivery use cogo_wakeup_now() instead. */
            break;
        }
    }
    cogo_os_mu_unlock(&cogo_g_lock);

    if (!resumed) {
        return 0;
    }
    /* `then` runs on the resuming (waking) thread, before the coroutine
     * continues; it must not suspend (public contract). */
    if (then) {
        then(then_ctx);
    }
    if (held) {
        cogo_os_mu_lock(&cogo_g_lock);
        T->wake_flag = 0;
        if (T->state == COGO_TASK_READY) {
            /* still queued-for-run (cancel of a held task only marks it) */
            runq_push_locked(T->sched, runq_waker(T->sched), T, 1);
        }
        cogo_os_mu_unlock(&cogo_g_lock);
    }
    return 1;
}

int cogo_token_is_valid(cogo_suspend_token token)
{
    if (token.task_id == 0) {
        return 0;
    }
    cogo_os_mu_lock(&cogo_g_lock);
    cogo_task *T = reg_find_locked(token.task_id);
    int valid = (T && T->epoch == token.epoch);
    cogo_os_mu_unlock(&cogo_g_lock);
    return valid;
}

/* Internal guaranteed-delivery wake, used by the sync primitives.
 *
 * Differs from the public cogo_wakeup in the pre-suspend window: a
 * notification that arrives while the target is RUNNING (body executing
 * on some worker, not yet suspended) leaves wake_flag set, so the
 * worker settle path requeues the task instead of parking it. Without
 * this, a mutex handoff that lands between a waiter's enqueue and its
 * suspend would drop the grant: the waiter would then queue a second
 * node behind a lock recorded as its own and sleep forever. */
/* Common body, caller holds cogo_g_lock. Lets g_lock-rooted code (once
 * completion) wake waiters while holding g_lock so waiter stack nodes
 * cannot be torn down under the wake walk. */
int cogo_wakeup_now_locked(cogo_suspend_token token)
{
    if (token.task_id == 0) {
        return 0;
    }
    int resumed = 0;
    cogo_task *T = reg_find_locked(token.task_id);
    if (T && T->epoch == token.epoch) {
        switch (T->state) {
        case COGO_TASK_PARKED:
            /* Fully parked: queuing it IS the wakeup. Do NOT set
             * wake_flag here - unlike cogo_wakeup's held path (which
             * clears the flag after `then`), this branch returns at
             * once, so the flag would survive into the coroutine's
             * NEXT suspend and the worker settle would bounce it
             * straight back out (a lost sleep: suspend_until then
             * misreads the fake wake as an external wakeup). The flag
             * is only for the SUSPENDING/RUNNING windows below. */
            T->state = COGO_TASK_READY;
            runq_push_locked(T->sched, runq_waker(T->sched), T, 1);
            resumed = 1;
            break;
        case COGO_TASK_SUSPENDING:
        case COGO_TASK_RUNNING:
            /* settle (SUSPENDING) or the next jump back (RUNNING) sees
             * wake_flag and requeues; RUNNING also covers the window
             * before the target first suspends. */
            T->wake_flag = 1;
            resumed = 1;
            break;
        default:
            /* READY: already in the run queue, nothing to deliver.
             * DONE: dead; reg cleanup owns it. */
            break;
        }
    }
    return resumed;
}

int cogo_wakeup_now(cogo_suspend_token token)
{
    if (token.task_id == 0) {
        return 0;
    }
    cogo_os_mu_lock(&cogo_g_lock);
    int resumed = cogo_wakeup_now_locked(token);
    cogo_os_mu_unlock(&cogo_g_lock);
    return resumed;
}

/* ------------------------------------------------------------------ */
/* misc public                                                         */
/* ------------------------------------------------------------------ */

cogo_result cogo_set_task_name(const char *name)
{
    cogo_task *self = tls_task;
    if (!self) {
        set_errf("set_task_name outside a coroutine");
        return COGO_EPERM;
    }
    cogo_os_mu_lock(&cogo_g_lock);
    self->name = name;
    cogo_os_mu_unlock(&cogo_g_lock);
    return COGO_OK;
}

cogo_us cogo_now_us(void)
{
#if defined(_WIN32)
    /* QueryPerformanceCounter, not winpthreads' clock_gettime: on the
     * cross-checked probe (wtick2) the two clocks agree in every thread
     * to the nanosecond, but QPC is read in one instruction with no
     * per-call allocation overhead and its frequency is a boot constant
     * (the lazy freq init has a benign write race). The LLP64 trap is
     * in the CONSUMERS, not here: `long` is 32 bits on Windows, so any
     * `long`/`atomic_long` timestamp truncates QPC-scale microseconds
     * and wraps after ~71 minutes - timer smoke "fired 114 minutes in
     * the past" was exactly that. Keep timestamps in uint64_t. */
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = f;
    }
    QueryPerformanceCounter(&c);
    {
        uint64_t q = (uint64_t)c.QuadPart;
        uint64_t f = (uint64_t)freq.QuadPart;
        /* Split before scaling: (q * 1e6) overflowed after ~21 days at
         * 10 MHz and ~9 days at 24 MHz, making the monotonic clock wrap. */
        return (cogo_us)((q / f) * 1000000ULL + ((q % f) * 1000000ULL) / f);
    }
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (cogo_us)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
#endif
}

int cogo_in_coroutine(void)
{
    return tls_task != NULL;
}

cogo_suspend_token cogo_self_token(void)
{
    /* lock-free: seeded on resume, cleared off-CPU; see tls_token note */
    return tls_token;
}

int cogo_version(void)
{
    return COGO_VERSION;
}

cogo_result cogo_init(const cogo_options *opt)
{
    cogo_os_mu_lock(&cogo_g_lock);
    if (g_lib_state == LIB_SHUTDOWN) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("init: library is shut down");
        return COGO_EBADSTATE;
    }
    if (opt) {
        g_options = *opt;
        g_options_set = 1;
    } else if (!g_options_set) {
        cogo_options_init(&g_options);
    }
    g_lib_state = LIB_READY;
    cogo_os_mu_unlock(&cogo_g_lock);
    return COGO_OK;
}

cogo_result cogo_shutdown(void)
{
    cogo_scheduler *d = &g_default_sched;
    cogo_os_mu_lock(&cogo_g_lock);
    if (g_lib_state == LIB_SHUTDOWN) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("shutdown: already shut down");
        return COGO_EBADSTATE;
    }
    int needs_stop = (d->state != COGO_SCHED_STOPPED);
    g_lib_state = LIB_SHUTDOWN;
    cogo_os_mu_unlock(&cogo_g_lock);

    if (needs_stop) {
        cogo_scheduler_stop(d);
    }
    /* The shared sync graveyard can only be reaped once no worker of any
     * scheduler can still be parked on a destroyed impl's mu. Default
     * workers are joined above; custom schedulers are the caller's to stop
     * (shutdown only owns the default one). If any is still running, keep
     * the zombies allocated until process exit rather than free memory a
     * live worker may still wake on. */
    cogo_os_mu_lock(&cogo_g_lock);
    int custom_alive = (g_custom_running > 0);
    cogo_os_mu_unlock(&cogo_g_lock);
    if (!custom_alive) {
        cogo_sync_zomb_reap();
    }
    /* every scheduler is stopped and joined: no settle can run anymore;
     * each worker drained its TLS stack cache at exit */
    return COGO_OK;
}

/* ---- signal-driven shutdown ------------------------------------------ */

#if !defined(_WIN32)
static atomic_int g_sigshut_on;

/* The watcher thread blocks on sigwait: the signal NEVER runs a handler,
 * so cogo_shutdown() (which takes cogo_g_lock and joins workers) is called
 * from a normal thread context - the async-signal-safe way to do this. */
static void *sigshut_thread(void *arg)
{
    (void)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    int sig = 0;
    if (sigwait(&set, &sig) != 0) {
        return NULL;
    }
    cogo_shutdown();
    return NULL;
}
#endif /* !_WIN32 */

/* Turn SIGINT/SIGTERM into a cogo_shutdown() on the default scheduler
 * (cogo.h contract). One watcher thread per process; re-calling is a
 * no-op OK. */
cogo_result cogo_install_signal_shutdown(void)
{
#if defined(_WIN32)
    set_errf("install_signal_shutdown: not on Windows yet (v0.1)");
    return COGO_EUNSUPPORTED;
#else
    if (atomic_load(&g_sigshut_on)) {
        return COGO_OK;                /* idempotent: one watcher only */
    }
    /* block first so delivery lands on sigwait, not the default action */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &set, NULL) != 0) {
        set_errf("install_signal_shutdown: pthread_sigmask failed");
        return COGO_EPERM;
    }
    if (atomic_exchange(&g_sigshut_on, 1) == 1) {
        return COGO_OK;                /* lost the race: watcher exists */
    }
    cogo_os_thread t;
    if (cogo_os_thread_create(&t, sigshut_thread, NULL) != 0) {
        atomic_store(&g_sigshut_on, 0);
        set_errf("install_signal_shutdown: watcher thread failed");
        return COGO_EPERM;
    }
    cogo_os_thread_detach(t);
    return COGO_OK;
#endif
}

void cogo_options_init(cogo_options *opt)
{
    if (!opt) {
        return;
    }
    memset(opt, 0, sizeof *opt);
    opt->stack_size = COGO_OPT_DEFAULT_STACK_SIZE;
    opt->cycle_timeout_us = COGO_OPT_DEFAULT_CYCLE_TIMEOUT_US;
    opt->dispatcher_thread_cycle_us = COGO_OPT_DEFAULT_DISPATCHER_US;
    opt->load_balance_rate = COGO_OPT_DEFAULT_LOAD_RATE;
    opt->epoll_event_size = COGO_OPT_DEFAULT_EPOLL_EVENTS;
    opt->fault_policy = COGO_FAULT_LOG;
}

cogo_result cogo_set_options(const cogo_options *opt)
{
    if (!opt) {
        set_errf("set_options: NULL options");
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&cogo_g_lock);
    if (g_lib_state == LIB_SHUTDOWN || g_any_started) {
        cogo_os_mu_unlock(&cogo_g_lock);
        set_errf("set_options: too late (started or shut down)");
        return COGO_EBADSTATE;
    }
    g_options = *opt;
    g_options_set = 1;
    if (g_lib_state == LIB_UNINIT) {
        g_lib_state = LIB_READY;
    }
    cogo_os_mu_unlock(&cogo_g_lock);
    return COGO_OK;
}

cogo_result cogo_get_options(cogo_options *out)
{
    if (!out) {
        set_errf("get_options: NULL out");
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&cogo_g_lock);
    lazy_init_locked();
    *out = g_options;
    cogo_os_mu_unlock(&cogo_g_lock);
    return COGO_OK;
}

const char *cogo_strerror(cogo_result r)
{
    switch (r) {
    case COGO_OK: return "ok";
    case COGO_ERROR: return "internal error";
    case COGO_EINVAL: return "invalid argument";
    case COGO_EAGAIN: return "resource temporarily unavailable";
    case COGO_EBUSY: return "resource busy";
    case COGO_ECLOSED: return "closed";
    case COGO_ETIMEDOUT: return "timed out";
    case COGO_ECANCELED: return "canceled";
    case COGO_ENOENT: return "no such task or handle";
    case COGO_EPERM: return "operation not permitted in this context";
    case COGO_ENOMEM: return "out of memory";
    case COGO_EBADSTATE: return "object in a state that forbids this call";
    case COGO_EUNSUPPORTED: return "not supported in this build";
    case COGO_EINTERNAL: return "internal invariant broken (bug)";
    default: return "unknown result code";
    }
}

const char *cogo_last_error(void)
{
    return tls_err[0] ? tls_err : "no error";
}

/* ---- white-box path probes (test builds only, see cogo/trace.h) ---- */
#if COGO_TEST_TRACE
#include "cogo/trace.h"
unsigned long cogo_tp[COGO_TP_MAX];
#endif

