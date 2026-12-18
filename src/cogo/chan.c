/* cogo/chan.c - channels: rendezvous (capacity 0) and buffered (capacity N).
 *
 * The two shapes are genuinely different machines (see sync.h), but they
 * share one wait-node protocol: waiting callers park a node on their OWN
 * stack (cogo sync invariant 1 - the resumed waiter always unlinks itself,
 * tolerant of an earlier unlink by a matcher or by close), and the node
 * EMBEDS element storage so a matcher can move bytes between two parked
 * nodes under the channel lock (both parties are parked, so the copy is
 * private to the lock).
 *
 * Rendezvous (capacity 0):
 *   push finds a parked popper  -> copy pusher bytes into the popper node,
 *   mark it granted, requeue it. Bytes never touch a buffer; the channel
 *   is a meeting point (libgo capacity-0 behaviour).
 *   pop finds a parked pusher   -> copy the pusher node's bytes to out.
 *
 * Buffered (capacity N):
 *   A ring FIFO. The ring is authoritative for ORDER; parked waiters are
 *   handed elements so FIFO order is preserved exactly:
 *     push into ring  -> hand the OLDEST buffered element to the oldest
 *                        parked popper (queued before this element
 *                        existed). Net count unchanged.
 *     pop from ring   -> pull the OLDEST parked pusher's element into the
 *                        freed slot. Net count unchanged.
 *   A granted parked pusher's bytes are already in the ring (a popper
 *   moved them); a granted parked popper's bytes are in its own node.
 *
 * Wakeup discipline: matching/close requeue waiters with the internal
 * cogo_wakeup_now() (guaranteed delivery - a grant must not be lost in
 * the pre-suspend window), never the public one-shot cogo_wakeup().
 * Resume calls happen with the channel lock RELEASED - same discipline
 * as sync.c handoff: never call into the scheduler under an impl lock.
 * OS-thread waiters sleep on the channel's pthread condvar, are woken by
 * broadcast, and re-check their node's flags on wake.
 *
 * Cancellation: cogo_task_canceled() is checked only on paths that did
 * NOT complete. A granted push means the bytes were delivered (rendezvous:
 * consumed by the popper; buffered: resident in the ring) - reported
 * COGO_OK even if the task is dying, because the element is channel state
 * now, not the caller's. Same for a granted pop: bytes are in the
 * caller's buffer. closed_wake always means "not performed, your element
 * never left you" and returns COGO_ECLOSED.
 */

#include "cogo/sync.h"
#include "internal.h"

#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "os.h"
#include "cogo/trace.h"

/* One wait node, stack-allocated by the waiter. Element storage is
 * always COGO_CHAN_MAX_ELEM bytes: the node is ~300 bytes, cheap even on
 * the 1 MB coroutine stacks, and elem_size stays out of the type. */
typedef struct chan_wait {
    cogo_suspend_token tok;        /* CW_CORO only                           */
    struct chan_wait *next;
    int               kind;        /* CW_CORO (suspend/wakeup) or CW_OS      */
    int               granted;     /* element transferred; op completed      */
    int               closed_wake; /* woken by close; op NOT performed       */
    uint8_t           elem[COGO_CHAN_MAX_ELEM];
} chan_wait;

enum { CW_CORO = 1, CW_OS = 2 };

struct cogo_chan {
    char                name[24];
    int                 has_name;
    size_t              elem_size;
    size_t              capacity;      /* 0 = rendezvous                   */
    cogo_chan_ownership own;
    cogo_elem_destroy   elem_destroy;
    void               *destroy_ctx;
    int                 closed;

    /* Buffered ring; lives at the tail of the same allocation. */
    uint8_t            *ring;          /* NULL for rendezvous              */
    size_t              head;          /* next pop index (element units)   */
    size_t              count;         /* elements buffered now            */

    /* Parked waiters, FIFO. Elements are embedded in the nodes. */
    chan_wait          *pushq, *pushq_tail;
    chan_wait          *popq,  *popq_tail;

    /* OS-thread blocking path. */
    cogo_os_mu     mu;
    cogo_os_cv      cv_os;

    /* Lifetime reference count. Owner holds 1; every public operation holds
     * one until it stops touching the channel. destroy() drops the owner
     * ref, so a waiter woken by close() can still unlink/unlock before the
     * last user frees the object. */
    atomic_size_t   refs;
};

/* Take/release a channel lifetime reference. */
static inline void chan_ref(cogo_chan *ch)
{
    atomic_fetch_add_explicit(&ch->refs, 1, memory_order_relaxed);
}

