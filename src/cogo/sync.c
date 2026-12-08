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
 *  4. Lock order: cogo_g_lock is the ROOT - impl->mu -> g_lock is
 *     FORBIDDEN. Tokens and self identity are snapshotted BEFORE taking
 *     impl->mu; cogo_wakeup() runs AFTER releasing impl->mu.
 *
 *  5. Blob slots: _cogo_storage[0] is an atomic pointer: 0 = not built,
 *     SLOT_BUSY = a builder is mid-malloc (malloc never suspends; racers
 *     spin or rebuild), anything else = impl pointer. Zero-initialized
 *     storage therefore works, per the COGO_*_INIT contract.
 *
 * Deadline variants (lock_until/lock_for, cond_wait_for/until, waitgroup
 * wait_ms) return COGO_EUNSUPPORTED until the timer module lands; see
 * NOTES.md "v0.1 scope".
 */
#include "cogo/sync.h"
#include "internal.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define SLOT_BUSY ((uint64_t)-1)

/* ------------------------------------------------------------------ */
/* blob slot helpers                                                   */
/* ------------------------------------------------------------------ */

static void *slot_ptr(const uint64_t *blob)
{
    uint64_t v = atomic_load((_Atomic uint64_t *)(uintptr_t)blob);
    return (v == 0 || v == SLOT_BUSY) ? NULL : (void *)(uintptr_t)v;
}

/* Build-on-demand. `build` initializes pthread members; must not suspend. */
static void *slot_lazy_init(uint64_t *blob, size_t impl_size, void (*build)(void *))
{
    _Atomic uint64_t *s = (_Atomic uint64_t *)blob;
    for (;;) {
        uint64_t v = atomic_load(s);
        if (v == SLOT_BUSY) {
            sched_yield();
            continue;
        }
        if (v != 0) {
            return (void *)(uintptr_t)v;
        }
        if (!atomic_compare_exchange_strong(s, &v, SLOT_BUSY)) {
            continue;                      /* someone else is building    */
        }
        void *impl = calloc(1, impl_size);
        if (!impl) {
            atomic_store(s, 0);            /* release the slot            */
            return NULL;
        }
        build(impl);
        atomic_store(s, (uint64_t)(uintptr_t)impl);
        return impl;
    }
}

/* ------------------------------------------------------------------ */
/* shared wait-node list (FIFO)                                        */
/* ------------------------------------------------------------------ */

typedef struct swait {
    cogo_suspend_token tok;
    struct swait      *next;
    int                granted;   /* written only by the mutex handoff  */
} swait;

typedef struct swait_list {
    swait *head, *tail;
} swait_list;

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
    pthread_mutex_t mu;         /* guards everything below            */
    pthread_cond_t  cv_os;      /* OS-thread waiters                  */
    swait_list      q;
    int             locked;
    int             n_os;
    uint64_t        owner_task; /* 0 = an OS thread holds it          */
    pthread_t       owner_tid;
} mux_impl;

static void mux_build(void *p)
{
    mux_impl *m = p;
    pthread_mutex_init(&m->mu, NULL);
    pthread_cond_init(&m->cv_os, NULL);
}

static mux_impl *mux_of(cogo_mutex *m)
{
    return slot_lazy_init(m->_cogo_storage, sizeof(mux_impl), mux_build);
}

/* Who the caller is, snapshotted OUTSIDE impl->mu (g_lock is the root). */
typedef struct whoami {
    int       coro;
    uint64_t  task_id;      /* valid iff coro */
    int       os_is_me;     /* pthread_equal check */
} whoami;

static whoami whoami_now(void)
{
    whoami w;
    w.coro = cogo_in_coroutine();
    if (w.coro) {
        w.task_id = cogo_self_token().task_id;
        w.os_is_me = 0;
    } else {
        w.task_id = 0;
        w.os_is_me = pthread_equal(pthread_self(), pthread_self());
    }
    return w;
}

static int mux_owner_is_me(const mux_impl *m, const whoami *me)
{
    if (me->coro) {
        return m->owner_task != 0 && m->owner_task == me->task_id;
    }
    return m->owner_task == 0 && me->os_is_me &&
           pthread_equal(m->owner_tid, pthread_self());
}

/* Transfer the lock to the FIFO head, or release it. Caller holds m->mu.
 * Returns 1 + token when a coroutine waiter was handed the lock. */
