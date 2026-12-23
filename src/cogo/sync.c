/*
 * sync.c - cogo_mutex / cogo_cond / cogo_waitgroup / cogo_once
 *
 * Coroutines park here; OS threads block on pthread primitives. Both are
 * first-class ([ANY] contract in sync.h) because real callers (vpc's SDL
 * audio callback) are plain threads that must share the same lock.
 *
 * Design invariants (do not "simplify" these away):
 *
 *  1. Wait nodes live on the waiting COROUTINE's stack. This is safe only
 *     because cancel() requeues a parked coroutine so it always RESUMES
 *     (scheduler.c: "a canceled task must resume") - the stack is therefore
 *     frozen-but-valid while parked and alive again before the node goes out
 *     of scope. A resumed waiter ALWAYS unlinks its own node (single-writer
 *     removal) and tolerates the node already having been unlinked.
 *
 *  2. publish-before-suspend: the node is enqueued (holding the waiter's
 *     token, obtained via cogo_self_token()) BEFORE cogo_suspend(), so a
 *     notifier that arrives after the enqueue can never miss the waiter.
 *     cogo_wakeup() then settles the SUSPENDING window via wake_flag.
 *
 *  3. Handoff: unlock() peeks the FIFO head, marks node->granted, records
 *     the new owner, then wakes. It never waits for the woken task. If the
 *     woken task had been canceled in the meantime, the resumed waiter sees
 *     granted=1 + canceled and RETURNS the lock inline before reporting
 *     COGO_ECANCELED - the lock can never be lost to a dead task.
 *
 *  4. Lock order: cogo_g_lock is the ROOT for scheduler state. Tokens and
 *     self identity are snapshotted BEFORE taking impl->mu (cogo_self_token
 *     locks g_lock). The one-way order impl->mu -> g_lock is used only by
 *     cogo_wakeup_now() when a notifier must hold impl->mu across the wake
 *     (see 4b); the scheduler never takes any sync impl->mu under g_lock.
 *
 *  4b. Waiter-node lifetime: nodes sit on the waiter's own stack, and a
 *     waiter resumed by cancel() can return and tear that stack down without
 *     waiting for the notifier's wakeup. A notifier that walks a chain of
 *     nodes (cond notify_all, waitgroup zero, rwmutex reader flock, once
 *     waiters) therefore must keep the chain's lock held while it reads
 *     each node's `next`/`tok` and calls cogo_wakeup_now(), and every waiter
 *     must re-acquire that same lock after suspend before it may return.
 *     Copying only `next` before waking (the old rule) is NOT enough: a
 *     cancel-woken waiter already running can free its node before the
 *     walk even reaches it.
 *
 *  5. Blob slots: _cogo_storage[0] is the init state word and
 *     _cogo_storage[1] holds the impl pointer once built. State word MAGIC =
 *     built (word 1 is then the impl pointer); SLOT_BUSY = a builder owns
 *     init (others yield); anything else = unbuilt (fresh zero blob or
 *     garbage takeover via CAS on word 0). The builder publishes slot=impl
 *     BEFORE word 0=MAGIC (release). CAS-on-hdr is what prevents split-brain:
 *     the old slot-word gate let a racer read hdr!=MAGIC + a just-stored
 *     slot=impl, mistake it for garbage and build a SECOND impl for the same
 *     blob (two threads held different mutex impls; cond_wait owner check
 *     returned EPERM). Zero-initialized storage works, per the COGO_*_INIT
 *     contract. cogo_once keeps its own single-word state (low 2 bits).
 *
 * Deadline variants: cogo_mutex_lock_until/lock_for, cogo_waitgroup_wait_ms
 * and the cond predicate/deadline trio (cond_wait_for/until/for_ms) all use
 * timer WAKE entries on coroutines and cv timed waits on OS threads.
 */
#include "cogo/sync.h"
#include "internal.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "os.h"

#define SLOT_BUSY ((uint64_t)-1)
/* Sentinel in blob word 0: "this blob was built by cogo". Word 1 holds
 * the impl pointer. Anything else in word 0 (fresh zeroed blob, stale
 * stack garbage, blob of a different type) reads as uninitialized. */
#define SLOT_MAGIC 0xC06FC0B1C06FC0B1ULL

/* ------------------------------------------------------------------ */
/* blob slot helpers: word 0 = magic sentinel, word 1 = impl ptr/busy  */
/* ------------------------------------------------------------------ */

/* The impl pointer, or NULL when the blob is not ours: zero (never
 * inited), SLOT_BUSY (concurrent init in flight), or garbage magic. */
static void *slot_ptr(const uint64_t *blob)
{
    if (atomic_load_explicit((_Atomic uint64_t *)(uintptr_t)blob,
                             memory_order_acquire) != SLOT_MAGIC) {
        return NULL;                       /* not built by us: garbage    */
    }
    uint64_t v = atomic_load_explicit((_Atomic uint64_t *)(uintptr_t)(blob + 1),
                                      memory_order_relaxed);
    return (v == 0 || v == SLOT_BUSY) ? NULL : (void *)(uintptr_t)v;
}

/* Build-on-demand. `build` initializes pthread members; must not suspend.
 * hdr is the single init state word: MAGIC = built, SLOT_BUSY = a builder
 * owns init, anything else = unbuilt (zero fresh blob or garbage takeover).
 * The old protocol used the slot word as the CAS gate and published with
 * slot=impl THEN hdr=MAGIC - a second thread could read hdr!=MAGIC and the
 * freshly stored slot=impl in that window, mistake it for a garbage blob,
 * overwrite slot with SLOT_BUSY and build a SECOND impl. Two threads then
 * held "the same" static mutex through different impls (split-brain: lock
 * succeeds, cond_wait's owner check fails EPERM, shutdown hangs). Publishing
 * slot first and hdr MAGIC release LAST, with the CAS on hdr, closes it. */
static void *slot_lazy_init(uint64_t *blob, size_t impl_size, void (*build)(void *))
{
    _Atomic uint64_t *hdr  = (_Atomic uint64_t *)(uintptr_t)blob;
    _Atomic uint64_t *slot = (_Atomic uint64_t *)(uintptr_t)(blob + 1);
    for (;;) {
        uint64_t h = atomic_load_explicit(hdr, memory_order_acquire);
        if (h == SLOT_MAGIC) {
            uint64_t v = atomic_load_explicit(slot, memory_order_relaxed);
            return (v == 0 || v == SLOT_BUSY) ? NULL
                                              : (void *)(uintptr_t)v;
        }
        if (h == SLOT_BUSY) {
            cogo_os_yield();               /* someone else is building    */
            continue;
        }
        uint64_t expect = h;
        if (!atomic_compare_exchange_strong(hdr, &expect, SLOT_BUSY)) {
            cogo_os_yield();
            continue;
        }
        void *impl = calloc(1, impl_size);
        if (!impl) {
            atomic_store_explicit(hdr, 0, memory_order_relaxed);
            return NULL;
        }
        build(impl);
        atomic_store_explicit(slot, (uint64_t)(uintptr_t)impl,
                              memory_order_relaxed);
        atomic_store_explicit(hdr, SLOT_MAGIC, memory_order_release);
        return impl;
    }
}

/* Detach: blob goes back to "unbuilt" so it can be re-inited. hdr first
 * (new readers see NULL immediately), then the slot word. A caller that
 * already grabbed the old impl is covered by the graveyard below. */
static void slot_clear(uint64_t *blob)
{
    atomic_store_explicit((_Atomic uint64_t *)(uintptr_t)blob, 0,
                          memory_order_relaxed);
    atomic_store_explicit((_Atomic uint64_t *)(uintptr_t)(blob + 1), 0,
                          memory_order_relaxed);
}

/* ------------------------------------------------------------------ */
/* graveyard: impls whose destroy() raced a still-blocked caller       */
/* ------------------------------------------------------------------ */
/* destroy() checks "no waiters" then frees, but a caller that already
 * read the slot and is parked INSIDE the impl's mu_lock wakes up only
 * after free() - it would lock/read/write freed memory (observed on
 * x86: wg mu words overwritten by tcache, owner=garbage, HANG in
 * shutdown join). Park destroyed impls in a graveyard instead: the
 * memory stays valid, the racing caller takes the lock, sees dying
 * (wg) or finishes on a dead-but-valid object (mux/cond), and bails.
 * Reaped once at shutdown, after all workers have joined. */

typedef struct sync_zomb {
    void *p;
    struct sync_zomb *next;
} sync_zomb;

static sync_zomb *g_sync_zombs;                  /* cogo_g_lock */

/* Park an impl pointer on the destroy graveyard (g_lock is ROOT: take
 * bare); cogo_sync_zomb_reap() frees them after shutdown. malloc failure
 * leaks the impl rather than use-after-free it. */
static void sync_zomb_add(void *p)               /* g_lock is ROOT: take bare */
{
    sync_zomb *z = malloc(sizeof *z);
    if (!z) {
        return;                                  /* leak the impl, stay safe  */
    }
    cogo_os_mu_lock(&cogo_g_lock);
    z->p = p;
    z->next = g_sync_zombs;
    g_sync_zombs = z;
    cogo_os_mu_unlock(&cogo_g_lock);
}

void cogo_sync_zomb_reap(void)
{
    cogo_os_mu_lock(&cogo_g_lock);
    sync_zomb *z = g_sync_zombs;
    g_sync_zombs = NULL;
    cogo_os_mu_unlock(&cogo_g_lock);
    while (z) {
        sync_zomb *n = z->next;
        free(z->p);
        free(z);
        z = n;
    }
}

/* ------------------------------------------------------------------ */
/* shared wait-node list (FIFO)                                        */
/* ------------------------------------------------------------------ */

typedef struct swait {
    cogo_suspend_token tok;
    struct swait      *next;
    int                granted;   /* written only by the mutex handoff  */
    cogo_us            enq_us;    /* when this waiter first queued      */
} swait;

typedef struct swait_list {
    swait *head, *tail;
} swait_list;

/* FIFO append (impl mu held). Nodes live on the waiter's stack/frame. */
static void swait_push(swait_list *l, swait *w)
{
    w->next = NULL;
    if (l->tail) {
        l->tail->next = w;
    } else {
        l->head = w;
    }
    l->tail = w;
}