static void chan_unref(cogo_chan *ch)
{
    size_t prev = atomic_fetch_sub_explicit(&ch->refs, 1, memory_order_acq_rel);
    if (prev == 1) {
        cogo_os_mu_destroy(&ch->mu);
        cogo_os_cv_destroy(&ch->cv_os);
        free(ch);
    } else if (prev == 0) {
        /* refs >= 1 for every live object: 0 here means a use-after-free /
         * double destroy. Crash loudly (the documented diagnosis) instead
         * of silently underflowing to SIZE_MAX and returning OK. */
        abort();
    }
}

/* FIFO list helpers (ch->mu held; nodes live on the WAITER's stack). */

/* Append at the tail. */
static void cw_push(chan_wait **head, chan_wait **tail, chan_wait *w)
{
    w->next = NULL;
    if (*tail) {
        (*tail)->next = w;
    } else {
        *head = w;
    }
    *tail = w;
}

/* Take from the head; NULL when the queue is empty. */
static chan_wait *cw_pop(chan_wait **head, chan_wait **tail)
{
    chan_wait *w = *head;
    if (w) {
        *head = w->next;
        if (!*head) {
            *tail = NULL;
        }
        w->next = NULL;
    }
    return w;
}

/* Returns 1 if the node was still queued. */
static int cw_unlink(chan_wait **head, chan_wait **tail, chan_wait *w)
{
    chan_wait *prev = NULL, *cur = *head;
    while (cur && cur != w) {
        prev = cur;
        cur = cur->next;
    }
    if (!cur) {
        return 0;
    }
    if (prev) {
        prev->next = w->next;
    } else {
        *head = w->next;
    }
    if (*tail == w) {
        *tail = prev;
    }
    w->next = NULL;
    return 1;
}

/* Resume information, extracted UNDER the channel lock as plain values.
 * The wait node lives on the waiter's stack - after we release the lock
 * that thread may wake (spuriously), unlink itself, return, and reuse
 * the stack, so touching the node outside the lock is a UAF race
 * (TSan-verified). We therefore never dereference a node after unlock:
 * kind + a token copy is all chan_resume needs. */
typedef struct chan_resume_ref {
    int               is_coro;
    cogo_suspend_token tok;          /* valid iff is_coro */
} chan_resume_ref;

/* Requeue a matched/closed waiter from extracted ref values. Call with
 * the channel lock RELEASED (same discipline as sync.c handoff: never
 * call into the scheduler under an impl lock). */
static void chan_resume(cogo_chan *ch, const chan_resume_ref *r)
{
    if (r->is_coro) {
        cogo_wakeup_now(r->tok);
    } else {
        cogo_os_cv_bcast(&ch->cv_os);
    }
}

/* Extract resume info from a node WHILE HOLDING the lock. */
static inline chan_resume_ref ref_of(const chan_wait *w)
{
    chan_resume_ref r;
    r.is_coro = (w->kind == CW_CORO);
    if (r.is_coro) {
        r.tok = w->tok;
    } else {
        memset(&r.tok, 0, sizeof(r.tok));
    }
    return r;
}

/* Ring slots (element units). */
/* Slot of the NEXT push (head + count), element units. */
static inline uint8_t *ring_push_slot(cogo_chan *ch)
{
    return ch->ring + ((ch->head + ch->count) % ch->capacity) * ch->elem_size;
}

/* Slot of the oldest element (the next pop takes this one). */
static inline uint8_t *ring_head_slot(cogo_chan *ch)
{
    return ch->ring + ch->head * ch->elem_size;
}

/* After a pop: advance head, drop count. */
static inline void ring_advance(cogo_chan *ch)
{
    ch->head = (ch->head + 1) % ch->capacity;
    ch->count--;
}

/* ------------------------------------------------------------------ */
/* create / close / destroy                                            */
/* ------------------------------------------------------------------ */