static int mux_handoff_locked(mux_impl *m, cogo_suspend_token *out)
{
    swait *h = m->q.head;
    if (h) {
        m->q.head = h->next;
        if (!m->q.head) {
            m->q.tail = NULL;
        }
        h->next = NULL;
        h->granted = 1;
        m->owner_task = h->tok.task_id;
        *out = h->tok;
        return 1;
    }
    m->locked = 0;
    m->owner_task = 0;
    if (m->n_os > 0) {
        pthread_cond_signal(&m->cv_os);
    }
    out->task_id = 0;
    return 0;
}

cogo_result cogo_mutex_lock(cogo_mutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *mi = mux_of(m);
    if (!mi) {
        return COGO_ENOMEM;
    }
    whoami me = whoami_now();

    if (!me.coro) {
        pthread_mutex_lock(&mi->mu);
        while (mi->locked) {
            mi->n_os++;
            pthread_cond_wait(&mi->cv_os, &mi->mu);
            mi->n_os--;
        }
        mi->locked = 1;
        mi->owner_task = 0;
        mi->owner_tid = pthread_self();
        pthread_mutex_unlock(&mi->mu);
        return COGO_OK;
    }

    swait w;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        pthread_mutex_lock(&mi->mu);
        if (!mi->locked) {
            mi->locked = 1;
            mi->owner_task = tok.task_id;
            mi->owner_tid = pthread_self();
            pthread_mutex_unlock(&mi->mu);
            return COGO_OK;
        }
        if (mi->owner_task == tok.task_id && tok.task_id != 0) {
            /* Handoff predates our suspend: unlock() already granted
             * the lock to us (owner_task == self) while we were still
             * RUNNING - its wakeup only left a wake_flag. The grant is
             * already ours; take it without re-queueing (a non-recursive
             * mutex can only observe owner==self through that window). */
            pthread_mutex_unlock(&mi->mu);
            return COGO_OK;
        }
        w.tok = tok;
        w.granted = 0;
        swait_push(&mi->q, &w);
        pthread_mutex_unlock(&mi->mu);

        cogo_suspend();                /* publish-before-suspend done    */

        /* Resumed: unlink ourselves (may already be gone via handoff). */
        pthread_mutex_lock(&mi->mu);
        swait_unlink(&mi->q, &w);
        int granted = w.granted;
        pthread_mutex_unlock(&mi->mu);

        if (granted) {
            if (cogo_task_canceled()) {
                /* Handed to us but we are dead: return it right here so
                 * the lock can never leak to a canceled task. */
                cogo_suspend_token next;
                int handed;
                pthread_mutex_lock(&mi->mu);
                handed = mux_handoff_locked(mi, &next);
                pthread_mutex_unlock(&mi->mu);
                if (handed) {
                    cogo_wakeup_now(next);
                }
                return COGO_ECANCELED;
            }
            return COGO_OK;            /* owner_task is already us       */
        }
        if (cogo_task_canceled()) {
            return COGO_ECANCELED;
        }
        /* spurious wake (cancel-requeue race): re-run the whole race */
    }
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
    pthread_mutex_lock(&mi->mu);
    if (mi->locked) {
        pthread_mutex_unlock(&mi->mu);
        return COGO_EBUSY;
    }
    mi->locked = 1;
    if (me.coro) {
        mi->owner_task = me.task_id;
    } else {
        mi->owner_task = 0;
        mi->owner_tid = pthread_self();
    }
    pthread_mutex_unlock(&mi->mu);
    return COGO_OK;
}

cogo_result cogo_mutex_lock_until(cogo_mutex *m, cogo_us deadline_us)
{
    (void)m; (void)deadline_us;
    return COGO_EUNSUPPORTED;          /* timer module pending */
}