/* Remove w; returns 0 if someone else already unlinked it. */
static int swait_unlink(swait_list *l, swait *w)
{
    swait **pp = &l->head;
    while (*pp) {
        if (*pp == w) {
            *pp = w->next;
            if (w->next == NULL) {         /* w was the tail: recompute    */
                swait *t = l->head;
                l->tail = NULL;
                while (t) {
                    l->tail = t;
                    t = t->next;
                }
            }
            return 1;
        }
        pp = &(*pp)->next;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* mutex                                                               */
/* ------------------------------------------------------------------ */

typedef struct mux_impl {
    cogo_os_mu  mu;         /* guards q, n_os, owner_tid           */
    /* mu_os + os_wake_pending: OS-thread park channel. pthread_cond_wait
     * needs a real mutex it can release while sleeping, so OS waiters park
     * on cv_os/mu_os. The unlocker posts os_wake_pending under mu_os (after
     * dropping mu) so a signal fired between the waiter's mu checks cannot
     * be lost. Lock order: mu -> mu_os, never the reverse. */
    cogo_os_mu  mu_os;
    int         os_wake_pending;
    cogo_os_cv  cv_os;      /* OS-thread waiters                  */
    swait_list      q;
    _Atomic int     state;  /* bit0 = locked; bits 1.. = waiters.  */
                            /* Go-sync.Mutex style: fast paths run */
                            /* outside mu with a single CAS.       */
    int             n_os;
    _Atomic int     starving;   /* a waiter starved: unlock must   */
                                /* hand off (Go's starving mode).  */
                                /* mu-guarded; set by a waiter that*/
                                /* re-raced and lost, cleared when */
                                /* the lock reaches a non-starved  */
                                /* waiter or an uncontended taker. */
    _Atomic uint64_t owner_task; /* 0 = an OS thread holds it      */
    cogo_os_tid     owner_tid;
} mux_impl;

#define MUX_LOCKED  1
#define MUX_WAITER  2   /* increment per queued waiter */

#ifndef COGO_MUTEX_SPIN
#define COGO_MUTEX_SPIN 64     /* probes before falling into the slow path */
#endif

/* A coro waiter that has queued longer than this and then lost the
 * re-race marks the mutex starving: unlocks switch from release+wake
 * (free-for-all, fast when critical sections are short) to a strict
 * handoff chain (fast when a holder yields inside its critical section
 * and re-racing would just burn scheduling events). Mirrors Go's
 * sync.Mutex starving threshold of 1ms. */
#ifndef COGO_MUX_STARVE_US
#define COGO_MUX_STARVE_US 1000
#endif

/* Diagnostic build only (-DCOGO_SYNC_DEBUG_EC): internal pthread mutexes
 * become PTHREAD_MUTEX_ERRORCHECK. Misuse (unlock without ownership,
 * double unlock, self-deadlock) then returns EBUSY/EPERM/EDEADLK instead
 * of silently corrupting the futex word, and glibc records __owner so a
 * post-mortem (gdb) can name the holder of a stuck lock. */
#if defined(COGO_SYNC_DEBUG_EC) && !defined(_WIN32)
static void dbg_ec_mu_init(pthread_mutex_t *mu)
{
    pthread_mutexattr_t at;
    pthread_mutexattr_init(&at);
    pthread_mutexattr_settype(&at, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(mu, &at);
    pthread_mutexattr_destroy(&at);
}
#endif


/* slot_lazy_init build callback: construct the mutex impl members. */
static void mux_build(void *p)
{
    mux_impl *m = p;
#if defined(COGO_SYNC_DEBUG_EC) && !defined(_WIN32)
    dbg_ec_mu_init(&m->mu);     /* errorcheck: glibc records __owner */
#else
    cogo_os_mu_init(&m->mu);    /* abstraction, not raw pthread */
#endif
    cogo_os_mu_init(&m->mu_os);
    m->os_wake_pending = 0;
    cogo_os_cv_init(&m->cv_os);
}

/* Mutex blob -> impl, building it on first touch (never returns NULL:
 * lazy init either reuses, builds, or takes over garbage). */
static mux_impl *mux_of(cogo_mutex *m)
{
    return slot_lazy_init(m->_cogo_storage, sizeof(mux_impl), mux_build);
}

/* Who the caller is, snapshotted OUTSIDE impl->mu (g_lock is the root). */
typedef struct whoami {
    int       coro;
    uint64_t  task_id;      /* valid iff coro */
    int       os_is_me;     /* tid equality check  */
} whoami;

/* Snapshot who the caller is BEFORE taking any impl lock (cogo_self_token
 * takes g_lock, and g_lock is the root of the lock order). */
static whoami whoami_now(void)
{
    whoami w;
    w.coro = cogo_in_coroutine();
    if (w.coro) {
        w.task_id = cogo_self_token().task_id;
        w.os_is_me = 0;
    } else {
        w.task_id = 0;
        w.os_is_me = cogo_os_tid_equal(cogo_os_tid_self(), cogo_os_tid_self());
    }
    return w;
}

/* Does `me` match the recorded holder? Coroutines compare task ids; OS
 * threads compare tids (owner_task == 0 marks an OS holder). */
static int mux_owner_is_me(const mux_impl *m, const whoami *me)
{
    if (me->coro) {
        return m->owner_task != 0 && m->owner_task == me->task_id;
    }
    return m->owner_task == 0 && me->os_is_me &&
           cogo_os_tid_equal(m->owner_tid, cogo_os_tid_self());
}

/* Transfer the lock to the FIFO head, or release it. Caller holds m->mu.
 * Returns 1 + token when a coroutine waiter was handed the lock. */
/* Both release helpers set *os_post when OS-thread waiters exist: the
 * caller must, AFTER dropping m->mu, post the wake under m->mu_os
 * (pending flag + cv_signal). Zero on quiet release. */
static int mux_handoff_locked(mux_impl *m, cogo_suspend_token *out,
                              int *os_post)
{
    swait *h = m->q.head;
    if (h) {
        m->q.head = h->next;
        if (!m->q.head) {
            m->q.tail = NULL;
        }
        h->next = NULL;
        h->granted = 1;
        atomic_store(&m->owner_task, h->tok.task_id);
        atomic_fetch_sub(&m->state, MUX_WAITER);
        /* Starving recovery: the lock just reached a waiter through the
         * handoff chain. If that waiter has not actually waited long,
         * the contention was transient - return the mutex to the
         * release+wake regime. (A still-hungry head that re-queues will
         * re-raise the flag in the lock slow path.) */
        if (cogo_now_us() - h->enq_us <= COGO_MUX_STARVE_US) {
            atomic_store_explicit(&m->starving, 0, memory_order_relaxed);
        }
        *os_post = 0;
        *out = h->tok;
        return 1;
    }
    /* Same ordering rule as mux_release_wake_locked: owner 0 before the
     * LOCKED bit clears, so a fast-path acquirer's owner store always
     * lands after it (ghost-hold prevention, see there). */
    atomic_store(&m->owner_task, 0);
    atomic_fetch_and(&m->state, ~MUX_LOCKED);
    *os_post = m->n_os > 0;
    out->task_id = 0;
    return 0;
}

/* Release WITHOUT transferring ownership: clear the LOCKED bit, pop the
 * FIFO head and wake it ungranted - it re-runs its whole race on resume
 * (pushing itself back if it loses), which the resume protocol already
 * treats as a spurious wake. Spinners may claim the free lock in the
 * window, so the lock flows to whoever is actually running instead of
 * being pinned to a parked task (Go's non-starving futex semantics).
 * The owner_task clear below can clobber a spinner's fresh owner store;
 * that is benign - the spinner's next unlock falls to the slow path,
 * which tolerates owner_task==0. Stale nonzero owner ids are NOT
 * benign: they alias the "handoff predates suspend" check on re-lock.
 * Caller holds m->mu. */
static int mux_release_wake_locked(mux_impl *m, cogo_suspend_token *out,
                                   int *os_post)
{
    swait *h = m->q.head;
    if (h) {
        m->q.head = h->next;
        if (!m->q.head) {
            m->q.tail = NULL;
        }
        h->next = NULL;                /* granted stays 0: re-race       */
        atomic_fetch_sub(&m->state, MUX_WAITER);
        *out = h->tok;
    }
    /* Clear the owner BEFORE dropping the LOCKED bit, both while still
     * under mu. Ordering invariant: owner_task=0 must be visible to any
     * new acquirer before the lock can look free. A fast-path acquirer
     * (CAS 0->LOCKED, then stores its own owner) synchronizes with this
     * RMW on state, so once its CAS wins, its owner store lands after
     * this 0 and cannot be clobbered. Storing 0 AFTER the clear (an
     * earlier revision) let this 0 land on top of the new owner's
     * store, leaving LOCKED set with owner_task==0 - a ghost hold: a
     * coro holder then fails cond_wait's owner check forever (EPERM
     * spin wedge, observed live: every thread parked, one coro burning
     * CPU in the test's wait loop), and the unlock path's owner==0
     * trust lets any OS thread release the coro's lock (double-hold,
     * lost critical-section updates). The 0 store also prevents a
     * stale nonzero owner from aliasing the slow path's "handoff
     * predates suspend" check on re-lock. */
    atomic_store_explicit(&m->owner_task, 0, memory_order_relaxed);
    atomic_fetch_and(&m->state, ~MUX_LOCKED);
    *os_post = m->n_os > 0;
    return h != NULL;
}

/* A waiter popped ungranted by mux_release_wake_locked is the baton
 * holder even though it owns nothing: the unlocker cleared LOCKED and
 * expects the woken head to re-race. If the head instead leaves for good
 * (canceled, deadline fired) or fails to park, it MUST pass the baton on -
 * otherwise the lock stays free with other waiters still queued behind it
 * and nobody will ever wake them (observed: soak hung at shutdown with
 * every worker idle after a lock_for() deadline / cancel raced an unlock).
 * Under mu: if the lock is still free, wake the next head (or the OS
 * waiters) exactly like an unlock would. If someone already claimed the
 * lock, that owner drains the queue on its own unlock. */
static void mux_pass_baton(mux_impl *mi)
{
    cogo_suspend_token next;
    int woke = 0, os_post = 0;
    cogo_os_mu_lock(&mi->mu);
    if (!(atomic_load(&mi->state) & MUX_LOCKED) &&
        (mi->q.head != NULL || mi->n_os > 0)) {
        woke = mux_release_wake_locked(mi, &next, &os_post);
    }
    cogo_os_mu_unlock(&mi->mu);
    if (os_post) {
        cogo_os_mu_lock(&mi->mu_os);
        mi->os_wake_pending = 1;
        cogo_os_cv_signal(&mi->cv_os);
        cogo_os_mu_unlock(&mi->mu_os);
    }
    if (woke) {
        cogo_wakeup_now(next);
    }
}

/* honor_cancel=1 (public cogo_mutex_lock): a canceled waiter wakes and
 * returns ECANCELED without taking the lock (handing it on if granted).
 * honor_cancel=0 (cond_wait retake): cancellation is ignored so the waiter
 * keeps waiting until it actually owns the mutex; cond_wait then reports
 * ECANCELED WITH the mutex held, which is the contract every caller relies
 * on when it unlocks after cond_wait returns non-OK. */
static cogo_result mux_lock_impl(cogo_mutex *m, int honor_cancel)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *mi = mux_of(m);
    if (!mi) {
        return COGO_ENOMEM;
    }
    int in_coro = cogo_in_coroutine();
    /* fast path: uncontended acquire with one CAS, no impl mu.
     * Coroutines only - the OS-thread path records owner_tid under mu. */
    if (in_coro &&
        atomic_compare_exchange_strong(&mi->state, &(int){0}, MUX_LOCKED)) {
        atomic_store_explicit(&mi->owner_task, cogo_self_token().task_id,
                              memory_order_relaxed);
        return COGO_OK;
    }

    /* Spin phase (coroutines only): the critical section this mutex guards
     * is a few instructions, so most contention resolves without touching
     * the impl futex or parking in the scheduler. Safety rules:
     *   - acquire ONLY from state==0, same invariant as the fast path
     *     (state!=0 means some holder still owns the release CAS), so the
     *     unlock ordering argument stays valid verbatim;
     *   - bail out as soon as anyone is queued (state&~MUX_LOCKED != 0,
     *     the WAITER field counts queued tasks x2): queued waiters keep
     *     FIFO priority, no lock-jumping, and the spurious-wakeup state
     *     (WAITER without LOCKED) also routes to the slow path;
     *   - PAUSE between probes.
     * Skipped while the mutex is starving: the unlocker hands the lock
     * straight down the queue, so probing would only burn the release
     * window. (relaxed read of an _Atomic flag - racing a late clear
     * costs at most one wasted spin.) */
    if (in_coro &&
        !atomic_load_explicit(&mi->starving, memory_order_relaxed)) {
        for (int i = 0; i < COGO_MUTEX_SPIN; i++) {
            int st = atomic_load_explicit(&mi->state, memory_order_relaxed);
            if (st == 0) {
                if (atomic_compare_exchange_strong(&mi->state, &st,
                                                   MUX_LOCKED)) {
                    atomic_store_explicit(&mi->owner_task,
                                          cogo_self_token().task_id,
                                          memory_order_relaxed);
                    return COGO_OK;
                }
            } else if (st & ~MUX_LOCKED) {
                break;                 /* queued waiters exist: FIFO     */
            }
            cogo_os_cpu_relax();
        }
    }

    whoami me = whoami_now();

    if (!me.coro) {
        /* OS thread: spin-locked probe under mu, then a real sleep on
         * cv_os (pthread_cond_wait releases mu while parked - legal,
         * mu is a pthread mutex). The unlocker's wake post goes through
         * mu_os/os_wake_pending so a signal fired before we reach the
         * cv_wait cannot be lost. */
        int skips = 0;
        for (;;) {
            cogo_os_mu_lock(&mi->mu);
            /* No handoff-claim check here (an earlier revision had one,
             * modeled on the coroutine slow path): mux_handoff_locked
             * never grants to a parked OS waiter - with an empty queue
             * it RELEASES the lock and posts a wake ticket instead, so
             * owner==me can only be a STALE record (owner_tid is not
             * cleared on release). Acting on it returned OK without the
             * LOCKED bit - a phantom hold racing the real holder
             * (observed live: S5 tail, produced/consumed short by 27
             * despite an exact per-item protocol). The woken waiter
             * re-races through the exact-state CAS below, which is
             * correct whether the release was stolen or not. */
            /* Claim ATOMICALLY from the exact read state - same rule as
             * the coroutine slow path below. A plain "probe then
             * fetch_or" is NOT safe here: the probe passes while a
             * coroutine fast-path CAS (which never takes mu) lands
             * between the probe and the or, and fetch_or on an
             * already-set LOCKED bit is a no-op - both sides would
             * believe they hold the lock (double-hold; observed as
             * lost critical-section increments in the OS+coro mixed
             * stress). On CAS failure someone else won; fall through
             * and queue like everyone else. */
            int st0 = atomic_load(&mi->state);
            if (!(st0 & MUX_LOCKED) &&
                atomic_compare_exchange_strong(&mi->state, &st0,
                                               st0 | MUX_LOCKED)) {
                atomic_store(&mi->owner_task, 0);
                mi->owner_tid = cogo_os_tid_self();
                cogo_os_mu_unlock(&mi->mu);
                return COGO_OK;
            }
            mi->n_os++;
            atomic_fetch_add(&mi->state, MUX_WAITER);
            /* Final check before sleeping: an unlocker whose state probe
             * saw 0 skipped its own recheck; if it released after our
             * mu_unlock below was already inevitable, claim here - the
             * cv_wait has no timeout, a missed wake would hang forever. */
            int st2 = atomic_load(&mi->state);
            if (!(st2 & MUX_LOCKED) &&
                atomic_compare_exchange_strong(&mi->state, &st2,
                                               st2 | MUX_LOCKED)) {
                atomic_fetch_sub(&mi->state, MUX_WAITER);
                mi->n_os--;        /* claimed here: the park tail that
                                    * decrements n_os never runs - this
                                    * return leaked one count per hit,
                                    * pinning *os_post true forever */
                atomic_store(&mi->owner_task, 0);
                mi->owner_tid = cogo_os_tid_self();
                cogo_os_mu_unlock(&mi->mu);
                return COGO_OK;
            }
            cogo_os_mu_unlock(&mi->mu);

            cogo_os_mu_lock(&mi->mu_os);
            if (!mi->os_wake_pending) {
                /* Only park when no wake ticket is pending.  A pending
                 * ticket was minted by an unlocker after our n_os++ and
                 * is the wake we must consume; sleeping past it here
                 * (the old `skips >= 64` branch) left nobody to signal
                 * again and hung the lock.  Busy traffic still makes us
                 * re-race promptly instead of spinning on a free lock. */
                cogo_os_cv_wait(&mi->cv_os, &mi->mu_os);
                skips = 0;
            } else {
                skips++;
                (void)skips;
            }
            mi->os_wake_pending = 0;
            cogo_os_mu_unlock(&mi->mu_os);

            cogo_os_mu_lock(&mi->mu);
            mi->n_os--;
            atomic_fetch_sub(&mi->state, MUX_WAITER);
            cogo_os_mu_unlock(&mi->mu);
            /* loop: re-probe the state under mu; the unlocker that woke
             * us may have been beaten to the release by another taker */
        }
    }

    swait w;
    int first_push = 1;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&mi->mu);
        {
            /* Claim ATOMICALLY from any unlocked state (st may hold WAITER
             * counts from waiters still re-racing after a release-wake -
             * the lock IS free then). A blind fetch_or would also leave a
             * fast-path winner's LOCKED bit standing while overwriting his
             * owner: double-hold. Expected must be the exact read state:
             * expect==0 would fail on st==2k and hang everyone (observed
             * live: counter frozen at low values). On CAS failure someone
             * else won; fall through and queue like everyone else. */
            int st = atomic_load(&mi->state);
            if (!(st & MUX_LOCKED) &&
                atomic_compare_exchange_strong(&mi->state, &st,
                                               st | MUX_LOCKED)) {
                atomic_store(&mi->owner_task, tok.task_id);
                mi->owner_tid = cogo_os_tid_self();
                cogo_os_mu_unlock(&mi->mu);
                return COGO_OK;
            }
        }
        if (mi->owner_task == tok.task_id && tok.task_id != 0) {
            /* Handoff predates our suspend: unlock() already granted
             * the lock to us (owner_task == self) while we were still
             * RUNNING - its wakeup only left a wake_flag. The grant is
             * already ours; take it without re-queueing (a non-recursive
             * mutex can only observe owner==self through that window). */
            cogo_os_mu_unlock(&mi->mu);
            return COGO_OK;
        }
        w.tok = tok;
        w.granted = 0;
        if (first_push) {
            w.enq_us = cogo_now_us();
            first_push = 0;
        } else if (cogo_now_us() - w.enq_us > COGO_MUX_STARVE_US) {
            /* We re-raced after a release-wake and lost again, and we
             * have been waiting far longer than a short critical
             * section could explain: this mutex's holders are pinning
             * it (e.g. they yield inside the critical section). Starve
             * the mutex so unlocks hand off instead of re-racing us. */
            atomic_store_explicit(&mi->starving, 1, memory_order_relaxed);
        }
        swait_push(&mi->q, &w);
        atomic_fetch_add(&mi->state, MUX_WAITER);
        /* Final recheck under mu: an unlocker whose state probe saw 0
         * skipped its own recheck; if it released right after our claim
         * CAS above, the lock is free NOW - claim it and self-unlink
         * instead of sleeping on a wake that already happened. Same
         * exact-state CAS as the claim at the top of the loop (blind
         * fetch_or would clobber a fast winner's LOCKED). */
        int st2 = atomic_load(&mi->state);
        if (!(st2 & MUX_LOCKED) &&
            atomic_compare_exchange_strong(&mi->state, &st2,
                                           st2 | MUX_LOCKED)) {
            atomic_store(&mi->owner_task, tok.task_id);
            if (swait_unlink(&mi->q, &w)) {
                atomic_fetch_sub(&mi->state, MUX_WAITER);
            }
            cogo_os_mu_unlock(&mi->mu);
            return COGO_OK;
        }
        cogo_os_mu_unlock(&mi->mu);

        cogo_suspend();                /* publish-before-suspend done    */

        /* Resumed: unlink ourselves (may already be gone via handoff). */
        cogo_os_mu_lock(&mi->mu);
        if (swait_unlink(&mi->q, &w)) {
            atomic_fetch_sub(&mi->state, MUX_WAITER);
        }
        int granted = w.granted;
        cogo_os_mu_unlock(&mi->mu);

        if (granted) {
            if (cogo_task_canceled() && honor_cancel) {
                /* Handed to us but we are dead: return it right here so
                 * the lock can never leak to a canceled task. */
                cogo_suspend_token next;
                int handed, os_post;
                cogo_os_mu_lock(&mi->mu);
                handed = mux_handoff_locked(mi, &next, &os_post);
                cogo_os_mu_unlock(&mi->mu);
                if (os_post) {
                    cogo_os_mu_lock(&mi->mu_os);
                    mi->os_wake_pending = 1;
                    cogo_os_cv_signal(&mi->cv_os);
                    cogo_os_mu_unlock(&mi->mu_os);
                }
                if (handed) {
                    cogo_wakeup_now(next);
                }
                return COGO_ECANCELED;
            }
            return COGO_OK;            /* owner_task is already us       */
        }
        if (cogo_task_canceled() && honor_cancel) {
            mux_pass_baton(mi);
            return COGO_ECANCELED;
        }
        /* spurious wake (cancel-requeue race): re-run the whole race */
    }
}