COGO_EXPORT cogo_chan *cogo_chan_create(const char *name, size_t elem_size,
                                        size_t capacity,
                                        cogo_chan_ownership own,
                                        cogo_elem_destroy elem_destroy,
                                        void *destroy_ctx)
{
    if (!elem_size || elem_size > COGO_CHAN_MAX_ELEM) {
        cogo_set_last_error("chan: elem_size must be 1..COGO_CHAN_MAX_ELEM");
        return NULL;
    }
    if (own == COGO_OWN_SHARE && !elem_destroy) {
        cogo_set_last_error("chan: OWN_SHARE requires elem_destroy");
        return NULL;
    }
    if (capacity > (SIZE_MAX - sizeof(cogo_chan)) / elem_size) {
        cogo_set_last_error("chan: capacity * elem_size overflow");
        return NULL;
    }
    cogo_chan *ch = calloc(1, sizeof(*ch) + capacity * elem_size);
    if (!ch) {
        cogo_set_last_error("chan: out of memory");
        return NULL;
    }
    if (name) {
        strncpy(ch->name, name, sizeof(ch->name) - 1);
        ch->has_name = 1;
    }
    ch->elem_size    = elem_size;
    ch->capacity     = capacity;
    ch->own          = own;
    ch->elem_destroy = elem_destroy;
    ch->destroy_ctx  = destroy_ctx;
    ch->ring         = capacity ? (uint8_t *)(ch + 1) : NULL;
    atomic_init(&ch->refs, 1);
    cogo_os_mu_init(&ch->mu);
    cogo_os_cv_init(&ch->cv_os);
    return ch;
}

COGO_EXPORT cogo_result cogo_chan_close(cogo_chan *ch)
{
    if (!ch) {
        return COGO_EINVAL;
    }
    chan_ref(ch);
    /* Coro waiters to requeue after unlock; collected UNDER the lock
     * (nodes must not be touched after we release it). */
    chan_resume_ref *refs = NULL;
    size_t nrefs = 0, cap_refs = 0;

    cogo_os_mu_lock(&ch->mu);
    if (ch->closed) {
        cogo_os_mu_unlock(&ch->mu);
        chan_unref(ch);
        return COGO_OK;                      /* idempotent                */
    }
    ch->closed = 1;

    /* Parked pushers: push never completed - element stays theirs. */
    chan_wait *w;
    while ((w = cw_pop(&ch->pushq, &ch->pushq_tail)) != NULL) {
        w->closed_wake = 1;
        if (nrefs == cap_refs) {
            size_t nc = cap_refs ? cap_refs * 2 : 8;
            chan_resume_ref *nr = realloc(refs, nc * sizeof(*nr));
            if (nr) {
                refs = nr;
                cap_refs = nc;
            }
        }
        if (nrefs < cap_refs) {
            refs[nrefs++] = ref_of(w);
        } else {
            /* realloc failed (essentially never): requeue under the lock.
             * ch->mu -> g_lock is a safe one-way order (the scheduler
             * never takes ch->mu while holding g_lock). */
            chan_resume_ref r = ref_of(w);
            if (r.is_coro) {
                cogo_wakeup_now(r.tok);
            }
        }
    }
    /* Parked poppers: nothing will arrive. */
    while ((w = cw_pop(&ch->popq, &ch->popq_tail)) != NULL) {
        w->closed_wake = 1;
        if (nrefs == cap_refs) {
            size_t nc = cap_refs ? cap_refs * 2 : 8;
            chan_resume_ref *nr = realloc(refs, nc * sizeof(*nr));
            if (nr) {
                refs = nr;
                cap_refs = nc;
            }
        }
        if (nrefs < cap_refs) {
            refs[nrefs++] = ref_of(w);
        } else {
            chan_resume_ref r = ref_of(w);
            if (r.is_coro) {
                cogo_wakeup_now(r.tok);
            }
        }
    }

    /* Buffered leftovers: destroyed iff the channel owns them.
     * Contract note (unit_chan locks this): close discards buffered data
     * immediately - unlike Go's drain-on-close semantics. */
    if (ch->count) {
        COGO_TP(TP_CHAN_CLOSE_DRAIN);
        if ((ch->own == COGO_OWN_TAKE || ch->own == COGO_OWN_SHARE)
            && ch->elem_destroy) {
            for (size_t i = 0; i < ch->count; i++) {
                ch->elem_destroy(ch->ring + ((ch->head + i) % ch->capacity)
                                        * ch->elem_size, ch->destroy_ctx);
            }
        }
    }
    ch->count = 0;

    cogo_os_mu_unlock(&ch->mu);
    for (size_t i = 0; i < nrefs; i++) {
        if (refs[i].is_coro) {
            cogo_wakeup_now(refs[i].tok);
        }
    }
    free(refs);
    cogo_os_cv_bcast(&ch->cv_os);      /* one broadcast wakes all OS*/
    chan_unref(ch);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_chan_destroy(cogo_chan *ch)
{
    if (!ch) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&ch->mu);
    int open = !ch->closed;
    cogo_os_mu_unlock(&ch->mu);
    if (open) {
        /* A waiter could be parked right now; refuse so that no
         * coroutine ever waits on a channel that stops existing. */
        return COGO_EBADSTATE;
    }
    chan_unref(ch);                    /* last waiter may free           */
    return COGO_OK;
}