cogo_result cogo_mutex_lock_for(cogo_mutex *m, cogo_us duration_us)
{
    (void)m; (void)duration_us;
    return COGO_EUNSUPPORTED;          /* timer module pending */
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
    pthread_mutex_lock(&mi->mu);
    if (!mi->locked || !mux_owner_is_me(mi, &me)) {
        pthread_mutex_unlock(&mi->mu);
        return COGO_EPERM;
    }
    cogo_suspend_token next;
    int handed = mux_handoff_locked(mi, &next);
    pthread_mutex_unlock(&mi->mu);
    if (handed) {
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
    pthread_mutex_lock(&mi->mu);
    int locked = mi->locked;
    pthread_mutex_unlock(&mi->mu);
    return locked;
}

cogo_result cogo_mutex_init(cogo_mutex *m)
{
    if (!m) {
        return COGO_EINVAL;
    }
    mux_impl *old = slot_ptr(m->_cogo_storage);
    if (old) {
        pthread_mutex_lock(&old->mu);
        int bad = old->locked || old->q.head != NULL || old->n_os > 0;
        pthread_mutex_unlock(&old->mu);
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
    pthread_mutex_lock(&mi->mu);
    int busy = mi->locked || mi->q.head != NULL || mi->n_os > 0;
    pthread_mutex_unlock(&mi->mu);
    if (busy) {
        return COGO_EBADSTATE;
    }
    pthread_mutex_destroy(&mi->mu);
    pthread_cond_destroy(&mi->cv_os);
    free(mi);
    atomic_store((_Atomic uint64_t *)m->_cogo_storage, 0);
    return COGO_OK;
}

/* ------------------------------------------------------------------ */
/* cond                                                                */
/* ------------------------------------------------------------------ */

typedef struct cond_impl {
    pthread_mutex_t mu;         /* guards the list and counters       */
    pthread_cond_t  cv_os;      /* OS-thread waiters                  */
    swait_list      q;
    int             nwait;      /* coroutine waiters parked now       */
    int             n_os;
} cond_impl;

static void cond_build(void *p)
{
    cond_impl *c = p;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv_os, NULL);
}

static cond_impl *cond_of(cogo_cond *c)
{
    return slot_lazy_init(c->_cogo_storage, sizeof(cond_impl), cond_build);
}

/* Detach the whole waiter list. Caller holds ci->mu. */
static swait *cond_take_all_locked(cond_impl *ci, int *n_coros)
{
    swait *list = ci->q.head;
    ci->q.head = ci->q.tail = NULL;
    *n_coros = ci->nwait;
    ci->nwait = 0;
    return list;
}

cogo_result cogo_cond_wait(cogo_cond *c, cogo_mutex *m)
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

    pthread_mutex_lock(&mi->mu);
    int holds = mi->locked && mux_owner_is_me(mi, &me);
    pthread_mutex_unlock(&mi->mu);
    if (!holds) {
        return COGO_EPERM;             /* pthread would be UB here       */
    }

    if (!me.coro) {
        /* OS thread: release m, block on the condvar, retake m. */
        cogo_suspend_token next;
        int handed;
        pthread_mutex_lock(&mi->mu);
        handed = mux_handoff_locked(mi, &next);
        pthread_mutex_unlock(&mi->mu);
        if (handed) {
            cogo_wakeup_now(next);
        }
        pthread_mutex_lock(&ci->mu);
        ci->n_os++;
        pthread_cond_wait(&ci->cv_os, &ci->mu);
        ci->n_os--;
        pthread_mutex_unlock(&ci->mu);
        return cogo_mutex_lock(m);
    }

    /* Coroutine path. */
    swait w;
    cogo_suspend_token tok = cogo_self_token();
    pthread_mutex_lock(&ci->mu);
    w.tok = tok;
    w.granted = 0;
    swait_push(&ci->q, &w);
    ci->nwait++;
    pthread_mutex_unlock(&ci->mu);

    cogo_mutex_unlock(m);              /* release while parked           */
    cogo_suspend();

    /* Resumed: notify_one may already have unlinked us. */
    pthread_mutex_lock(&ci->mu);
    if (swait_unlink(&ci->q, &w)) {
        ci->nwait--;               /* only if notify did not already   */
    }
    pthread_mutex_unlock(&ci->mu);

    cogo_result r = cogo_mutex_lock(m);/* retake; may re-park            */
    if (r != COGO_OK) {
        return r;                      /* canceled while re-locking      */
    }
    return cogo_task_canceled() ? COGO_ECANCELED : COGO_OK;
}

cogo_result cogo_cond_wait_for(cogo_cond *c, cogo_mutex *m,
                               cogo_predicate pred, void *pred_ctx)
{
    (void)c; (void)m; (void)pred; (void)pred_ctx;
    return COGO_EUNSUPPORTED;          /* timer module pending */
}

cogo_result cogo_cond_wait_until(cogo_cond *c, cogo_mutex *m,
                                 cogo_us deadline_us,
                                 cogo_predicate pred, void *pred_ctx)
{
    (void)c; (void)m; (void)deadline_us; (void)pred; (void)pred_ctx;
    return COGO_EUNSUPPORTED;
}