cogo_result cogo_mutex_lock(cogo_mutex *m)
{
    return mux_lock_impl(m, 1);
}

/* Internal: lock the mutex ignoring the caller's canceled flag, used by
 * cogo_cond_wait's re-acquisition so it can hand the mutex back to callers
 * even when the task was canceled while parked. */
static cogo_result cogo_mutex_lock_retake(cogo_mutex *m)
{
    return mux_lock_impl(m, 0);
}

cogo_result cogo_mutex_try_lock(cogo_mutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *mi = mux_of(m);
    if (!mi) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();
    /* fast path: one CAS, no impl mu */
    if (atomic_compare_exchange_strong(&mi->state, &(int){0}, MUX_LOCKED)) {
        atomic_store_explicit(&mi->owner_task, me.coro ? me.task_id : 0,
                              memory_order_relaxed);
        if (!me.coro) {
            cogo_os_mu_lock(&mi->mu);
            mi->owner_tid = cogo_os_tid_self();
            cogo_os_mu_unlock(&mi->mu);
        }
        return COGO_OK;
    }
    cogo_os_mu_lock(&mi->mu);
    /* Exact-state CAS, same rule as the lock slow paths: the fast path
     * never takes mu, so between the probe and a blind fetch_or a fast
     * acquirer's CAS 0->LOCKED can land - the or would be a no-op and
     * trylock would return OK without holding (double-hold) while also
     * clobbering the winner's owner store. On CAS failure the lock was
     * taken concurrently: report EBUSY. */
    int st = atomic_load(&mi->state);
    if ((st & MUX_LOCKED) ||
        !atomic_compare_exchange_strong(&mi->state, &st,
                                        st | MUX_LOCKED)) {
        cogo_os_mu_unlock(&mi->mu);
        return COGO_EBUSY;
    }
    if (me.coro) {
        atomic_store(&mi->owner_task, me.task_id);
    } else {
        atomic_store(&mi->owner_task, 0);
        mi->owner_tid = cogo_os_tid_self();
    }
    cogo_os_mu_unlock(&mi->mu);
    return COGO_OK;
}