/* ------------------------------------------------------------------ */
/* push                                                                */
/* ------------------------------------------------------------------ */

/* Fast path shared by push / try_push. CALLER HOLDS ch->mu.
 * Returns PF_DONE (*res valid; if a waiter was requeued, *ref holds its
 * extracted resume info - requeue it via chan_resume after unlock)
 * or PF_WAIT (caller parks / returns EAGAIN). ref->is_coro == -1 means
 * "no waiter was requeued". */
enum { PF_WAIT = 0, PF_DONE = 1 };

/* Single-message fast path: only one consumer/generation active, only
 * takes the lock to requeue a waiter (fills *ref with PF_WAIT/PF_DONE).
 * Returns 1 when fully done, 0 when the caller must take the slow path. */
static int chan_push_fast(cogo_chan *ch, const void *elem, cogo_result *res,
                          chan_resume_ref *ref)
{
    ref->is_coro = -1;
    if (ch->closed) {
        *res = COGO_ECLOSED;                 /* element stays the caller's*/
        return PF_DONE;
    }
    if (ch->capacity == 0) {
        /* Rendezvous: complete only with a parked popper. */
        chan_wait *pw = cw_pop(&ch->popq, &ch->popq_tail);
        if (!pw) {
            *res = COGO_EAGAIN;
            return PF_WAIT;
        }
        memcpy(pw->elem, elem, ch->elem_size);
        pw->granted = 1;
        *ref = ref_of(pw);
        *res = COGO_OK;
        return PF_DONE;
    }
    if (ch->count < ch->capacity) {
        COGO_TP(TP_CHAN_PUSH_RING);
        memcpy(ring_push_slot(ch), elem, ch->elem_size);
        ch->count++;
        /* Hand the oldest buffered element to the oldest parked popper
         * (queued before this element existed) - FIFO preserved. */
        chan_wait *pw = cw_pop(&ch->popq, &ch->popq_tail);
        if (pw) {
            memcpy(pw->elem, ring_head_slot(ch), ch->elem_size);
            pw->granted = 1;
            ring_advance(ch);
            *ref = ref_of(pw);
        }
        *res = COGO_OK;
        return PF_DONE;
    }
    *res = COGO_EAGAIN;                      /* full; caller parks/EAGAIN */
    return PF_WAIT;
}

/* Coroutine slow path: park with an embedded copy of the element.
 * A matcher (popper) moves those bytes under the channel lock.
 * The loop re-runs the fast path IN THE SAME LOCK SECTION as the
 * enqueue: unlocking between "fast path said wait" and "node queued"
 * would let a popper arrive, find no pusher, and park too - both sides
 * asleep forever. (Same reason chan_push_os re-checks under the lock.) */
static cogo_result chan_push_park(cogo_chan *ch, const void *elem,
                                  cogo_us deadline_us)
{
    /* Deadline wake plumbing (publish-before-suspend, sync invariant 2):
     * the WAKE entry carries our token into the shared heap BEFORE we
     * park, so the deadline can never miss us. COGO_NO_DEADLINE parks
     * bare (blocking push). Classification order on resume: granted >
     * closed > canceled > deadline - a data grant, a close or a cancel
     * beats the clock even when they race the dispatch. */
    cogo_timer_set *dl_ts = NULL;
    cogo_timer_id wake_tid = {0, 0};
    int armed = 0;
    for (;;) {
        /* Re-arm per suspension generation: our token epoch changes on
         * every resume, so an entry armed before a spurious rerun would
         * carry a stale token and fail to wake the next park. */
        if (armed) {
            cogo_timer_cancel(dl_ts, wake_tid);
            armed = 0;
        }
        if (deadline_us != COGO_NO_DEADLINE) {
            if (cogo_now_us() >= deadline_us) {
                return COGO_ETIMEDOUT;
            }
            wake_tid = cogo_timer_arm_wake(deadline_us);
            if (wake_tid.id == 0) {
                return COGO_ERROR;
            }
            armed = 1;
            dl_ts = cogo_default_timer();
        }
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&ch->mu);

        chan_wait w;
        w.tok = tok;
        w.kind = CW_CORO;
        w.granted = 0;
        w.closed_wake = 0;
        memcpy(w.elem, elem, ch->elem_size);

        cogo_result res;
        chan_resume_ref ref;
        int r = chan_push_fast(ch, elem, &res, &ref);
        if (r == PF_WAIT) {
            cw_push(&ch->pushq, &ch->pushq_tail, &w);
        }
        cogo_os_mu_unlock(&ch->mu);
        if (ref.is_coro >= 0) {
            chan_resume(ch, &ref);
        }
        if (r == PF_DONE) {
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return res;
        }

        cogo_suspend();                      /* publish-before-suspend    */

        /* Resumed: unlink ourselves (matcher/close may already have). */
        cogo_os_mu_lock(&ch->mu);
        cw_unlink(&ch->pushq, &ch->pushq_tail, &w);
        int granted = w.granted;
        int closedw = w.closed_wake;
        cogo_os_mu_unlock(&ch->mu);

        if (granted) {
            /* Bytes were moved by the matcher (into its out buffer / the
             * ring); the push completed regardless of cancellation. */
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return COGO_OK;
        }
        if (closedw) {
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return COGO_ECLOSED;
        }
        if (cogo_task_canceled()) {
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return COGO_ECANCELED;
        }
        /* Spurious wake (cancel-requeue race): rerun the whole race. */
    }
}

