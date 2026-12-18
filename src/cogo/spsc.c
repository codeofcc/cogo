/* cogo/spsc.c - lock-free single-producer/single-consumer ring.
 *
 * The one primitive here that is safe from a signal handler or a foreign
 * OS thread that must never park (the SDL audio callback case that libgo
 * served with a mutex-protected audioringbuffer). Lamport ring: the
 * producer owns `tail`, the consumer owns `head`; each publishes its
 * index with release, the other side reads it with acquire. The element
 * bytes live in inline slots, so a full/empty decision plus one memcpy
 * is the entire fast path - no lock, no allocation.
 *
 * Coroutine convenience: cogo_spsc_read() parks an empty-ring coroutine
 * consumer. Park protocol follows the sync invariants:
 *   - publish-before-suspend (invariant 2): the waiter token is in the
 *     shared slot (behind a CAS) before cogo_suspend(), so the producer's
 *     cogo_spsc_notify() can never miss it;
 *   - value-only outside the "lock" (chan invariant 1): the shared slot
 *     holds a heap copy of the token; the coroutine copies the token to
 *     its own stack BEFORE the CAS and never touches the heap box again
 *     - the notify side frees it, whoever's exchange/CAS wins owns it.
 *   - the parked consumer re-checks the ring after registering (the
 *     classic lost-wakeup window: a notify that lands between "ring
 *     empty" and "registered" would otherwise sleep past fresh data).
 *
 * notify() uses the internal cogo_wakeup_now(): the pre-suspend window
 * (registered but not yet suspended) must not drop the wake - settle()
 * requeues a RUNNING/SUSPENDING target via wake_flag. The public one-shot
 * cogo_wakeup() would lose exactly that race.
 */

#include "cogo/sync.h"

#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#include "internal.h"

/* Heap box handed to the notify side through q->waiter. The owning
 * protocol: the reading coroutine builds the value on its own stack,
 * copies it into the box, publishes the box with a CAS, and from then on
 * never dereferences the box again (it may be exchanged and freed the
 * instant the CAS lands). Ownership of the box transfers atomically with
 * the pointer: whoever's exchange/CAS removes it from q->waiter frees it. */
typedef struct spsc_waiter {
    cogo_suspend_token tok;
} spsc_waiter;

struct cogo_spsc {
    size_t capacity;  /* power of two */
    size_t mask;
    size_t elem_size;

    _Alignas(64) atomic_size_t head; /* consumer-owned: next slot to read  */
    _Alignas(64) atomic_size_t tail; /* producer-owned: next slot to write */

    /* 0 = nobody waiting; else a spsc_waiter* (see ownership above). */
    _Alignas(64) atomic_uintptr_t waiter;

    _Alignas(64) unsigned char slots[]; /* capacity * elem_size */
};

COGO_EXPORT cogo_spsc *cogo_spsc_create(size_t capacity, size_t elem_size)
{
    if (capacity == 0 || elem_size == 0) {
        return NULL;
    }
    /* Round up to a power of two (contract). */
    size_t cap = 1;
    while (cap < capacity) {
        if (cap > SIZE_MAX / 2) {
            return NULL; /* would overflow */
        }
        cap <<= 1;
    }
    if (cap > (SIZE_MAX - sizeof(cogo_spsc)) / elem_size) {
        return NULL;
    }
    cogo_spsc *q = malloc(sizeof(*q) + cap * elem_size);
    if (!q) {
        return NULL;
    }
    q->capacity = cap;
    q->mask = cap - 1;
    q->elem_size = elem_size;
    atomic_init(&q->head, 0);
    atomic_init(&q->tail, 0);
    atomic_init(&q->waiter, 0);
    return q;
}

COGO_EXPORT cogo_result cogo_spsc_destroy(cogo_spsc *q)
{
    if (!q) {
        return COGO_EINVAL;
    }
    /* Caller contract (sync.h): destroy is not synchronized with an active
     * consumer; the caller must ensure no cogo_spsc_read is in flight
     * (including one notified but not yet resumed).  Checking waiter is a
     * cheap diagnostic for an obviously parked reader, not a lifetime
     * barrier. */
    if (atomic_load(&q->waiter) != 0) {
        return COGO_EBADSTATE;
    }
    free(q);
    return COGO_OK;
}