cogo_result cogo_cond_wait_for_ms(cogo_cond *c, cogo_mutex *m,
                                  cogo_ms timeout_ms,
                                  cogo_predicate pred, void *pred_ctx)
{
    (void)c; (void)m; (void)timeout_ms; (void)pred; (void)pred_ctx;
    return COGO_EUNSUPPORTED;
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
    pthread_mutex_lock(&ci->mu);
    swait *w = ci->q.head;
    if (w) {
        ci->q.head = w->next;
        if (!ci->q.head) {
            ci->q.tail = NULL;
        }
        ci->nwait--;
    } else if (ci->n_os > 0) {
        pthread_cond_signal(&ci->cv_os);
    }
    pthread_mutex_unlock(&ci->mu);
    if (w) {
        cogo_wakeup_now(w->tok);
        return 1;
    }
    return 0;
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
    pthread_mutex_lock(&ci->mu);
    int n_coros;
    swait *list = cond_take_all_locked(ci, &n_coros);
    if (ci->n_os > 0) {
        pthread_cond_broadcast(&ci->cv_os);
    }
    pthread_mutex_unlock(&ci->mu);
    while (list) {
        swait *next = list->next;
        cogo_wakeup_now(list->tok);
        list = next;
    }
    return n_coros;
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
    pthread_mutex_lock(&ci->mu);
    int n = ci->nwait;
    pthread_mutex_unlock(&ci->mu);
    return n;
}

cogo_result cogo_cond_init(cogo_cond *c)
{
    if (!c) {
        return COGO_EINVAL;
    }
    cond_impl *old = slot_ptr(c->_cogo_storage);
    if (old) {
        pthread_mutex_lock(&old->mu);
        int bad = old->q.head != NULL || old->n_os > 0;
        pthread_mutex_unlock(&old->mu);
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
    pthread_mutex_lock(&ci->mu);
    int busy = ci->q.head != NULL || ci->n_os > 0;
    pthread_mutex_unlock(&ci->mu);
    if (busy) {
        return COGO_EBADSTATE;
    }
    pthread_mutex_destroy(&ci->mu);
    pthread_cond_destroy(&ci->cv_os);
    free(ci);
    atomic_store((_Atomic uint64_t *)c->_cogo_storage, 0);
    return COGO_OK;
}

/* ------------------------------------------------------------------ */
/* waitgroup                                                           */
/* ------------------------------------------------------------------ */

typedef struct wg_impl {
    pthread_mutex_t mu;
    pthread_cond_t  cv_os;
    swait_list      q;
    int             count;
} wg_impl;

static void wg_build(void *p)
{
    wg_impl *w = p;
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv_os, NULL);
}

static wg_impl *wg_of(cogo_waitgroup *wg)
{
    return slot_lazy_init(wg->_cogo_storage, sizeof(wg_impl), wg_build);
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
    pthread_mutex_lock(&w->mu);
    if (w->count + delta < 0) {        /* validate BEFORE mutating       */
        pthread_mutex_unlock(&w->mu);
        return COGO_EINVAL;
    }
    w->count += delta;
    swait *list = NULL;
    int wake_os = 0;
    if (w->count == 0) {
        list = w->q.head;
        w->q.head = w->q.tail = NULL;
        wake_os = 1;
    }
    pthread_mutex_unlock(&w->mu);
    if (wake_os) {
        pthread_cond_broadcast(&w->cv_os);
    }
    while (list) {
        swait *next = list->next;
        cogo_wakeup_now(list->tok);
        list = next;
    }
    return COGO_OK;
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
    pthread_mutex_lock(&w->mu);
    int c = w->count;
    pthread_mutex_unlock(&w->mu);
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
        pthread_mutex_lock(&w->mu);
        while (w->count != 0) {
            pthread_cond_wait(&w->cv_os, &w->mu);
        }
        pthread_mutex_unlock(&w->mu);
        return COGO_OK;
    }

    swait node;
    for (;;) {
        cogo_suspend_token tok = cogo_self_token();
        pthread_mutex_lock(&w->mu);
        if (w->count == 0) {
            pthread_mutex_unlock(&w->mu);
            return COGO_OK;
        }
        node.tok = tok;
        node.granted = 0;
        swait_push(&w->q, &node);
        pthread_mutex_unlock(&w->mu);

        cogo_suspend();

        pthread_mutex_lock(&w->mu);
        swait_unlink(&w->q, &node);
        int count = w->count;
        pthread_mutex_unlock(&w->mu);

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
    (void)wg; (void)timeout_ms;
    return COGO_EUNSUPPORTED;          /* timer module pending */
}