/* OS-thread slow path: re-check fast path under the lock (state may have
 * moved since the caller unlocked), then wait on the condvar. */
static cogo_result chan_push_os(cogo_chan *ch, const void *elem)
{
    chan_wait w;
    memset(&w.tok, 0, sizeof(w.tok));
    w.kind = CW_OS;
    w.granted = 0;
    w.closed_wake = 0;
    memcpy(w.elem, elem, ch->elem_size);

    cogo_os_mu_lock(&ch->mu);
    cogo_result res;
    chan_resume_ref ref;
    int r = chan_push_fast(ch, elem, &res, &ref);
    if (r == PF_WAIT) {
        cw_push(&ch->pushq, &ch->pushq_tail, &w);
        while (!w.granted && !w.closed_wake) {
            cogo_os_cv_wait(&ch->cv_os, &ch->mu);
        }
        cw_unlink(&ch->pushq, &ch->pushq_tail, &w);
    }
    cogo_os_mu_unlock(&ch->mu);
    if (r == PF_DONE && ref.is_coro >= 0) {
        chan_resume(ch, &ref);
        return res;
    }
    if (r == PF_DONE) {
        return res;
    }
    return w.granted ? COGO_OK : COGO_ECLOSED;
}

COGO_EXPORT cogo_result cogo_chan_push(cogo_chan *ch, const void *elem)
{
    chan_ref(ch);
    int is_coro = cogo_in_coroutine();
    cogo_result res;
    chan_resume_ref ref;

    cogo_os_mu_lock(&ch->mu);
    int r = chan_push_fast(ch, elem, &res, &ref);
    cogo_os_mu_unlock(&ch->mu);
    if (ref.is_coro >= 0) {
        chan_resume(ch, &ref);
    }
    cogo_result out;
    if (r == PF_DONE) {
        out = res;
    } else if (is_coro) {
        COGO_TP(TP_CHAN_PUSH_PARK);
        out = chan_push_park(ch, elem, COGO_NO_DEADLINE);
    } else {
        COGO_TP(TP_CHAN_PUSH_OS);
        out = chan_push_os(ch, elem);
    }
    chan_unref(ch);
    return out;
}

COGO_EXPORT cogo_result cogo_chan_try_push(cogo_chan *ch, const void *elem)
{
    chan_ref(ch);
    cogo_result res;
    chan_resume_ref ref;

    cogo_os_mu_lock(&ch->mu);
    int r = chan_push_fast(ch, elem, &res, &ref);
    cogo_os_mu_unlock(&ch->mu);
    if (ref.is_coro >= 0) {
        chan_resume(ch, &ref);
    }
    cogo_result out = (r == PF_DONE) ? res : COGO_EAGAIN;
    chan_unref(ch);
    return out;                      /* never park in try path    */
}

/* Deadline waits are COROUTINE-ONLY in v1: a raw OS-thread caller gets
 * COGO_EUNSUPPORTED (POSIX cogo_os_cv_wait_for drops the timeout; a real
 * cv timedwait is the v2 shape). Coroutine callers get the full deadline
 * classification: COGO_OK / COGO_ETIMEDOUT / COGO_ECLOSED / ECANCELED. */