COGO_EXPORT int cogo_spsc_try_write(cogo_spsc *q, const void *elem)
{
    size_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    if (tail - atomic_load_explicit(&q->head, memory_order_acquire) >= q->capacity) {
        return 0; /* full */
    }
    memcpy(&q->slots[(tail & q->mask) * q->elem_size], elem, q->elem_size);
    atomic_store_explicit(&q->tail, tail + 1, memory_order_release);
    return 1;
}

COGO_EXPORT int cogo_spsc_try_read(cogo_spsc *q, void *out)
{
    size_t head = atomic_load_explicit(&q->head, memory_order_relaxed);
    if (head == atomic_load_explicit(&q->tail, memory_order_acquire)) {
        return 0; /* empty */
    }
    memcpy(out, &q->slots[(head & q->mask) * q->elem_size], q->elem_size);
    atomic_store_explicit(&q->head, head + 1, memory_order_release);
    return 1;
}

COGO_EXPORT cogo_result cogo_spsc_read(cogo_spsc *q, void *out)
{
    if (!cogo_in_coroutine()) {
        /* Plain thread: contract says use try_read; degrade to a
         * non-blocking read instead of parking a scheduler-less thread. */
        return cogo_spsc_try_read(q, out) ? COGO_OK : COGO_EAGAIN;
    }

    for (;;) {
        if (cogo_spsc_try_read(q, out)) {
            return COGO_OK;
        }
        if (cogo_task_canceled()) {
            return COGO_ECANCELED;
        }

        /* Ring empty. Register a waiter (publish-before-suspend), then
         * re-check: a notify that fired before the registration must not
         * leave us sleeping past data that is already in the ring. */
        spsc_waiter box;
        spsc_waiter *heap = malloc(sizeof(*heap));
        if (!heap) {
            return COGO_EAGAIN; /* cannot park safely; caller retries */
        }
        box.tok = cogo_self_token();
        *heap = box; /* the only write to the heap box; from the CAS on,
                      * this coroutine never touches it again. */

        uintptr_t expect = 0;
        if (!atomic_compare_exchange_strong(&q->waiter, &expect, (uintptr_t)heap)) {
            /* Another waiter registered first - SPSC should not see this,
             * but stay safe: do not park two coroutines on one slot. */
            free(heap);
            return COGO_EAGAIN;
        }

        if (cogo_spsc_try_read(q, out)) {
            /* Data arrived between the empty check and the registration.
             * Un-register; we own the box iff we win the CAS back. */
            uintptr_t cur = (uintptr_t)heap;
            if (atomic_compare_exchange_strong(&q->waiter, &cur, 0)) {
                free(heap);
            }
            return COGO_OK;
        }

        cogo_suspend(); /* token is on our stack; box is not ours anymore */

        /* Woken (data or spurious). Self-remove if nobody claimed the box. */
        uintptr_t cur = (uintptr_t)heap;
        if (atomic_compare_exchange_strong(&q->waiter, &cur, 0)) {
            free(heap);
        }
        if (cogo_task_canceled()) {
            return COGO_ECANCELED;
        }
        /* Loop: the ring may still be empty if the wake raced a consumer
         * that got there first (not in SPSC, but tolerate and retry). */
    }
}

COGO_EXPORT void cogo_spsc_notify(cogo_spsc *q)
{
    /* Take the box atomically: at most one notify ever sees it, so the
     * free below cannot double-fire against the parked coroutine's own
     * self-removal CAS. */
    uintptr_t w = atomic_exchange(&q->waiter, 0);
    if (w) {
        cogo_wakeup_now(((spsc_waiter *)w)->tok);
        free((void *)w);
    }
}

COGO_EXPORT size_t cogo_spsc_size(cogo_spsc *q)
{
    /* Approximate by design: two independent loads, never negative. */
    size_t tail = atomic_load_explicit(&q->tail, memory_order_acquire);
    size_t head = atomic_load_explicit(&q->head, memory_order_acquire);
    return tail - head;
}

COGO_EXPORT size_t cogo_spsc_capacity(cogo_spsc *q)
{
    return q->capacity;
}