/* wg Go(): trampoline ensures done() on every exit path of the task. */
typedef struct wg_task {
    cogo_task_fn    fn;
    void           *ctx;
    cogo_waitgroup *wg;
} wg_task;

static cogo_result wg_trampoline(void *p)
{
    wg_task *t = p;
    cogo_result r = t->fn(t->ctx);
    cogo_waitgroup_done(t->wg);
    free(t);
    return r;
}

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
    wg_task *t = calloc(1, sizeof(*t));
    if (!t) {
        cogo_waitgroup_done(wg);       /* rollback before returning      */
        return COGO_ENOMEM;
    }
    t->fn = fn;
    t->ctx = ctx;
    t->wg = wg;
    if (opts) {
        cogo_go_with(opts, wg_trampoline, t);
    } else {
        cogo_go(wg_trampoline, t);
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
        pthread_mutex_lock(&old->mu);
        int bad = old->q.head != NULL;
        pthread_mutex_unlock(&old->mu);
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
    pthread_mutex_lock(&w->mu);
    int busy = w->q.head != NULL;
    pthread_mutex_unlock(&w->mu);
    if (busy) {
        return COGO_EBADSTATE;
    }
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv_os);
    free(w);
    atomic_store((_Atomic uint64_t *)wg->_cogo_storage, 0);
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

static pthread_cond_t g_once_os_cv = PTHREAD_COND_INITIALIZER;

static void once_waiter_push(once_wait *w)
{
    w->next = g_once_waits;
    g_once_waits = w;
}

typedef struct once_runner {
    cogo_once *once;
    uint64_t   runner_task;              /* 0 = an OS thread is running it */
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

static uint64_t once_find_runner(cogo_once *o)
{
    for (once_runner *r = g_once_runners; r; r = r->next) {
        if (r->once == o) {
            return r->runner_task;
        }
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
    whoami me = whoami_now();          /* snapshot once, outside g_lock  */

    for (;;) {
        int st = once_state(o);
        if (st & ONCE_DONE) {
            return COGO_OK;
        }
        if (st & ONCE_BUSY) {
            uint64_t runner;
            cogo_suspend_token wt = cogo_self_token(); /* take OUTSIDE g_lock:
                                                          self_token locks it */
            pthread_mutex_lock(&cogo_g_lock);
            runner = once_find_runner(o);
            if (me.coro && runner != 0 && runner == me.task_id) {
                pthread_mutex_unlock(&cogo_g_lock);
                return COGO_EINTERNAL; /* init re-entered this once       */
            }
            if (!me.coro) {
                /* OS thread: block on the global condvar. */
                while (!(once_state(o) & ONCE_DONE)) {
                    pthread_cond_wait(&g_once_os_cv, &cogo_g_lock);
                }
                pthread_mutex_unlock(&cogo_g_lock);
                return COGO_OK;
            }
            /* coroutine waiter: publish, then suspend */
            once_wait w = { wt, o, NULL };
            once_waiter_push(&w);
            pthread_mutex_unlock(&cogo_g_lock);

            cogo_suspend();

            /* Resumed: always self-unlink (the runner may have taken us,
             * or this resume may be a cancel-requeue). */
            pthread_mutex_lock(&cogo_g_lock);
            once_wait **pp = &g_once_waits;
            while (*pp && *pp != &w) {
                pp = &(*pp)->next;
            }
            if (*pp) {
                *pp = w.next;
            }
            pthread_mutex_unlock(&cogo_g_lock);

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
            once_runner r = { o, me.coro ? me.task_id : 0, g_once_runners };
            pthread_mutex_lock(&cogo_g_lock);
            g_once_runners = &r;
            pthread_mutex_unlock(&cogo_g_lock);

            cogo_result rres = init(init_ctx);   /* may suspend: no g_lock */

            pthread_mutex_lock(&cogo_g_lock);
            once_runner **rp = &g_once_runners;
            while (*rp && *rp != &r) {
                rp = &(*rp)->next;
            }
            if (*rp) {
                *rp = r.next;
            }
            once_wait *wake = once_take_waiters(o);
            pthread_mutex_unlock(&cogo_g_lock);

            atomic_store(s, (rres == COGO_OK) ? ONCE_DONE : 0u);
            /* failed init resets to 0 so another caller may retry */
            pthread_cond_broadcast(&g_once_os_cv);
            while (wake) {
                once_wait *next = wake->next;
                cogo_wakeup_now(wake->tok);
                wake = next;
            }
            return rres;
        }
        /* lost the race: loop and re-check */
    }
}