COGO_EXPORT cogo_result cogo_chan_push_until(cogo_chan *ch, const void *elem,
                                             cogo_us deadline_us)
{
    if (deadline_us == COGO_NO_DEADLINE) {
        return cogo_chan_push(ch, elem);
    }
    if (!cogo_in_coroutine()) {
        return COGO_EUNSUPPORTED;
    }
    chan_ref(ch);
    cogo_result res;
    chan_resume_ref ref;

    cogo_os_mu_lock(&ch->mu);
    int r = chan_push_fast(ch, elem, &res, &ref);
    cogo_os_mu_unlock(&ch->mu);
    if (ref.is_coro >= 0) {
        chan_resume(ch, &ref);
    }
    if (r == PF_DONE) {
        chan_unref(ch);
        return res;
    }
    COGO_TP(TP_CHAN_PUSH_PARK);
    cogo_result out = chan_push_park(ch, elem, deadline_us);
    chan_unref(ch);
    return out;
}

COGO_EXPORT cogo_result cogo_chan_push_for(cogo_chan *ch, const void *elem,
                                           cogo_us duration_us)
{
    if (duration_us == COGO_NO_DEADLINE) {
        return cogo_chan_push(ch, elem);
    }
    cogo_us now = cogo_now_us();
    cogo_us at = cogo_deadline_add_us(now, duration_us);
    return cogo_chan_push_until(ch, elem, at);
}

/* ------------------------------------------------------------------ */
/* pop                                                                 */
/* ------------------------------------------------------------------ */

/* Fast path shared by pop / try_pop. CALLER HOLDS ch->mu.
 * Same ref contract as chan_push_fast. */
static int chan_pop_fast(cogo_chan *ch, void *out, cogo_result *res,
                         chan_resume_ref *ref)
{
    ref->is_coro = -1;
    if (ch->capacity == 0) {
        /* Rendezvous: complete only with a parked pusher, and only while
         * open (close wakes pushers with closed_wake; never match them). */
        if (!ch->closed) {
            chan_wait *pw = cw_pop(&ch->pushq, &ch->pushq_tail);
            if (pw) {
                memcpy(out, pw->elem, ch->elem_size);
                pw->granted = 1;
                *ref = ref_of(pw);
                *res = COGO_OK;
                return PF_DONE;
            }
        }
        *res = ch->closed ? COGO_ECLOSED : COGO_EAGAIN;
        return ch->closed ? PF_DONE : PF_WAIT;
    }
    if (ch->count > 0) {
        COGO_TP(TP_CHAN_POP_RING);
        memcpy(out, ring_head_slot(ch), ch->elem_size);
        ring_advance(ch);
        /* Pull the oldest parked pusher's element into the freed slot. */
        chan_wait *pw = cw_pop(&ch->pushq, &ch->pushq_tail);
        if (pw) {
            memcpy(ring_push_slot(ch), pw->elem, ch->elem_size);
            ch->count++;
            pw->granted = 1;
            *ref = ref_of(pw);
        }
        *res = COGO_OK;
        return PF_DONE;
    }
    *res = ch->closed ? COGO_ECLOSED : COGO_EAGAIN;
    return ch->closed ? PF_DONE : PF_WAIT;
}

/* Coroutine park path for pop (deadline variant of the plain pop): arm the
 * deadline wake before the first park; priority on resume = granted >
 * closed > canceled > deadline. */
static cogo_result chan_pop_park(cogo_chan *ch, void *out,
                                 cogo_us deadline_us)
{
    /* Deadline plumbing mirrors chan_push_park: arm the WAKE before the
     * first park, granted > closed > canceled > deadline on resume,
     * spurious reruns keep it armed and re-check the clock at the top. */
    cogo_timer_set *dl_ts = NULL;
    cogo_timer_id wake_tid = {0, 0};
    int armed = 0;
    for (;;) {
        /* Re-arm per suspension generation (see chan_push_park): the
         * parked token's epoch changes after every spurious resume. */
        if (armed) {
            cogo_timer_cancel(dl_ts, wake_tid);
            armed = 0;
        }
        if (deadline_us != COGO_NO_DEADLINE) {
            if (cogo_now_us() >= deadline_us) {
                return COGO_ETIMEDOUT;
            }
            wake_tid = cogo_timer_arm_wake(deadline_us);
            if (wake_tid.id == 0) {
                return COGO_ERROR;
            }
            armed = 1;
            dl_ts = cogo_default_timer();
        }
        cogo_suspend_token tok = cogo_self_token();
        cogo_os_mu_lock(&ch->mu);

        chan_wait w;
        w.tok = tok;
        w.kind = CW_CORO;
        w.granted = 0;
        w.closed_wake = 0;

        /* Fast path + enqueue in the SAME lock section (see
         * chan_push_park): prevents the both-park-forever race.
         * Fast-path data goes straight to the caller's buffer; the node's
         * embedded elem is only for bytes matched while we are parked. */
        cogo_result res;
        chan_resume_ref ref;
        int r = chan_pop_fast(ch, out, &res, &ref);
        if (r == PF_WAIT) {
            cw_push(&ch->popq, &ch->popq_tail, &w);
        }
        cogo_os_mu_unlock(&ch->mu);
        if (ref.is_coro >= 0) {
            chan_resume(ch, &ref);
        }
        if (r == PF_DONE) {
            if (w.granted) {
                memcpy(out, w.elem, ch->elem_size);
            }
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return res;
        }

        cogo_suspend();

        cogo_os_mu_lock(&ch->mu);
        cw_unlink(&ch->popq, &ch->popq_tail, &w);
        int granted = w.granted;
        int closedw = w.closed_wake;
        cogo_os_mu_unlock(&ch->mu);

        if (granted) {
            /* The pusher copied its bytes into our node while we were
             * parked (both sides under the channel lock). */
            memcpy(out, w.elem, ch->elem_size);
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return COGO_OK;
        }
        if (closedw) {
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return COGO_ECLOSED;
        }
        if (cogo_task_canceled()) {
            if (armed) {
                cogo_timer_cancel(dl_ts, wake_tid);
            }
            return COGO_ECANCELED;
        }
    }
}