cogo_result cogo_mutex_lock_until(cogo_mutex *m, cogo_us deadline_us)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *mi = mux_of(m);
    if (!mi) {
        return COGO_ENOMEM;
    }
    if (deadline_us == COGO_NO_DEADLINE) {
        return cogo_mutex_lock(m);
    }
    whoami me = whoami_now();
    if (!me.coro) {
        /* Coroutine-only contract (sync.h): the OS-thread path has no
         * deadline park. */
        return COGO_EUNSUPPORTED;
    }
    cogo_timer_set *ts = cogo_default_timer();
    if (!ts) {
        return COGO_ENOMEM;
    }

    /* Same claim/queue protocol as the cogo_mutex_lock slow path, with a
     * timer WAKE entry armed after queueing and before every suspension
     * (publish-before-suspend) and a cancel + classify after every
     * resume. A grant racing the deadline fire resolves to COGO_OK: the
     * caller owns the lock and must unlock it (returning ETIMEDOUT with
     * a granted lock would leak it - owner_task points at a task that
     * believes it timed out). The lock()'s spin phase is skipped on
     * purpose: a deadline caller is already willing to park, and spinning
     * only skews the effective deadline. */
    swait w;
    int first_push = 1;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&mi->mu);
        {
            /* Claim ATOMICALLY from the exact read state (same rule as
             * the lock() slow path - a blind fetch_or double-holds). */
            int st = atomic_load(&mi->state);
            if (!(st & MUX_LOCKED) &&
                atomic_compare_exchange_strong(&mi->state, &st,
                                               st | MUX_LOCKED)) {
                atomic_store(&mi->owner_task, tok.task_id);
                mi->owner_tid = cogo_os_tid_self();
                cogo_os_mu_unlock(&mi->mu);
                return COGO_OK;
            }
        }
        if (mi->owner_task == tok.task_id && tok.task_id != 0) {
            /* Handoff predates our suspend: the grant is already ours. */
            cogo_os_mu_unlock(&mi->mu);
            return COGO_OK;
        }
        w.tok = tok;
        w.granted = 0;
        if (first_push) {
            w.enq_us = cogo_now_us();
            first_push = 0;
        } else if (cogo_now_us() - w.enq_us > COGO_MUX_STARVE_US) {
            atomic_store_explicit(&mi->starving, 1, memory_order_relaxed);
        }
        swait_push(&mi->q, &w);
        atomic_fetch_add(&mi->state, MUX_WAITER);
        /* Final recheck under mu (same as lock()): claim and self-unlink
         * instead of sleeping on a wake that already happened. Nothing is
         * armed yet, so this return needs no timer cleanup. */
        int st2 = atomic_load(&mi->state);
        if (!(st2 & MUX_LOCKED) &&
            atomic_compare_exchange_strong(&mi->state, &st2,
                                           st2 | MUX_LOCKED)) {
            atomic_store(&mi->owner_task, tok.task_id);
            if (swait_unlink(&mi->q, &w)) {
                atomic_fetch_sub(&mi->state, MUX_WAITER);
            }
            cogo_os_mu_unlock(&mi->mu);
            return COGO_OK;
        }
        cogo_os_mu_unlock(&mi->mu);

        /* Arm AFTER queueing, BEFORE parking: the wake entry exists in
         * the heap before we can be missed, and a fire between arm and
         * suspend lands as a wake_flag on the SUSPENDING task. */
        cogo_timer_id tid = cogo_timer_arm_wake(deadline_us);
        if (tid.id == 0) {
            /* Could not arm: leave the queue cleanly, never park. We may
             * already have been popped/granted by an unlock in the window:
             * return the lock (granted) or pass the baton (ungranted head)
             * so other queued waiters are never stranded behind a free lock. */
            cogo_suspend_token next;
            int handed = 0, os_post = 0;
            cogo_os_mu_lock(&mi->mu);
            if (swait_unlink(&mi->q, &w)) {
                atomic_fetch_sub(&mi->state, MUX_WAITER);
            }
            if (w.granted) {
                handed = mux_handoff_locked(mi, &next, &os_post);
            } else if (!(atomic_load(&mi->state) & MUX_LOCKED) &&
                       (mi->q.head != NULL || mi->n_os > 0)) {
                handed = mux_release_wake_locked(mi, &next, &os_post);
            }
            cogo_os_mu_unlock(&mi->mu);
            if (os_post) {
                cogo_os_mu_lock(&mi->mu_os);
                mi->os_wake_pending = 1;
                cogo_os_cv_signal(&mi->cv_os);
                cogo_os_mu_unlock(&mi->mu_os);
            }
            if (handed) {
                cogo_wakeup_now(next);
            }
            return COGO_ERROR;
        }

        cogo_suspend();                /* publish-before-suspend done    */

        /* Resumed: unlink ourselves (may already be gone via handoff). */
        cogo_os_mu_lock(&mi->mu);
        if (swait_unlink(&mi->q, &w)) {
            atomic_fetch_sub(&mi->state, MUX_WAITER);
        }
        int granted = w.granted;
        cogo_os_mu_unlock(&mi->mu);

        /* 1 = the WAKE entry was still in the heap = the deadline did
         * NOT fire; we were woken by someone else. 0 = it fired (or was
         * mid-dispatch) and that is what woke us. */
        int fired_away = cogo_timer_cancel(ts, tid);

        if (granted) {
            if (cogo_task_canceled()) {
                /* Handed to us but we are dead: return it right here so
                 * the lock can never leak to a canceled task. */
                cogo_suspend_token next;
                int handed, os_post;
                cogo_os_mu_lock(&mi->mu);
                handed = mux_handoff_locked(mi, &next, &os_post);
                cogo_os_mu_unlock(&mi->mu);
                if (os_post) {
                    cogo_os_mu_lock(&mi->mu_os);
                    mi->os_wake_pending = 1;
                    cogo_os_cv_signal(&mi->cv_os);
                    cogo_os_mu_unlock(&mi->mu_os);
                }
                if (handed) {
                    cogo_wakeup_now(next);
                }
                return COGO_ECANCELED;
            }
            return COGO_OK;            /* grant beat the deadline       */
        }
        if (!fired_away) {
            if (cogo_task_canceled()) {
                mux_pass_baton(mi);
                return COGO_ECANCELED;
            }
            mux_pass_baton(mi);
            return COGO_ETIMEDOUT;
        }
        if (cogo_task_canceled()) {
            mux_pass_baton(mi);
            return COGO_ECANCELED;
        }
        /* Spurious wake before the deadline (cancel-requeue race):
         * re-run the whole race; the loop re-arms the WAKE entry. */
    }
}

cogo_result cogo_mutex_lock_for(cogo_mutex *m, cogo_us duration_us)
{
    if (duration_us == COGO_NO_DEADLINE) {
        return cogo_mutex_lock(m);
    }
    cogo_us now = cogo_now_us();
    cogo_us at = cogo_deadline_add_us(now, duration_us);
    return cogo_mutex_lock_until(m, at);
}

cogo_result cogo_mutex_unlock(cogo_mutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *mi = mux_of(m);
    if (!mi) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();
    /* fast release: uncontended, no waiters, and we are the owner.
     * Clear the owner BEFORE the release CAS: a fast lock that wins the
     * race writes its own owner afterwards, and writing 0 afterwards
     * would clobber it and leak the lock. On CAS failure do NOT restore
     * the owner: a losing CAS means another task already acquired the
     * lock and owns the owner field now - restoring ours would clobber
     * it and leak the lock (observed live as a two-task hang). The slow
     * path below tolerates owner_task==0 for this same race. */
    int st = atomic_load(&mi->state);
    if (st == MUX_LOCKED && me.coro && me.task_id != 0 &&
        atomic_load(&mi->owner_task) == me.task_id) {
        atomic_store_explicit(&mi->owner_task, 0, memory_order_relaxed);
        if (atomic_compare_exchange_strong(&mi->state, &st, 0)) {
            /* No probe here: under mutex contention the WAITER count is
             * almost always set, so a state probe would always miss and
             * only add a load (measured: +40 ns/op with the probe in).
             * A locker that queues after our stale st read is covered by
             * the queue-side final recheck before suspend (slow path):
             * it sees the free lock and claims it itself instead of
             * sleeping on a wake that already happened. */
            /* A slow-path locker may have queued (added the WAITER bit)
             * between our stale st read and the release CAS above. The
             * release would then bypass handoff and the waiter would
             * sleep forever (observed live: two-task cond hang, state=2
             * with an ungranted waiter). Re-check under mu: restore the
             * LOCKED bit we already released and let the head re-race
             * (its granted stays 0 - the resume protocol re-runs the
             * whole race, so it cannot be lost). */
            cogo_os_mu_lock(&mi->mu);
            int now = atomic_load(&mi->state);
            if ((now & MUX_WAITER) && mi->q.head) {
                /* Re-claim the lock ATOMICALLY before touching the queue.
                 * Two states reach here:
                 *   now & MUX_LOCKED: a fast-path acquirer won the very
                 *     window this CAS released into - the lock is HIS, and
                 *     grabbing the queue here would wake the head into a
                 *     double-hold (observed live: lost counter updates in
                 *     the smoke zero-blob test). He drains it via his own
                 *     unlock.
                 *   !(now & MUX_LOCKED): the lock is FREE but the head is
                 *     already parked - it queued while we still held the
                 *     lock and sleeps waiting for our handoff. NOBODY else
                 *     will unlock (we already did): if we return here the
                 *     head sleeps forever (observed live: cond bench hangs
                 *     in ~10% of runs, state parked at WAITER with no
                 *     LOCKED). CAS(expect=now) claims it; the old
                 *     CAS(expect=0) form could NEVER succeed here (now is
                 *     nonzero whenever WAITER is set) - that was the hang.
                 * On CAS failure a racing re-claimer won; he inherits the
                 * queue via his own unlock. */
                if (now & MUX_LOCKED) {
                    cogo_os_mu_unlock(&mi->mu);
                    return COGO_OK;
                }
                int expect = now;
                if (!atomic_compare_exchange_strong(&mi->state, &expect,
                                                    now | MUX_LOCKED)) {
                    cogo_os_mu_unlock(&mi->mu);
                    return COGO_OK;
                }
                cogo_suspend_token next;
                int woke, os_post;
                if (atomic_load_explicit(&mi->starving,
                                         memory_order_relaxed)) {
                    woke = mux_handoff_locked(mi, &next, &os_post);
                } else {
                    woke = mux_release_wake_locked(mi, &next, &os_post);
                }
                cogo_os_mu_unlock(&mi->mu);
                if (os_post) {
                    cogo_os_mu_lock(&mi->mu_os);
                    mi->os_wake_pending = 1;
                    cogo_os_cv_signal(&mi->cv_os);
                    cogo_os_mu_unlock(&mi->mu_os);
                }
                if (woke) {
                    cogo_wakeup_now(next);
                }
                /* lock ownership moved to the waiter; we are done */
                return COGO_OK;
            }
            cogo_os_mu_unlock(&mi->mu);
            return COGO_OK;
        }
    }
    cogo_os_mu_lock(&mi->mu);
    /* owner_task==0 means a fast-path release raced a fast-path acquire
     * (clear-owner lost to the new owner's store). Trust the LOCKED bit
     * and the caller's pairing in that case - real misuse (unlocking a
     * mutex owned by another task) still has a non-zero owner and gets
     * EPERM. */
    if (!(atomic_load(&mi->state) & MUX_LOCKED) ||
        (!mux_owner_is_me(mi, &me) &&
         atomic_load_explicit(&mi->owner_task, memory_order_relaxed) != 0)) {
        cogo_os_mu_unlock(&mi->mu);
        return COGO_EPERM;
    }
    cogo_suspend_token next;
    /* Slow-path release: starving mutexes hand the lock straight down
     * the queue; healthy ones free it and let the head re-race (see
     * mux_release_wake_locked). Canceled-task recovery above always
     * uses the true handoff. */
    int woke, os_post;
    if (atomic_load_explicit(&mi->starving, memory_order_relaxed)) {
        woke = mux_handoff_locked(mi, &next, &os_post);
    } else {
        woke = mux_release_wake_locked(mi, &next, &os_post);
    }
    cogo_os_mu_unlock(&mi->mu);
    if (os_post) {
        cogo_os_mu_lock(&mi->mu_os);
        mi->os_wake_pending = 1;
        cogo_os_cv_signal(&mi->cv_os);
        cogo_os_mu_unlock(&mi->mu_os);
    }
    if (woke) {
        cogo_wakeup_now(next);
    }
    return COGO_OK;
}

int cogo_mutex_is_locked(const cogo_mutex *m)
{
    if (!m) {
        return 0;
    }
    mux_impl *mi = slot_ptr(m->_cogo_storage);
    if (!mi) {
        return 0;
    }
    return atomic_load(&mi->state) & MUX_LOCKED;
}

cogo_result cogo_mutex_init(cogo_mutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *old = slot_ptr(m->_cogo_storage);
    if (old) {
        cogo_os_mu_lock(&old->mu);
        int bad = (atomic_load(&old->state) & MUX_LOCKED) ||
                  old->q.head != NULL || old->n_os > 0;
        cogo_os_mu_unlock(&old->mu);
        return bad ? COGO_EBADSTATE : COGO_OK;
    }
    return slot_lazy_init(m->_cogo_storage, sizeof(mux_impl), mux_build)
               ? COGO_OK : COGO_ENOMEM;
}

cogo_result cogo_mutex_destroy(cogo_mutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *mi = slot_ptr(m->_cogo_storage);
    if (!mi) {
        return COGO_OK;                /* zero blob: nothing to do       */
    }
    cogo_os_mu_lock(&mi->mu);
    int busy = (atomic_load(&mi->state) & MUX_LOCKED) ||
               mi->q.head != NULL || mi->n_os > 0;
    cogo_os_mu_unlock(&mi->mu);
    if (busy) {
        return COGO_EBADSTATE;
    }
    cogo_os_mu_destroy(&mi->mu_os);
    cogo_os_cv_destroy(&mi->cv_os);
    sync_zomb_add(mi);                 /* a blocked mux_locker may wake on it */
    slot_clear(m->_cogo_storage);
    return COGO_OK;
}