/* OS-thread blocking path for pop: enqueue a CW_OS node, cv_wait until
 * granted or closed_wake. Must NOT be called from a coroutine. */
static cogo_result chan_pop_os(cogo_chan *ch, void *out)
{
    chan_wait w;
    memset(&w.tok, 0, sizeof(w.tok));
    w.kind = CW_OS;
    w.granted = 0;
    w.closed_wake = 0;

    cogo_os_mu_lock(&ch->mu);
    cogo_result res;
    chan_resume_ref ref;
    int r = chan_pop_fast(ch, out, &res, &ref);
    if (r == PF_WAIT) {
        cw_push(&ch->popq, &ch->popq_tail, &w);
        while (!w.granted && !w.closed_wake) {
            cogo_os_cv_wait(&ch->cv_os, &ch->mu);
        }
        cw_unlink(&ch->popq, &ch->popq_tail, &w);
    }
    cogo_os_mu_unlock(&ch->mu);
    if (ref.is_coro >= 0) {
        chan_resume(ch, &ref);
    }
    if (r == PF_DONE) {
        return res;                          /* out filled by fast path   */
    }
    if (w.granted) {
        /* Matcher copied the bytes into our node while parked. */
        memcpy(out, w.elem, ch->elem_size);
        return COGO_OK;
    }
    return COGO_ECLOSED;
}

COGO_EXPORT cogo_result cogo_chan_pop(cogo_chan *ch, void *out)
{
    chan_ref(ch);
    int is_coro = cogo_in_coroutine();
    cogo_result res;
    chan_resume_ref ref;

    cogo_os_mu_lock(&ch->mu);
    int r = chan_pop_fast(ch, out, &res, &ref);
    cogo_os_mu_unlock(&ch->mu);
    if (ref.is_coro >= 0) {
        chan_resume(ch, &ref);
    }
    cogo_result rr;
    if (r == PF_DONE) {
        rr = res;
    } else if (is_coro) {
        COGO_TP(TP_CHAN_POP_FAST_PARK);
        rr = chan_pop_park(ch, out, COGO_NO_DEADLINE);
    } else {
        COGO_TP(TP_CHAN_POP_OS);
        rr = chan_pop_os(ch, out);
    }
    chan_unref(ch);
    return rr;
}

COGO_EXPORT cogo_result cogo_chan_try_pop(cogo_chan *ch, void *out)
{
    chan_ref(ch);
    cogo_result res;
    chan_resume_ref ref;

    cogo_os_mu_lock(&ch->mu);
    int r = chan_pop_fast(ch, out, &res, &ref);
    cogo_os_mu_unlock(&ch->mu);
    if (ref.is_coro >= 0) {
        chan_resume(ch, &ref);
    }
    cogo_result rr = (r == PF_DONE) ? res : COGO_EAGAIN;
    chan_unref(ch);
    return rr;                      /* never park in try path    */
}