/* ------------------------------------------------------------------ */
/* cond                                                                */
/* ------------------------------------------------------------------ */

typedef struct cond_impl {
    cogo_os_mu mu;         /* guards the list and counters       */
    cogo_os_cv  cv_os;      /* OS-thread waiters                  */
    swait_list      q;
    int             nwait;      /* coroutine waiters parked now       */
    int             n_os;
    int             os_wake_pending; /* wake tickets: notify mints one per
                                        waiter to wake, cond_wait consumes one */
} cond_impl;

/* slot_lazy_init build callback: construct the cond impl members. */
static void cond_build(void *p)
{
    cond_impl *c = p;
#ifdef COGO_SYNC_DEBUG_EC
    dbg_ec_mu_init(&c->mu);     /* errorcheck: glibc records __owner */
#else
    cogo_os_mu_init(&c->mu);
#endif
    cogo_os_cv_init(&c->cv_os);
}

/* Cond blob -> impl, building on first touch (never NULL). */
static cond_impl *cond_of(cogo_cond *c)
{
    return slot_lazy_init(c->_cogo_storage, sizeof(cond_impl), cond_build);
}

/* Detach the whole waiter list. Caller holds ci->mu. The nodes stay
 * alive until notify_all unlocks because every waiter must re-take
 * ci->mu after suspend before returning (see cogo_cond_wait). */
static swait *cond_take_all_locked(cond_impl *ci, int *n_coros)
{
    swait *list = ci->q.head;
    ci->q.head = ci->q.tail = NULL;
    *n_coros = ci->nwait;
    ci->nwait = 0;
    return list;
}

/* Validate cond/mutex pair and that the caller currently owns m
 * (cogo_cond_wait's pthread-style precondition). On success fills impl
 * pointers; on failure returns the same codes as the public entry points. */
static cogo_result cond_validate_held(cogo_cond *c, cogo_mutex *m,
                                      cond_impl **ci_out, mux_impl **mi_out)
{
    if (!c || !m) {
        return COGO_EINVAL;
    }
    cond_impl *ci = cond_of(c);
    mux_impl  *mi = mux_of(m);
    if (!ci || !mi) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();
    cogo_os_mu_lock(&mi->mu);
    int holds = (atomic_load(&mi->state) & MUX_LOCKED) &&
                mux_owner_is_me(mi, &me);
    cogo_os_mu_unlock(&mi->mu);
    if (!holds) {
        return COGO_EPERM;             /* pthread would be UB here       */
    }
    *ci_out = ci;
    *mi_out = mi;
    return COGO_OK;
}

/* Core wait on `c` with m held, returning with m held again.
 * deadline_us == COGO_NO_DEADLINE waits forever (notify/cancel only);
 * otherwise a timer WAKE entry bounds the park and timeout is reported as
 * COGO_ETIMEDOUT. A notify that races the deadline (node already dequeued)
 * resolves to COGO_OK, matching wait_until's "grant beat deadline" rule.
 * Called only after cond_validate_held() succeeded. */
static cogo_result cond_wait_deadline_impl(cogo_mutex *m,
                                           cond_impl *ci, mux_impl *mi,
                                           cogo_us deadline_us)
{
    whoami me = whoami_now();

    if (!me.coro) {
        /* OS thread: release m, block on the condvar, retake m.
         *
         * The release and the park cannot be one atomic step (the cv
         * releases ci->mu, not m), so a notify landing between the two
         * sees an empty cond (q.head == NULL, n_os == 0) and drops its
         * signal - lost wakeup. os_wake_pending (same scheme as the
         * mutex OS path) closes it: notify posts the flag under ci->mu
         * before signalling, and the waiter re-checks it before
         * parking. Under high notify traffic the flag is set again on
         * every notify, so the skip-park is bounded (64) to avoid a
         * full-core spin livelock; the notify chain is never lost
         * because every notify re-posts while n_os > 0.
         * wakeup_now of a granted coroutine waiter must stay BEFORE
         * the park - the grant is already recorded in m; deferring it
         * behind our own cv_wait deadlocks the whole pipeline
         * (observed: the granted coroutine never wakes, everyone
         * spins/sleeps forever). */
        /* Publish ourselves as an OS waiter under ci->mu BEFORE releasing
         * m.  Notifier holds m while checking the predicate and then takes
         * ci->mu; if we released m first, a notify in that window would
         * see n_os == 0, mint no ticket, and we would park forever.  The
         * lock order is m -> ci->mu everywhere (cond_wait holds m, notify
         * runs with m held), so taking ci->mu first is safe. */
        cogo_os_mu_lock(&ci->mu);
        ci->n_os++;
        cogo_suspend_token next;
        int handed, os_post;
        cogo_os_mu_lock(&mi->mu);
        handed = mux_handoff_locked(mi, &next, &os_post);
        cogo_os_mu_unlock(&mi->mu);
        if (os_post) {
            cogo_os_mu_lock(&mi->mu_os);
            mi->os_wake_pending = 1;
            cogo_os_cv_signal(&mi->cv_os);
            cogo_os_mu_unlock(&mi->mu_os);
        }
        if (handed) {
            cogo_wakeup_now(next);
        }
        /* Park with ticket-consume semantics: a notify that raced ahead
         * of our park survives as os_wake_pending, consumed below exactly
         * like a real wakeup - the caller re-checks its condition either
         * way.  We already published n_os, so every notify from here on
         * either increments the ticket count or signals while we hold
         * ci->mu across the predicate check. */
        int timedout = 0;
        while (!ci->os_wake_pending) {
            if (deadline_us == COGO_NO_DEADLINE) {
                cogo_os_cv_wait(&ci->cv_os, &ci->mu);
                continue;
            }
            cogo_us now = cogo_now_us();
            if (now >= deadline_us) {
                timedout = 1;
                break;
            }
            cogo_us rem = deadline_us - now;
            long ms = (long)((rem + 999) / 1000);
            if (ms <= 0) {
                ms = 1;
            }
            if (ms > 0x7FFFFFFFL) {
                ms = 0x7FFFFFFFL;
            }
            struct timespec ts;
            cogo_os_deadline_after_ms(&ts, ms);
            (void)cogo_os_cv_wait_until(&ci->cv_os, &ci->mu, &ts);
        }
        int notified = 0;
        if (ci->os_wake_pending) {
            ci->os_wake_pending--; /* consume ONE ticket; extras stay valid */
            notified = 1;
        }
        ci->n_os--;
        cogo_os_mu_unlock(&ci->mu);
        cogo_result rr = cogo_mutex_lock(m);
        if (rr != COGO_OK) {
            return rr;
        }
        if (notified) {
            return COGO_OK;
        }
        return timedout ? COGO_ETIMEDOUT : COGO_OK;
    }

    /* Coroutine path. */
    swait w;
    cogo_suspend_token tok = cogo_self_token();
    cogo_os_mu_lock(&ci->mu);
    w.tok = tok;
    w.granted = 0;
    swait_push(&ci->q, &w);
    ci->nwait++;
    cogo_os_mu_unlock(&ci->mu);

    cogo_mutex_unlock(m);                    /* release while parked     */
    cogo_result sr = COGO_OK;
    if (deadline_us == COGO_NO_DEADLINE) {
        cogo_suspend();
    } else {
        sr = cogo_suspend_until(deadline_us, NULL);
    }

    /* Resumed. Reconcile under ci->mu ALWAYS, even when a notify dequeued
     * us: the notifier holds ci->mu while it walks the detached chain and
     * wakes each waiter, so taking ci->mu here is what keeps our stack
     * node alive until the notifier no longer touches it (a canceled
     * waiter can resume and run long before the notifier reaches its
     * node). If we are still queued this unlink removes us and undoes
     * the nwait++ done at push time. */
    cogo_os_mu_lock(&ci->mu);
    int queued = swait_unlink(&ci->q, &w);
    if (queued) {
        ci->nwait--;
    }
    cogo_os_mu_unlock(&ci->mu);

    cogo_result r = cogo_mutex_lock_retake(m); /* always returns holding m,
                                                  even if canceled         */
    if (r != COGO_OK) {
        return r;                      /* real error (ENOMEM/EINVAL)     */
    }
    if (cogo_task_canceled()) {
        return COGO_ECANCELED;
    }
    if (!queued) {
        return COGO_OK;                /* notify dequeued us            */
    }
    if (sr == COGO_ETIMEDOUT) {
        return COGO_ETIMEDOUT;
    }
    if (sr != COGO_OK) {
        return sr;                     /* stopped timer set, arm failure */
    }
    return COGO_OK;                    /* spurious wake before deadline  */
}

cogo_result cogo_cond_wait(cogo_cond *c, cogo_mutex *m)
{
    cond_impl *ci;
    mux_impl *mi;
    cogo_result vr = cond_validate_held(c, m, &ci, &mi);
    if (vr != COGO_OK) {
        return vr;
    }
    return cond_wait_deadline_impl(m, ci, mi, COGO_NO_DEADLINE);
}

/* Shared body of the predicate forms. `pred` is evaluated with m held;
 * every return path leaves m held, like cogo_cond_wait. */
static cogo_result cond_wait_pred_until(cogo_cond *c, cogo_mutex *m,
                                        cogo_us deadline_us,
                                        cogo_predicate pred, void *pred_ctx)
{
    if (!c || !m || !pred) {
        return COGO_EINVAL;
    }
    cond_impl *ci;
    mux_impl *mi;
    cogo_result vr = cond_validate_held(c, m, &ci, &mi);
    if (vr != COGO_OK) {
        return vr;
    }
    for (;;) {
        if (pred(pred_ctx)) {
            return COGO_OK;
        }
        if (deadline_us != COGO_NO_DEADLINE &&
            deadline_us <= cogo_now_us()) {
            return COGO_ETIMEDOUT;
        }
        cogo_result r = cond_wait_deadline_impl(m, ci, mi, deadline_us);
        if (r == COGO_OK) {
            continue;                  /* re-check predicate under m    */
        }
        if (r == COGO_ETIMEDOUT) {
            return pred(pred_ctx) ? COGO_OK : COGO_ETIMEDOUT;
        }
        return r;
    }
}

cogo_result cogo_cond_wait_for(cogo_cond *c, cogo_mutex *m,
                               cogo_predicate pred, void *pred_ctx)
{
    return cond_wait_pred_until(c, m, COGO_NO_DEADLINE, pred, pred_ctx);
}

cogo_result cogo_cond_wait_until(cogo_cond *c, cogo_mutex *m,
                                 cogo_us deadline_us,
                                 cogo_predicate pred, void *pred_ctx)
{
    return cond_wait_pred_until(c, m, deadline_us, pred, pred_ctx);
}

cogo_result cogo_cond_wait_for_ms(cogo_cond *c, cogo_mutex *m,
                                  cogo_ms timeout_ms,
                                  cogo_predicate pred, void *pred_ctx)
{
    if (timeout_ms < 0) {
        return COGO_EINVAL;
    }
    cogo_us dl = cogo_deadline_add_ms(cogo_now_us(), timeout_ms);
    return cond_wait_pred_until(c, m, dl, pred, pred_ctx);
}

int cogo_cond_notify_one(cogo_cond *c)
{
    if (!c) {
        return 0;
    }
    cond_impl *ci = slot_ptr(c->_cogo_storage);
    if (!ci) {
        return 0;
    }
    cogo_os_mu_lock(&ci->mu);
    swait *w = ci->q.head;
    int woke = 0;
    cogo_suspend_token tok;
    tok.task_id = 0;
    tok.epoch = 0;
    if (w) {
        ci->q.head = w->next;
        if (!ci->q.head) {
            ci->q.tail = NULL;
        }
        ci->nwait--;
        tok = w->tok;                  /* copy under ci->mu: no node deref
                                          after unlock (waiter may run)  */
        woke = 1;
    } else if (ci->n_os > 0) {
        /* Mint the wake ticket BEFORE the signal: the waiter consumes
         * it under ci->mu, so a signal landing in the n_os++..cv_wait
         * gap (or a spurious cv wake) cannot strand the park - without
         * this post the ticket consumer below waits for a notify that
         * never mints anything (observed live: S5 OS consumers parked
         * from their first cond_wait until process teardown). */
        ci->os_wake_pending++;
        cogo_os_cv_signal(&ci->cv_os);
        woke = 1;
    }
    cogo_os_mu_unlock(&ci->mu);
    if (tok.task_id != 0) {
        cogo_wakeup_now(tok);
    }
    return woke;
}

int cogo_cond_notify_all(cogo_cond *c)
{
    if (!c) {
        return 0;
    }
    cond_impl *ci = slot_ptr(c->_cogo_storage);
    if (!ci) {
        return 0;
    }
    cogo_os_mu_lock(&ci->mu);
    int n_coros;
    swait *list = cond_take_all_locked(ci, &n_coros);
    int n_os = ci->n_os;
    if (ci->n_os > 0) {
        /* One ticket per OS waiter, minted under ci->mu before the
         * broadcast: every waiter consumes exactly one, so a broadcast
         * cannot strand the second waiter behind a single consumed
         * flag. Over-mints degrade to legal spurious wakeups; callers
         * re-check their predicate either way. */
        ci->os_wake_pending += ci->n_os;
        cogo_os_cv_bcast(&ci->cv_os);
    }
    /* Wake the detached chain while still holding ci->mu: the waiters
     * block on ci->mu in their post-suspend reconcile before returning,
     * so their stack nodes cannot die under this walk. */
    while (list) {
        swait *next = list->next;
        cogo_wakeup_now(list->tok);
        list = next;
    }
    cogo_os_mu_unlock(&ci->mu);
    return n_coros + n_os;
}

int cogo_cond_waiter_count(cogo_cond *c)
{
    if (!c) {
        return 0;
    }
    cond_impl *ci = slot_ptr(c->_cogo_storage);
    if (!ci) {
        return 0;
    }
    cogo_os_mu_lock(&ci->mu);
    int n = ci->nwait;
    cogo_os_mu_unlock(&ci->mu);
    return n;
}

cogo_result cogo_cond_init(cogo_cond *c)
{
    if (!c) {
        return COGO_EINVAL;
    }
    cond_impl *old = slot_ptr(c->_cogo_storage);
    if (old) {
        cogo_os_mu_lock(&old->mu);
        int bad = old->q.head != NULL || old->n_os > 0;
        cogo_os_mu_unlock(&old->mu);
        return bad ? COGO_EBADSTATE : COGO_OK;
    }
    return slot_lazy_init(c->_cogo_storage, sizeof(cond_impl), cond_build)
               ? COGO_OK : COGO_ENOMEM;
}

cogo_result cogo_cond_destroy(cogo_cond *c)
{
    if (!c) {
        return COGO_EINVAL;
    }
    cond_impl *ci = slot_ptr(c->_cogo_storage);
    if (!ci) {
        return COGO_OK;
    }
    cogo_os_mu_lock(&ci->mu);
    int busy = ci->q.head != NULL || ci->n_os > 0;
    cogo_os_mu_unlock(&ci->mu);
    if (busy) {
        return COGO_EBADSTATE;
    }
    cogo_os_mu_destroy(&ci->mu);
    cogo_os_cv_destroy(&ci->cv_os);
    sync_zomb_add(ci);                 /* a blocked cond_waiter may wake on it */
    slot_clear(c->_cogo_storage);
    return COGO_OK;
}

/* ------------------------------------------------------------------ */
/* waitgroup                                                           */
/* ------------------------------------------------------------------ */

typedef struct wg_impl {
    cogo_os_mu mu;
    cogo_os_cv  cv_os;
    swait_list      q;
    int             count;
    int             dying;     /* destroy in progress: refuse new adds   */
} wg_impl;

/* slot_lazy_init build callback: construct the waitgroup impl members. */
static void wg_build(void *p)
{
    wg_impl *w = p;
    cogo_os_mu_init(&w->mu);
    cogo_os_cv_init(&w->cv_os);
}

/* Waitgroup blob -> impl, building on first touch (never NULL). */
static wg_impl *wg_of(cogo_waitgroup *wg)
{
    return slot_lazy_init(wg->_cogo_storage, sizeof(wg_impl), wg_build);
}

/* Wake everything parked on w; caller holds w->mu, this releases it.
 * The wake walk runs under w->mu: waiters re-take w->mu after suspend
 * before returning (cogo_waitgroup_wait), so their stack nodes stay alive
 * until this loop is done. */
static void wg_wake_zero(wg_impl *w)
{
    swait *list = w->q.head;
    w->q.head = w->q.tail = NULL;
    cogo_os_cv_bcast(&w->cv_os);       /* inside mu: no cv-after-free    */
    while (list) {
        swait *next = list->next;
        cogo_wakeup_now(list->tok);
        list = next;
    }
    cogo_os_mu_unlock(&w->mu);
}

cogo_result cogo_waitgroup_add(cogo_waitgroup *wg, int delta)
{
    if (!wg) {
        return COGO_EINVAL;
    }
    wg_impl *w = wg_of(wg);
    if (!w) {
        return COGO_ENOMEM;
    }
    cogo_os_mu_lock(&w->mu);
    if (w->dying) {                    /* destroy won the race           */
        cogo_os_mu_unlock(&w->mu);
        return COGO_EBADSTATE;
    }
    if (w->count + delta < 0) {        /* validate BEFORE mutating       */
        cogo_os_mu_unlock(&w->mu);
        return COGO_EINVAL;
    }
    w->count += delta;
    if (w->count == 0) {
        wg_wake_zero(w);
        return COGO_OK;
    }
    cogo_os_mu_unlock(&w->mu);
    return COGO_OK;
}

/* done() core on the impl pointer. The task trampoline releases through
   this instead of cogo_waitgroup_done(wg): a slow task (e.g. a ticker
   outliving the caller's wait_ms timeout) finishes after the waitgroup
   blob's stack frame is gone, and re-reading the blob there makes stack
   garbage look like an impl pointer -> its ->mu can land in a dead
   frame and the worker futex-waits forever (scheduler-stop join hang).
   The task's own add(1) reference keeps w alive until this runs. */
static void wg_release(wg_impl *w)
{
    cogo_os_mu_lock(&w->mu);
    if (w->count <= 0) {
        /* Caller bug: the task already called done() itself (double
         * decrement on an auto-done task), or add() underflowed. cogo_
         * waitgroup_add validates and refuses; this trampoline path had
         * no such floor and silently took the counter to -1, which makes
         * count != 0 forever -> a wait that starts after the double-done
         * parks on cv_os and never wakes (observed live: mediaserver
         * player-close join hang; bare wait test hung on 2fc4b2f+).
         * Match add()'s contract: refuse, leave the counter unchanged. */
        cogo_os_mu_unlock(&w->mu);
        return;
    }
    w->count--;
    if (w->count == 0) {
        wg_wake_zero(w);
        return;
    }
    cogo_os_mu_unlock(&w->mu);
}

cogo_result cogo_waitgroup_done(cogo_waitgroup *wg)
{
    return cogo_waitgroup_add(wg, -1);
}

int cogo_waitgroup_count(cogo_waitgroup *wg)
{
    if (!wg) {
        return 0;
    }
    wg_impl *w = slot_ptr(wg->_cogo_storage);
    if (!w) {
        return 0;
    }
    cogo_os_mu_lock(&w->mu);
    int c = w->count;
    cogo_os_mu_unlock(&w->mu);
    return c;
}

cogo_result cogo_waitgroup_wait(cogo_waitgroup *wg)
{
    if (!wg) {
        return COGO_EINVAL;
    }
    wg_impl *w = wg_of(wg);
    if (!w) {
        return COGO_ENOMEM;
    }
    if (!cogo_in_coroutine()) {
        cogo_os_mu_lock(&w->mu);
        while (w->count != 0) {
            cogo_os_cv_wait(&w->cv_os, &w->mu);
        }
        cogo_os_mu_unlock(&w->mu);
        return COGO_OK;
    }

    swait node;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&w->mu);
        if (w->count == 0) {
            cogo_os_mu_unlock(&w->mu);
            return COGO_OK;
        }
        node.tok = tok;
        node.granted = 0;
        swait_push(&w->q, &node);
        cogo_os_mu_unlock(&w->mu);

        cogo_suspend();

        cogo_os_mu_lock(&w->mu);
        swait_unlink(&w->q, &node);
        int count = w->count;
        cogo_os_mu_unlock(&w->mu);

        if (count == 0) {
            return COGO_OK;            /* completion wins over cancel    */
        }
        if (cogo_task_canceled()) {
            return COGO_ECANCELED;
        }
        /* spurious wake: re-enter the wait */
    }
}

cogo_result cogo_waitgroup_wait_ms(cogo_waitgroup *wg, cogo_ms timeout_ms)
{
    if (!wg) {
        return COGO_EINVAL;
    }
    if (timeout_ms < 0) {
        return COGO_EINVAL;
    }
    wg_impl *w = wg_of(wg);
    if (!w) {
        return COGO_ENOMEM;
    }

    int done;
    if (timeout_ms == 0) {
        cogo_os_mu_lock(&w->mu);
        done = (w->count == 0);
        cogo_os_mu_unlock(&w->mu);
        return done ? COGO_OK : COGO_ETIMEDOUT;
    }

    if (!cogo_in_coroutine()) {
        /* OS-thread path: timed wait on the cv. cogo_os_cv_init uses the
         * default condattr, i.e. CLOCK_REALTIME, so the abstime is
         * realtime. */
        struct timespec dl;
        cogo_os_deadline_after_ms(&dl, timeout_ms); /* os.h: platform split */
        cogo_os_mu_lock(&w->mu);
        int rc = 0;
        while (w->count != 0 && rc == 0) {
            rc = cogo_os_cv_wait_until(&w->cv_os, &w->mu, &dl);
        }
        done = (w->count == 0);
        cogo_os_mu_unlock(&w->mu);
        return done ? COGO_OK : COGO_ETIMEDOUT;
    }

    /* Coroutine path: publish-before-suspend, then a timer-backed
     * deadline. The deadline is armed once, before the loop; a wakeup
     * that wins over it returns OK even in the exact-microsecond race
     * (suspend_until reports ETIMEDOUT whenever the deadline did
     * arrive). */
    cogo_us now = cogo_now_us();
    cogo_us dl = cogo_deadline_add_ms(now, timeout_ms);
    swait node;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&w->mu);
        if (w->count == 0) {
            cogo_os_mu_unlock(&w->mu);
            return COGO_OK;
        }
        node.tok = tok;
        node.granted = 0;
        swait_push(&w->q, &node);
        cogo_os_mu_unlock(&w->mu);

        cogo_result r = cogo_suspend_until(dl, NULL);

        cogo_os_mu_lock(&w->mu);
        swait_unlink(&w->q, &node);
        int count = w->count;
        cogo_os_mu_unlock(&w->mu);

        if (count == 0) {
            return COGO_OK;            /* completion wins over timeout    */
        }
        if (r == COGO_ETIMEDOUT) {
            return COGO_ETIMEDOUT;
        }
        if (cogo_task_canceled()) {
            return COGO_ECANCELED;
        }
        /* spurious wake: re-enter the wait (deadline still armed) */
    }
}

/* wg Go(): trampoline ensures done() on every exit path of the task.
   The task keeps the impl pointer (grabbed while add() holds a
   reference), never the waitgroup blob: the blob may live in a caller
   stack frame that is already gone when the task finishes. */
typedef struct wg_task {
    cogo_task_fn    fn;
    void           *ctx;
    wg_impl        *w;
} wg_task;

/* Trampoline body for waitgroup_go: run the user fn, release the impl
 * reference the Go() grabbed (never re-reads the blob), free the task. */
static cogo_result wg_trampoline(void *p)
{
    wg_task *t = p;
    cogo_result r = t->fn(t->ctx);
    wg_release(t->w);
    free(t);
    return r;
}