COGO_EXPORT cogo_result cogo_chan_pop_until(cogo_chan *ch, void *out,
                                            cogo_us deadline_us)
{
    if (deadline_us == COGO_NO_DEADLINE) {
        return cogo_chan_pop(ch, out);
    }
    if (!cogo_in_coroutine()) {
        return COGO_EUNSUPPORTED;   /* coroutine-only in v1, see push_until */
    }
    chan_ref(ch);
    cogo_result res;
    chan_resume_ref ref;

    cogo_os_mu_lock(&ch->mu);
    int r = chan_pop_fast(ch, out, &res, &ref);
    cogo_os_mu_unlock(&ch->mu);
    if (ref.is_coro >= 0) {
        chan_resume(ch, &ref);
    }
    if (r == PF_DONE) {
        chan_unref(ch);
        return res;
    }
    COGO_TP(TP_CHAN_POP_FAST_PARK);
    cogo_result rr = chan_pop_park(ch, out, deadline_us);
    chan_unref(ch);
    return rr;
}

COGO_EXPORT cogo_result cogo_chan_pop_for(cogo_chan *ch, void *out,
                                          cogo_us duration_us)
{
    if (duration_us == COGO_NO_DEADLINE) {
        return cogo_chan_pop(ch, out);
    }
    cogo_us now = cogo_now_us();
    cogo_us at = cogo_deadline_add_us(now, duration_us);
    return cogo_chan_pop_until(ch, out, at);
}

/* ------------------------------------------------------------------ */
/* drain + diagnostics                                                 */
/* ------------------------------------------------------------------ */

COGO_EXPORT int cogo_chan_drain(cogo_chan *ch, void *out_elems, size_t max,
                                size_t elem_stride)
{
    chan_ref(ch);
    if (ch->capacity == 0) {
        chan_unref(ch);
        return 0;                            /* nothing is ever buffered  */
    }
    if (elem_stride < ch->elem_size) {
        /* Negative on purpose: the return value doubles as a drained
         * count, so a positive errno (2) would be indistinguishable
         * from "drained 2 elements" (sync.h: ">=0 or a negative
         * cogo_result"). */
        chan_unref(ch);
        return -COGO_EINVAL;
    }
    size_t n = 0;
    int woke_os = 0;

    cogo_os_mu_lock(&ch->mu);
    while (n < max && ch->count > 0) {
        memcpy((uint8_t *)out_elems + n * elem_stride, ring_head_slot(ch),
               ch->elem_size);
        ring_advance(ch);
        n++;
    }
    /* Freed slots: hand parked pushers' elements straight into the ring. */
    chan_wait *w;
    while (ch->count < ch->capacity
           && (w = cw_pop(&ch->pushq, &ch->pushq_tail)) != NULL) {
        memcpy(ring_push_slot(ch), w->elem, ch->elem_size);
        ch->count++;
        w->granted = 1;
        /* Requeue under the lock: ch->mu -> g_lock is a safe one-way
         * order (the scheduler never takes ch->mu holding g_lock). */
        chan_resume_ref r = ref_of(w);
        if (r.is_coro) {
            cogo_wakeup_now(r.tok);
        } else {
            woke_os = 1;
        }
    }
    cogo_os_mu_unlock(&ch->mu);
    if (woke_os) {
        cogo_os_cv_bcast(&ch->cv_os);   /* wake OS-thread parked pushers */
    }
    chan_unref(ch);
    return (int)n;
}

COGO_EXPORT size_t cogo_chan_capacity(const cogo_chan *ch)
{
    return ch->capacity;
}

COGO_EXPORT size_t cogo_chan_size(cogo_chan *ch)
{
    chan_ref(ch);
    cogo_os_mu_lock(&ch->mu);
    size_t n = ch->count;
    cogo_os_mu_unlock(&ch->mu);
    chan_unref(ch);
    return n;
}

COGO_EXPORT int cogo_chan_is_closed(cogo_chan *ch)
{
    chan_ref(ch);
    cogo_os_mu_lock(&ch->mu);
    int c = ch->closed;
    cogo_os_mu_unlock(&ch->mu);
    chan_unref(ch);
    return c;
}

COGO_EXPORT const char *cogo_chan_name(const cogo_chan *ch)
{
    return ch->has_name ? ch->name : NULL;
}

/* ------------------------------------------------------------------ */
/* pointer-payload convenience                                         */
/* ------------------------------------------------------------------ */

COGO_EXPORT cogo_result cogo_chan_push_ptr(cogo_chan *ch, void *ptr)
{
    return cogo_chan_push(ch, &ptr);
}

COGO_EXPORT cogo_result cogo_chan_pop_ptr(cogo_chan *ch, void **out)
{
    return cogo_chan_pop(ch, out);
}

COGO_EXPORT cogo_result cogo_chan_try_pop_ptr(cogo_chan *ch, void **out)
{
    return cogo_chan_try_pop(ch, out);
}