/* Shared body of waitgroup_go / go_with: add(1) first (it both guards
 * against a dying wg and pins the impl), grab the impl pointer, allocate
 * the wg_task, then submit the trampoline; rolls the add back if the
 * submission fails. */
static cogo_result wg_go_common(cogo_waitgroup *wg, const cogo_go_opts *opts,
                                cogo_task_fn fn, void *ctx)
{
    if (!wg || !fn) {
        return COGO_EINVAL;
    }
    cogo_result r = cogo_waitgroup_add(wg, 1);
    if (r != COGO_OK) {
        return r;
    }
    wg_impl *w = wg_of(wg);            /* add(1) above guarantees it     */
    wg_task *t = calloc(1, sizeof(*t));
    if (!t) {
        wg_release(w);                 /* rollback before returning      */
        return COGO_ENOMEM;
    }
    t->fn = fn;
    t->ctx = ctx;
    t->w = w;
    cogo_id id;
    if (opts) {
        id = cogo_go_with(opts, wg_trampoline, t);
    } else {
        id = cogo_go(wg_trampoline, t);
    }
    if (id == 0) {
        /* Task never started: roll the reservation back so the group
         * does not wait forever on a phantom member. */
        wg_release(w);
        free(t);
        const char *err = cogo_last_error();
        return (err && strstr(err, "cannot allocate")) ? COGO_ENOMEM
                                                       : COGO_EBADSTATE;
    }
    return COGO_OK;
}

cogo_result cogo_waitgroup_go(cogo_waitgroup *wg, cogo_task_fn fn, void *ctx)
{
    return wg_go_common(wg, NULL, fn, ctx);
}

cogo_result cogo_waitgroup_go_with(cogo_waitgroup *wg, const cogo_go_opts *opts,
                                   cogo_task_fn fn, void *ctx)
{
    return wg_go_common(wg, opts, fn, ctx);
}

cogo_result cogo_waitgroup_init(cogo_waitgroup *wg)
{
    if (!wg) {
        return COGO_EINVAL;
    }
    wg_impl *old = slot_ptr(wg->_cogo_storage);
    if (old) {
        cogo_os_mu_lock(&old->mu);
        int bad = old->q.head != NULL;
        cogo_os_mu_unlock(&old->mu);
        return bad ? COGO_EBADSTATE : COGO_OK;
    }
    return slot_lazy_init(wg->_cogo_storage, sizeof(wg_impl), wg_build)
               ? COGO_OK : COGO_ENOMEM;
}

cogo_result cogo_waitgroup_destroy(cogo_waitgroup *wg)
{
    if (!wg) {
        return COGO_EINVAL;
    }
    wg_impl *w = slot_ptr(wg->_cogo_storage);
    if (!w) {
        return COGO_OK;
    }
    cogo_os_mu_lock(&w->mu);
    /* A trailing done() can land between the old q.head check and the
     * free below (its bcast would then hit a destroyed cv), so gate on
     * count too and flip `dying` while holding mu: any add() that races
     * this section either ran before (count already 0) or sees dying. */
    if (w->count != 0 || w->q.head != NULL) {
        cogo_os_mu_unlock(&w->mu);
        return COGO_EBADSTATE;
    }
    w->dying = 1;
    cogo_os_mu_unlock(&w->mu);
    cogo_os_mu_destroy(&w->mu);
    cogo_os_cv_destroy(&w->cv_os);
    sync_zomb_add(w);                  /* a blocked add() may wake on it */
    slot_clear(wg->_cogo_storage);
    return COGO_OK;
}

/* ------------------------------------------------------------------ */
/* once                                                                */
/* ------------------------------------------------------------------ */
/* The 8-byte blob holds the state word only:
 *   bit0 (1)  BUSY  - an init is running
 *   bit1 (2)  DONE  - init completed
 * Coroutine waiters park on a global list keyed by the once address, under
 * cogo_g_lock (there is no impl->mu for a state word). OS threads wait on
 * one global condvar paired with cogo_g_lock.
 * Self-deadlock detection: while BUSY the runner's task id is recorded in
 * g_once_runners; re-entry from the SAME coroutine is COGO_EINTERNAL.
 * A deadlock between two DIFFERENT coroutines' onces is not detected.
 */

#define ONCE_BUSY 1u
#define ONCE_DONE 2u

typedef struct once_wait {
    cogo_suspend_token tok;
    cogo_once         *once;
    struct once_wait  *next;
} once_wait;

static once_wait *g_once_waits;                  /* cogo_g_lock */

static cogo_os_cv g_once_os_cv = COGO_OS_CV_INIT;

/* Push a coroutine waiter (g_lock held). Nodes live on the waiter's
 * stack; the runner unlinks them at completion. */
static void once_waiter_push(once_wait *w)
{
    w->next = g_once_waits;
    g_once_waits = w;
}

typedef struct once_runner {
    cogo_once *once;
    uint64_t   runner_task;              /* 0 = an OS thread is running it */
    cogo_os_tid runner_os;               /* valid when runner_task == 0 */
    struct once_runner *next;
} once_runner;

static once_runner *g_once_runners;              /* cogo_g_lock */

/* Detach every waiter parked on `once`; returns the detached list. */
static once_wait *once_take_waiters(cogo_once *o)
{
    once_wait **pp = &g_once_waits;
    once_wait *out = NULL, *out_tail = NULL;
    while (*pp) {
        once_wait *w = *pp;
        if (w->once == o) {
            *pp = w->next;
            w->next = NULL;
            if (out_tail) {
                out_tail->next = w;
            } else {
                out = w;
            }
            out_tail = w;
        } else {
            pp = &w->next;
        }
    }
    return out;
}

/* Is `o` currently being run by the caller itself? Coroutines compare task
 * ids; OS threads compare thread ids (task id is 0 for them). Detecting this
 * turns a self-deadlock into COGO_EINTERNAL instead of a hang. */
static int once_is_self_run(cogo_once *o, whoami me)
{
    for (once_runner *r = g_once_runners; r; r = r->next) {
        if (r->once != o) {
            continue;
        }
        if (me.coro) {
            return r->runner_task != 0 && r->runner_task == me.task_id;
        }
        return r->runner_task == 0 && cogo_os_tid_equal(r->runner_os, cogo_os_tid_self());
    }
    return 0;
}

cogo_result cogo_once_init(cogo_once *o)
{
    if (!o) {
        return COGO_EINVAL;
    }
    atomic_store((_Atomic uint64_t *)o->_cogo_storage, 0);
    return COGO_OK;
}

/* Load the state word (BUSY/DONE bits; plain atomic read). */
static int once_state(const cogo_once *o)
{
    return (int)(atomic_load((_Atomic uint64_t *)o->_cogo_storage) & 3u);
}

cogo_result cogo_once_run(cogo_once *o, cogo_task_fn init, void *init_ctx)
{
    if (!o || !init) {
        return COGO_EINVAL;
    }
    _Atomic uint64_t *s = (_Atomic uint64_t *)o->_cogo_storage;
    /* fast path: done is the common case - a single atomic load, no
     * identity snapshot needed at all */
    if (once_state(o) & ONCE_DONE) {
        return COGO_OK;
    }
    whoami me = whoami_now();          /* snapshot once, outside g_lock  */

    for (;;) {
        int st = once_state(o);
        if (st & ONCE_DONE) {
            return COGO_OK;
        }
        if (st & ONCE_BUSY) {
            cogo_suspend_token wt = cogo_self_token(); /* take OUTSIDE g_lock:
                                                          self_token locks it */
            cogo_os_mu_lock(&cogo_g_lock);
            if (once_is_self_run(o, me)) {
                cogo_os_mu_unlock(&cogo_g_lock);
                return COGO_EINTERNAL; /* init re-entered this once       */
            }
            /* Re-check after taking g_lock: the runner may have finished
             * between our unlocked BUSY load and here, in which case its
             * wait list was already drained (or init failed and reset to
             * 0).  Publishing a waiter now would park with nobody left to
             * wake it. */
            int st2 = once_state(o);
            if (st2 & ONCE_DONE) {
                cogo_os_mu_unlock(&cogo_g_lock);
                return COGO_OK;
            }
            if (!(st2 & ONCE_BUSY)) {
                cogo_os_mu_unlock(&cogo_g_lock);
                continue;
            }
            if (!me.coro) {
                /* OS thread: block on the global condvar. */
                while (once_state(o) & ONCE_BUSY) {
                    cogo_os_cv_wait(&g_once_os_cv, &cogo_g_lock);
                }
                cogo_os_mu_unlock(&cogo_g_lock);
                if (once_state(o) & ONCE_DONE) {
                    return COGO_OK;
                }
                continue;              /* failed init reset to 0: retry   */
            }
            /* coroutine waiter: publish, then suspend */
            once_wait w = { wt, o, NULL };
            once_waiter_push(&w);
            cogo_os_mu_unlock(&cogo_g_lock);

            cogo_suspend();

            /* Resumed: always self-unlink (the runner may have taken us,
             * or this resume may be a cancel-requeue). */
            cogo_os_mu_lock(&cogo_g_lock);
            once_wait **pp = &g_once_waits;
            while (*pp && *pp != &w) {
                pp = &(*pp)->next;
            }
            if (*pp) {
                *pp = w.next;
            }
            cogo_os_mu_unlock(&cogo_g_lock);

            if (once_state(o) & ONCE_DONE) {
                return COGO_OK;        /* completion wins over cancel    */
            }
            if (cogo_task_canceled()) {
                return COGO_ECANCELED;
            }
            continue;                  /* spurious: re-check state       */
        }

        uint64_t want = 0;
        if (atomic_compare_exchange_strong(s, &want, ONCE_BUSY)) {
            once_runner r = { o, me.coro ? me.task_id : 0,
                              me.coro ? (cogo_os_tid)0 : cogo_os_tid_self(),
                              NULL };
            cogo_os_mu_lock(&cogo_g_lock);
            r.next = g_once_runners;
            g_once_runners = &r;
            cogo_os_mu_unlock(&cogo_g_lock);

            cogo_result rres = init(init_ctx);   /* may suspend: no g_lock */

            cogo_os_mu_lock(&cogo_g_lock);
            once_runner **rp = &g_once_runners;
            while (*rp && *rp != &r) {
                rp = &(*rp)->next;
            }
            if (*rp) {
                *rp = r.next;
            }
            once_wait *wake = once_take_waiters(o);
            /* Publish completion and wake every waiter while STILL holding
             * g_lock: resumed waiters must re-take g_lock to unlink before
             * they return, so their stack nodes stay alive under the wake
             * walk (a cancel-woken waiter could otherwise free its node
             * first). The OS-waiter broadcast also belongs under g_lock -
             * signalling after unlocking could slip between an OS waiter's
             * state check and its cv_wait and lose the wakeup. */
            atomic_store(s, (rres == COGO_OK) ? ONCE_DONE : 0u);
            /* failed init resets to 0 so another caller may retry */
            cogo_os_cv_bcast(&g_once_os_cv);
            while (wake) {
                once_wait *next = wake->next;
                cogo_wakeup_now_locked(wake->tok);
                wake = next;
            }
            cogo_os_mu_unlock(&cogo_g_lock);
            return rres;
        }
        /* lost the race: loop and re-check */
    }
}

/* ------------------------------------------------------------------ */
/* rwmutex                                                             */
/* ------------------------------------------------------------------ */
/* Writer-priority reader/writer lock. Invariants (all under mu):
 *   - writer == 1 implies n_readers == 0 (exclusive), and wtask/wtid name
 *     the owner (wtask != 0 for a coroutine, 0 + wtid for an OS thread).
 *   - rq non-empty implies writer == 1 or wq non-empty: readers only park
 *     when a writer holds or waits, so the release that empties the reader
 *     count always finds the next owner without scanning.
 *   - Release order is readers first (the whole parked flock at once),
 *     then writers: a writer releases to the reader flock, and the LAST
 *     reader to leave hands the lock to the head writer. New readers queue
 *     behind waiting writers, which is what makes the lock writer-priority.
 *
 * Batch grants return a chain of granted nodes (nodes live on the parked
 * coroutines' stacks). The waker walks and wakes the chain while STILL
 * holding mu: every woken reader/writer re-acquires mu after suspend before
 * it may return, so no stack node can be freed under the walk - even when
 * a waiter was also resumed early by cancel(). (Copying `next` before
 * waking outside mu was not enough: the early-running waiter could free
 * its node before the walk reached it; ASan caught it in rwm_wake_chain.)
 */

typedef struct rwm_impl {
    cogo_os_mu  mu;         /* guards everything below            */
    cogo_os_cv  cv_os;      /* OS-thread waiters (both kinds)     */
    swait_list  rq;         /* parked readers  (coroutines)       */
    swait_list  wq;         /* parked writers  (coroutines)       */
    int         n_readers;  /* active readers (0 while writing)   */
    int         writer;     /* 1 = write side held                */
    uint64_t    wtask;      /* writer owner task id, 0 = OS thread */
    cogo_os_tid wtid;
    int         n_os;       /* OS threads waiting on cv_os        */
    int         n_os_writers; /* OS writers waiting (reader gate)   */
} rwm_impl;

/* slot_lazy_init build callback: construct the rwm impl members. */
static void rwm_build(void *p)
{
    rwm_impl *r = p;
    cogo_os_mu_init(&r->mu);
    cogo_os_cv_init(&r->cv_os);
}

/* RWMutex blob -> impl, building on first touch (never NULL). */
static rwm_impl *rwm_of(cogo_rwmutex *m)
{
    return slot_lazy_init(m->_cogo_storage, sizeof(rwm_impl), rwm_build);
}

/* Does `me` match the recorded writer? Same compare rules as
 * mux_owner_is_me (task id for coroutines, tid for OS threads). */
static int rwm_writer_is_me(const rwm_impl *r, const whoami *me)
{
    if (me->coro) {
        return r->wtask != 0 && r->wtask == me->task_id;
    }
    return r->wtask == 0 && me->os_is_me &&
           cogo_os_tid_equal(r->wtid, cogo_os_tid_self());
}

/* Caller holds mu. Grant the next owners: the whole reader flock, or one
 * writer. Returns the head of a chain of granted nodes to wake (walk it
 * with mu NOT held; read ->next before each wakeup). */
static swait *rwm_release_locked(rwm_impl *r)
{
    /* Writer priority: a queued writer beats queued readers. Hand the lock
     * to the head writer first; readers are only released when wq is empty.
     * Granting the reader queue first here let a reader that slipped into
     * rq just before the release run ahead of a writer that was already
     * parked in wq - reader priority, the exact bug this lock exists to
     * prevent. Callers always wake the returned chain in order. */
    swait *h = r->wq.head;
    if (h) {
        r->wq.head = h->next;
        if (!r->wq.head) {
            r->wq.tail = NULL;
        }
        h->next = NULL;
        h->granted = 1;
        r->writer = 1;
        r->wtask = h->tok.task_id;
        return h;
    }
    /* OS-thread writer priority: coroutine readers queue behind an OS
     * writer too, otherwise a steady reader stream starves it forever. */
    if (r->n_os_writers > 0) {
        return NULL;
    }
    swait *chain = r->rq.head;
    if (chain) {
        int n = 0;
        swait *w = chain;
        while (w) {
            w->granted = 1;
            n++;
            w = w->next;
        }
        r->rq.head = r->rq.tail = NULL;
        r->n_readers += n;
        return chain;
    }
    return NULL;
}

/* Wake a granted chain. Caller HOLDS mu across the whole walk: waiters
 * cannot leave rlock/wlock without re-taking mu after suspend, so their
 * stack nodes remain valid until we return and release mu. */
static void rwm_wake_chain(swait *chain)
{
    while (chain) {
        swait *next = chain->next;
        cogo_wakeup_now(chain->tok);
        chain = next;
    }
}

/* Completely idle: no holder of either side, no waiter of any kind. */
static int rwm_idle_locked(const rwm_impl *r)
{
    return !r->writer && r->n_readers == 0 &&
           !r->rq.head && !r->wq.head && r->n_os == 0;
}

cogo_result cogo_rwmutex_rlock(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *r = rwm_of(m);
    if (!r) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();

    if (!me.coro) {
        cogo_os_mu_lock(&r->mu);
        while (r->writer || r->wq.head || r->n_os_writers > 0) {
            r->n_os++;
            cogo_os_cv_wait(&r->cv_os, &r->mu);
            r->n_os--;
        }
        r->n_readers++;
        cogo_os_mu_unlock(&r->mu);
        return COGO_OK;
    }

    swait w;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&r->mu);
        if (!r->writer && !r->wq.head && r->n_os_writers == 0) {
            r->n_readers++;
            cogo_os_mu_unlock(&r->mu);
            return COGO_OK;
        }
        w.tok = tok;
        w.granted = 0;
        swait_push(&r->rq, &w);
        cogo_os_mu_unlock(&r->mu);

        cogo_suspend();                    /* publish-before-suspend done */

        cogo_os_mu_lock(&r->mu);
        swait_unlink(&r->rq, &w);
        int granted = w.granted;
        if (granted && cogo_task_canceled()) {
            /* We own a reader slot but are dead: give it back so the
             * writer wake chain does not wait on a ghost. */
            r->n_readers--;
            swait *chain = (r->n_readers == 0) ? rwm_release_locked(r) : NULL;
            if (r->n_os > 0) {
                cogo_os_cv_bcast(&r->cv_os);
            }
            rwm_wake_chain(chain);
            cogo_os_mu_unlock(&r->mu);
            return COGO_ECANCELED;
        }
        cogo_os_mu_unlock(&r->mu);

        if (granted) {
            return COGO_OK;
        }
        if (cogo_task_canceled()) {
            return COGO_ECANCELED;
        }
        /* spurious wake (cancel-requeue race): re-run the whole race */
    }
}

cogo_result cogo_rwmutex_try_rlock(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *r = rwm_of(m);
    if (!r) {
        return COGO_ENOMEM;
    }
    cogo_os_mu_lock(&r->mu);
    if (r->writer || r->wq.head || r->n_os_writers > 0) {
        cogo_os_mu_unlock(&r->mu);
        return COGO_EBUSY;                 /* a writer holds or waits      */
    }
    r->n_readers++;
    cogo_os_mu_unlock(&r->mu);
    return COGO_OK;
}

cogo_result cogo_rwmutex_wlock(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *r = rwm_of(m);
    if (!r) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();

    if (!me.coro) {
        cogo_os_mu_lock(&r->mu);
        while (r->writer || r->n_readers) {
            r->n_os++;
            r->n_os_writers++;
            cogo_os_cv_wait(&r->cv_os, &r->mu);
            r->n_os_writers--;
            r->n_os--;
        }
        r->writer = 1;
        r->wtask = 0;
        r->wtid = cogo_os_tid_self();
        cogo_os_mu_unlock(&r->mu);
        return COGO_OK;
    }

    swait w;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&r->mu);
        if (!r->writer && !r->n_readers) {
            r->writer = 1;
            r->wtask = tok.task_id;
            r->wtid = cogo_os_tid_self();
            cogo_os_mu_unlock(&r->mu);
            return COGO_OK;
        }
        if (r->writer && rwm_writer_is_me(r, &me)) {
            /* Handoff predates our suspend (see cogo_mutex_lock). */
            cogo_os_mu_unlock(&r->mu);
            return COGO_OK;
        }
        w.tok = tok;
        w.granted = 0;
        swait_push(&r->wq, &w);
        cogo_os_mu_unlock(&r->mu);

        cogo_suspend();                    /* publish-before-suspend done */

        cogo_os_mu_lock(&r->mu);
        swait_unlink(&r->wq, &w);
        int granted = w.granted;
        if (granted && cogo_task_canceled()) {
            /* The lock was handed to us and we are dead: pass it on. */
            r->writer = 0;
            r->wtask = 0;
            swait *chain = rwm_release_locked(r);
            if (r->n_os > 0) {
                cogo_os_cv_bcast(&r->cv_os);
            }
            rwm_wake_chain(chain);
            cogo_os_mu_unlock(&r->mu);
            return COGO_ECANCELED;
        }
        cogo_os_mu_unlock(&r->mu);

        if (granted) {
            return COGO_OK;                /* wtask already set at handoff */
        }
        if (cogo_task_canceled()) {
            return COGO_ECANCELED;
        }
        /* spurious wake (cancel-requeue race): re-run the whole race */
    }
}

cogo_result cogo_rwmutex_try_wlock(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *r = rwm_of(m);
    if (!r) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();
    cogo_os_mu_lock(&r->mu);
    if (r->writer || r->n_readers || r->wq.head || r->n_os_writers > 0) {
        cogo_os_mu_unlock(&r->mu);
        return COGO_EBUSY;
    }
    r->writer = 1;
    if (me.coro) {
        r->wtask = me.task_id;
    } else {
        r->wtask = 0;
        r->wtid = cogo_os_tid_self();
    }
    cogo_os_mu_unlock(&r->mu);
    return COGO_OK;
}

cogo_result cogo_rwmutex_runlock(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *r = rwm_of(m);
    if (!r) {
        return COGO_ENOMEM;
    }
    cogo_os_mu_lock(&r->mu);
    if (r->n_readers <= 0) {
        cogo_os_mu_unlock(&r->mu);
        return COGO_EPERM;                 /* no reader slot to give back  */
    }
    r->n_readers--;
    swait *chain = NULL;
    if (r->n_readers == 0) {
        chain = rwm_release_locked(r);     /* readers still queued, else   */
    }                                      /* the waiting head writer      */
    if (r->n_os > 0) {                     /* conservative: both wait kinds */
        cogo_os_cv_bcast(&r->cv_os);       /* share one cv                 */
    }
    rwm_wake_chain(chain);                 /* under mu: nodes stay alive   */
    cogo_os_mu_unlock(&r->mu);
    return COGO_OK;
}

cogo_result cogo_rwmutex_wunlock(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *r = rwm_of(m);
    if (!r) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();
    cogo_os_mu_lock(&r->mu);
    if (!r->writer || !rwm_writer_is_me(r, &me)) {
        cogo_os_mu_unlock(&r->mu);
        return COGO_EPERM;
    }
    r->writer = 0;
    r->wtask = 0;
    swait *chain = rwm_release_locked(r);
    if (r->n_os > 0) {
        cogo_os_cv_bcast(&r->cv_os);
    }
    rwm_wake_chain(chain);                 /* under mu: nodes stay alive   */
    cogo_os_mu_unlock(&r->mu);
    return COGO_OK;
}

int cogo_rwmutex_is_idle(const cogo_rwmutex *m)
{
    if (!m) {
        return 1;
    }
    rwm_impl *r = slot_ptr(m->_cogo_storage);
    if (!r) {
        return 1;                          /* never used: idle             */
    }
    cogo_os_mu_lock(&r->mu);
    int idle = rwm_idle_locked(r);
    cogo_os_mu_unlock(&r->mu);
    return idle;
}

cogo_result cogo_rwmutex_init(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *old = slot_ptr(m->_cogo_storage);
    if (old) {
        cogo_os_mu_lock(&old->mu);
        int bad = !rwm_idle_locked(old);
        cogo_os_mu_unlock(&old->mu);
        return bad ? COGO_EBADSTATE : COGO_OK;
    }
    return slot_lazy_init(m->_cogo_storage, sizeof(rwm_impl), rwm_build)
               ? COGO_OK : COGO_ENOMEM;
}

cogo_result cogo_rwmutex_destroy(cogo_rwmutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    rwm_impl *r = slot_ptr(m->_cogo_storage);
    if (!r) {
        return COGO_OK;                    /* zero blob: nothing to do     */
    }
    cogo_os_mu_lock(&r->mu);
    int busy = !rwm_idle_locked(r);
    cogo_os_mu_unlock(&r->mu);
    if (busy) {
        return COGO_EBADSTATE;
    }
    cogo_os_mu_destroy(&r->mu);
    cogo_os_cv_destroy(&r->cv_os);
    free(r);
    slot_clear(m->_cogo_storage);
    return COGO_OK;
}
