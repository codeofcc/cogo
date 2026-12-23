/*
 * cogo/sync.h - mutex, condition variable, waitgroup, channel, once
 *
 * All of these suspend COROUTINES, not OS threads. A coroutine parked on a
 * cogo_mutex does not occupy its scheduler thread. That is the entire point
 * of this library; a mutex that blocked the thread would make the scheduler
 * threads the bottleneck.
 *
 * These are NOT pthread_mutex_t. Do not try to share a lock between a
 * cogo_mutex and a std::mutex/pthread_mutex_t: cogo_mutex only ever parks
 * coroutines.
 */
#ifndef COGO_SYNC_H
#define COGO_SYNC_H

#include "config.h"
#include "cogo.h"

COGO_EXTERN_C_BEGIN

/* ==========================================================================
 * Inlineable objects
 * --------------------------------------------------------------------------
 * Mutex / condition variable / waitgroup / once are fixed-size opaque blobs
 * with static initializers, because the common shape in real callers is
 * "a global" or "a member of a player object" and neither wants a separate
 * allocation or a separate destroy call.
 *
 * The blob size is an ABI-pinned capacity, not a guess: a build that needs a
 * bigger implementation must bump COGO_VERSION_MAJOR, because a caller that
 * compiled against a smaller blob would silently overflow.
 * Each is asserted >= its real size in tests/abi_check.c.
 * ========================================================================== */

typedef struct cogo_mutex   { uint64_t _cogo_storage[8]; } cogo_mutex;    /* 64 B */
typedef struct cogo_cond    { uint64_t _cogo_storage[8]; } cogo_cond;     /* 64 B */
typedef struct cogo_waitgroup { uint64_t _cogo_storage[6]; } cogo_waitgroup; /* 48 B */
typedef struct cogo_once    { uint64_t _cogo_storage[1]; } cogo_once;      /*  8 B */

COGO_STATIC_ASSERT(sizeof(cogo_mutex) == 64, "cogo_mutex blob size is ABI");
COGO_STATIC_ASSERT(sizeof(cogo_cond) == 64, "cogo_cond blob size is ABI");
COGO_STATIC_ASSERT(sizeof(cogo_waitgroup) == 48, "cogo_waitgroup blob size is ABI");
COGO_STATIC_ASSERT(sizeof(cogo_once) == 8, "cogo_once blob size is ABI");

#define COGO_MUTEX_INIT     { { 0 } }
#define COGO_COND_INIT      { { 0 } }
#define COGO_WAITGROUP_INIT { { 0 } }
#define COGO_ONCE_INIT      { { 0 } }

/* [ANY] Optional explicit init. Zero-initialized storage already works
 * (that is what COGO_MUTEX_INIT and file-scope statics give you), so these
 * exist mainly so a caller can check for failure and so a non-zero-initialized
 * object can be reset. Calling them on a mutex that is currently held or on a
 * condvar with waiters returns COGO_EBADSTATE. Storage SHOULD be zeroed
 * (cheap, and concurrent init on a garbage blob is still a caller bug):
 * the blob carries a magic sentinel, so stale garbage is rebuilt instead
 * of being dereferenced as an impl pointer. */
COGO_EXPORT cogo_result cogo_mutex_init(cogo_mutex *m);
COGO_EXPORT cogo_result cogo_cond_init(cogo_cond *c);
COGO_EXPORT cogo_result cogo_waitgroup_init(cogo_waitgroup *wg);
COGO_EXPORT cogo_result cogo_once_init(cogo_once *o);

/* [ANY] Release any resources attached after init (only needed if you used
 * cogo_mutex_set_name / debugging features). Safe to call on a zero blob.
 * Contract: the object must not be held and must have no waiters. */
COGO_EXPORT cogo_result cogo_mutex_destroy(cogo_mutex *m);
COGO_EXPORT cogo_result cogo_cond_destroy(cogo_cond *c);
COGO_EXPORT cogo_result cogo_waitgroup_destroy(cogo_waitgroup *wg);

/* ==========================================================================
 * cogo_mutex
 * ==========================================================================
 * Fair-ish: a woken waiter is handed the lock directly (handoff), rather
 * than being put back into a race against new arrivals. libgo's mutex had
 * the same property via its rutex requeue path. */

/* [ANY] Lock.
 * Inside a coroutine: parks the coroutine, the OS thread runs others.
 * From a plain OS thread: blocks that thread. Both are supported, because
 * real code has both - vpc's SDL audio callback is a plain OS thread and it
 * must be able to take the same lock a coroutine holds. */
COGO_EXPORT cogo_result cogo_mutex_lock(cogo_mutex *m);

/* [ANY] COGO_OK = acquired now, COGO_EBUSY = held by someone else. Never
 * blocks. NULL m is a management-plane check here: COGO_EINVAL (this is a
 * low-frequency entry, not the data plane). */
COGO_EXPORT cogo_result cogo_mutex_try_lock(cogo_mutex *m);

/* [CORO] Lock with a deadline (from cogo_now_us) or a duration.
 * COGO_ETIMEDOUT on failure; on timeout the mutex is NOT acquired.
 * Coroutine-only: from a plain OS thread these return COGO_EUNSUPPORTED
 * (the OS path has no deadline park; use lock() there). A grant that
 * races the deadline resolves to COGO_OK - the caller owns the lock and
 * must unlock it. */
COGO_EXPORT cogo_result cogo_mutex_lock_until(cogo_mutex *m, cogo_us deadline_us);
COGO_EXPORT cogo_result cogo_mutex_lock_for(cogo_mutex *m, cogo_us duration_us);

/* [ANY] Release. Must be called by the holder. Wrong-coroutine unlocks
 * are refused with COGO_EPERM; for an OS-thread holder the fast path can
 * see owner_task == 0 (acquire/release race), so cross-OS-thread misuse is
 * a caller contract violation and is not guaranteed to be detected. */
COGO_EXPORT cogo_result cogo_mutex_unlock(cogo_mutex *m);

/* [ANY] 1 if currently held. Informational only - the answer is stale the
 * instant it returns. Do not use it to decide whether to skip a lock. */
COGO_EXPORT int cogo_mutex_is_locked(const cogo_mutex *m);

/* Convenience, mirrors libgo's std::unique_lock<co_mutex> pattern without
 * needing a wrapper object:
 *     cogo_mutex_lock(m);
 *     ... critical section ...
 *     cogo_mutex_unlock(m);
 * There is no scoped guard in C. The recommended shape is a single entry and
 * a single exit from the critical section; if you need multiple exits, use
 * a goto unlock label, and tests/lint_raii.sh counts the exits so this is
 * reviewable. */

/* ==========================================================================
 * cogo_cond
 * ==========================================================================
 * Deliberately pthread-style: you must already hold the mutex. That is not
 * ceremony - it is what prevents the lost wakeup, and it is the exact shape
 * vpc's WaitGroup needed (its comment already says libgo's cv semantics
 * surprised it and it had to notify under the lock). */

/* [ANY] Wait until notified. Re-check your predicate in a loop:
 *
 *     cogo_mutex_lock(&m);
 *     while (!ready) cogo_cond_wait(&cv, &m);   // spurious wakeups are legal
 *     cogo_mutex_unlock(&m);
 *
 * Returns COGO_OK on notification, COGO_ECANCELED if the coroutine was
 * canceled while parked (predicate loop must handle this and bail out).
 * On BOTH COGO_OK and COGO_ECANCELED the mutex is held on return (the
 * caller unlocks in either case). */
COGO_EXPORT cogo_result cogo_cond_wait(cogo_cond *c, cogo_mutex *m);

/* [ANY] Predicate form, so the loop above is one call and cannot be written
 * wrong. Call with the mutex held; the mutex is held on EVERY return path.
 * `pred(pred_ctx)` is evaluated while holding m. Returns COGO_OK when pred
 * is true, COGO_ETIMEDOUT when the deadline passes with pred still false,
 * COGO_ECANCELED if the coroutine is canceled while parked, COGO_EINVAL
 * for NULL ctx/pred or negative timeout_ms, COGO_EPERM if m is not held.
 *   - wait_for: no deadline (returns only on pred/cancel).
 *   - wait_until: absolute monotonic deadline from cogo_now_us();
 *     COGO_NO_DEADLINE means forever.
 *   - wait_for_ms: relative timeout; 0 checks pred once without parking. */
typedef int (*cogo_predicate)(void *pred_ctx);
COGO_EXPORT cogo_result cogo_cond_wait_for(cogo_cond *c, cogo_mutex *m,
                                           cogo_predicate pred, void *pred_ctx);
COGO_EXPORT cogo_result cogo_cond_wait_until(cogo_cond *c, cogo_mutex *m,
                                             cogo_us deadline_us,
                                             cogo_predicate pred, void *pred_ctx);
COGO_EXPORT cogo_result cogo_cond_wait_for_ms(cogo_cond *c, cogo_mutex *m,
                                              cogo_ms timeout_ms,
                                              cogo_predicate pred, void *pred_ctx);

/* [ANY] Wake one / wake all waiters. Returns number woken (0 = nobody was
 * waiting). Calling these WITHOUT the mutex is legal but is the classic lost
 * wakeup risk: prefer notifying while holding the same mutex the waiter
 * holds, which is what vpc had to learn the hard way. */
COGO_EXPORT int cogo_cond_notify_one(cogo_cond *c);
COGO_EXPORT int cogo_cond_notify_all(cogo_cond *c);

/* Number parked right now. Diagnostic only - stale the instant it returns,
 * same caveat as cogo_mutex_is_locked. */
COGO_EXPORT int cogo_cond_waiter_count(cogo_cond *c);

/* ==========================================================================
 * cogo_waitgroup
 * ==========================================================================
 * Counts outstanding tasks and lets a submitter wait for them. This is the
 * thing that makes the "ctx points to a local of the submitter" lifetime
 * rule above safe to use.
 *
 * vpc has its own WaitGroup class; when it moves onto cogo's, its
 * ad-hoc adaptive spin (64 rounds of _mm_pause) becomes cogo_waitgroup_wait
 * and its hand-written "counter went negative" panic becomes COGO_EINVAL. */

/* [ANY] Add delta. A counter that would go negative is a caller bug:
 * returns COGO_EINVAL and leaves the counter UNCHANGED (libgo's C++ version
 * threw after already corrupting it, and its own comment records that a
 * concurrent rollback made it worse - so this version validates first).
 * When the count reaches 0 exactly, all waiters are woken. */
COGO_EXPORT cogo_result cogo_waitgroup_add(cogo_waitgroup *wg, int delta);
/* add(-1). Same domain rule as add(): calling done at count 0 is the same
 * caller bug - COGO_EINVAL, counter unchanged. */
COGO_EXPORT cogo_result cogo_waitgroup_done(cogo_waitgroup *wg);
/* [ANY] Snapshot of the counter. Diagnostic only; racy against add/done. */
COGO_EXPORT int      cogo_waitgroup_count(cogo_waitgroup *wg);

/* [ANY] Block until the count is 0. Parks a coroutine or blocks the thread.
 * COGO_ECANCELED if the calling coroutine is canceled. */
COGO_EXPORT cogo_result cogo_waitgroup_wait(cogo_waitgroup *wg);
/* Bounded wait. COGO_OK when the count hit 0 in time, COGO_ETIMEDOUT
 * otherwise; timeout_ms == 0 checks once without parking. */
COGO_EXPORT cogo_result cogo_waitgroup_wait_ms(cogo_waitgroup *wg, cogo_ms timeout_ms);

/* [ANY] Increment the count and submit `fn(ctx)` as a coroutine, arranged so
 * that done() happens on every exit path of the task - the equivalent of
 * vpc's `struct Guard { ~Guard(){ _wg->Done(); } }` inside WaitGroup::Go.
 *
 * This is the single most-used pattern in the codebase this library came
 * from (play/video/audio/decoder each call Go three times), so it gets a
 * first-class entry point instead of being hand-rolled per caller.
 *
 * If the task cannot be created, the counter is rolled back before returning
 * and the failure is COGO_ENOMEM/COGO_EBADSTATE via cogo_last_error().
 *
 * Lifetime note: the task's automatic done() goes through the impl pointer
 * grabbed at Go() time (while add(1) holds a reference), NOT through the
 * waitgroup blob - so a slow task may finish after the submitter's stack
 * frame (and the blob with it) is gone, and that is safe. The blob itself
 * must still outlive every explicit call (wait/wait_ms/count/destroy). */
COGO_EXPORT cogo_result cogo_waitgroup_go(cogo_waitgroup *wg,
                                          cogo_task_fn fn, void *ctx);
/* Same contract as cogo_waitgroup_go; `opts` selects per-task overrides
 * (cogo_go_opts: stack_size etc.) - fields left 0 inherit the defaults. */
COGO_EXPORT cogo_result cogo_waitgroup_go_with(cogo_waitgroup *wg,
                                               const cogo_go_opts *opts,
                                               cogo_task_fn fn, void *ctx);

/* ==========================================================================
 * cogo_once
 * ========================================================================== */

/* [ANY] Run `init(init_ctx)` exactly once, no matter how many coroutines or
 * threads race here. Later calls return immediately.
 * COGO_EINTERNAL if init itself tried to take a lock that leads back to this
 * once (self-deadlock) - detected, not hung. */
COGO_EXPORT cogo_result cogo_once_run(cogo_once *o, cogo_task_fn init, void *init_ctx);

/* ==========================================================================
 * cogo_chan - channel
 * --------------------------------------------------------------------------
 * Two shapes, chosen at create time, and they are genuinely different
 * machines internally:
 *
 *   capacity 0  -> RENDEZVOUS. No buffer at all. A push only completes when
 *                  a pop takes the value, and the bytes are copied straight
 *                  from the pusher's object to the popper's object while both
 *                  are parked. This is libgo's capacity-0 behaviour
 *                  (ChannelImpl dispatches on `if (cap_)` and the zero path
 *                  uses pushQ_/popQ_ pointer handoff), and it is what vpc's
 *                  `const co_chan<std::shared_ptr<IMessage>> _audioChan`
 *                  actually is - a rendezvous point, not a queue.
 *
 *   capacity N  -> BUFFERED. A real FIFO of N elements. Push blocks when
 *                  full, pop blocks when empty.
 *
 * Elements are fixed-size values of `elem_size` bytes, copied. There is no
 * shared_ptr here: for pointer payloads, ownership is declared explicitly
 * with the COGO_OWN_* flags below.
 * ========================================================================== */

typedef struct cogo_chan cogo_chan;

/* [RAW] data plane. Everything below except create/close/destroy is the
 * per-message hot path: it does NO pointer checks (README design position 9).
 * ch/elem/out must be valid; NULL or a destroyed channel faults at the call
 * site — that is the diagnosis, not a bug in the library. Passing bad values
 * on purpose is a caller bug with the highest priority. */

/* Ownership of pointer payloads (elem_size == sizeof(void*)).
 * COGO_OWN_NONE   : channel never touches the pointee. Caller's job. This is
 *                   the default and the safe default.
 * COGO_OWN_TAKE   : on a SUCCESSFUL push, ownership transfers to the channel;
 *                   the channel gives it to the popper. On close, elements
 *                   still buffered are destroyed with elem_destroy.
 * COGO_OWN_SHARE  : elements are refcounted objects; close decrements each one.
 *                   elem_destroy is mandatory.
 * What "close" does with in-flight elements is spelled out per function. */
typedef enum cogo_chan_ownership {
    COGO_OWN_NONE  = 0,
    COGO_OWN_TAKE  = 1,
    COGO_OWN_SHARE = 2
} cogo_chan_ownership;

/* Destroys one element's payload. Called only for elements the channel owns
 * (see COGO_OWN_*), never for one that was successfully popped. */
typedef void (*cogo_elem_destroy)(void *elem, void *ctx);

/* [ANY] Create. capacity 0 = rendezvous.
 * elem_size must be >= 1 and <= COGO_CHAN_MAX_ELEM.
 * Returns NULL on failure (cogo_last_error() explains). */
COGO_EXPORT cogo_chan *cogo_chan_create(const char *name, size_t elem_size,
                                        size_t capacity,
                                        cogo_chan_ownership own,
                                        cogo_elem_destroy elem_destroy,
                                        void *destroy_ctx);

/* [ANY] Close. Idempotent. Wakes every parked pusher and popper.
 *   - parked poppers return COGO_ECLOSED
 *   - parked pushers return COGO_ECLOSED and KEEP their element (ownership
 *     never transferred, because the push never completed)
 *   - buffered elements still queued are destroyed iff COGO_OWN_TAKE/SHARE
 * Closing a rendezvous channel is the normal way to shut a pipeline down. */
COGO_EXPORT cogo_result cogo_chan_close(cogo_chan *ch);

/* [ANY] Destroy. Must be closed first, or COGO_EBADSTATE - so that no
 * coroutine can be parked on a channel that no longer exists. */
COGO_EXPORT cogo_result cogo_chan_destroy(cogo_chan *ch);

/* [ANY] Blocking push. Parks a coroutine or blocks the thread.
 * COGO_ECLOSED if closed (element not stored, caller keeps ownership). */
COGO_EXPORT cogo_result cogo_chan_push(cogo_chan *ch, const void *elem);
/* [CORO] Deadline push. Coroutine-only in v1 (raw OS-thread callers get
 * COGO_EUNSUPPORTED - needs a real cv timedwait). Full classification:
 * COGO_OK / COGO_ETIMEDOUT / COGO_ECLOSED (element kept) / COGO_ECANCELED.
 * COGO_NO_DEADLINE = plain blocking push. */
COGO_EXPORT cogo_result cogo_chan_push_until(cogo_chan *ch, const void *elem,
                                             cogo_us deadline_us);
COGO_EXPORT cogo_result cogo_chan_push_for(cogo_chan *ch, const void *elem,
                                           cogo_us duration_us);

/* [ANY] Non-blocking push. COGO_EAGAIN when a buffered channel is full or a
 * rendezvous channel has no popper waiting. */
COGO_EXPORT cogo_result cogo_chan_try_push(cogo_chan *ch, const void *elem);

/* [ANY] Blocking pop into `out` (which must be elem_size bytes).
 * COGO_ECLOSED if closed (nothing written to out). */
COGO_EXPORT cogo_result cogo_chan_pop(cogo_chan *ch, void *out);
/* [CORO] Deadline pop. Coroutine-only in v1, same contract as
 * cogo_chan_push_until (COGO_ECLOSED on close, ETIMEDOUT on the clock). */
COGO_EXPORT cogo_result cogo_chan_pop_until(cogo_chan *ch, void *out,
                                            cogo_us deadline_us);
COGO_EXPORT cogo_result cogo_chan_pop_for(cogo_chan *ch, void *out,
                                          cogo_us duration_us);

/* [ANY] Non-blocking pop. COGO_EAGAIN when empty.
 *
 * This is the form vpc's `_audioChan.try_pop(msg)` broadcast loop needs. */
COGO_EXPORT cogo_result cogo_chan_try_pop(cogo_chan *ch, void *out);

/* [ANY] Drain everything currently buffered, in order, into `out_elems`
 * (capacity `max`, elem_stride between items - usually elem_size).
 * Returns count drained (>=0) or a negative cogo_result.
 * Never parks. Handy for "handle all pending messages, then go back to
 * sleep", which is exactly the audio channel's loop shape. */
COGO_EXPORT int cogo_chan_drain(cogo_chan *ch, void *out_elems, size_t max,
                                size_t elem_stride);

/* [ANY] Diagnostics - each is a point-in-time snapshot, racy by design.
 * capacity: configured capacity, 0 = rendezvous.
 * size:     elements buffered right now (0 for rendezvous, always).
 * is_closed:1 after close (close is idempotent, this never flips back).
 * name:     the name given at create, or NULL if none was given;
 *           lifetime = the channel's. */
COGO_EXPORT size_t      cogo_chan_capacity(const cogo_chan *ch);  /* 0 = rendezvous */
COGO_EXPORT size_t      cogo_chan_size(cogo_chan *ch);            /* buffered now */
COGO_EXPORT int         cogo_chan_is_closed(cogo_chan *ch);
COGO_EXPORT const char *cogo_chan_name(const cogo_chan *ch);

/* Convenience for the extremely common pointer-payload channel
 * (vpc: co_chan<std::shared_ptr<IMessage>>):
 * pushes/pops a single void* without the caller writing sizeof(void*)
 * everywhere. Same semantics as cogo_chan_push/pop. */
COGO_EXPORT cogo_result cogo_chan_push_ptr(cogo_chan *ch, void *ptr);
COGO_EXPORT cogo_result cogo_chan_pop_ptr(cogo_chan *ch, void **out);
COGO_EXPORT cogo_result cogo_chan_try_pop_ptr(cogo_chan *ch, void **out);

#define COGO_CHAN_MAX_ELEM 256

/* ==========================================================================
 * Lock-free SPSC ring (the one thing here that is safe from a signal
 * handler or a foreign thread that must never park)
 * --------------------------------------------------------------------------
 * The SDL audio callback is a real OS thread that must never block and never
 * parks a coroutine. libgo pushed frames through a mutex-protected ring
 * buffer (audioringbuffer.h) for exactly this reason. This replaces it and
 * makes the single-producer/single-consumer requirement part of the type
 * instead of a comment.
 * ========================================================================== */

typedef struct cogo_spsc cogo_spsc;

/* [RAW] data plane: try_write/try_read/read/notify/size/capacity do NO
 * pointer checks (README design position 9). q/elem/out must be valid;
 * NULL faults at the call site. create/destroy keep their checks. */

/* [ANY] capacity is rounded up to a power of two. Slots hold `elem_size`
 * bytes inline; no allocation per item. elem_size must be >= 1; capacity 0
 * or elem_size 0 returns NULL. Returns NULL on allocation failure or size
 * overflow. */
COGO_EXPORT cogo_spsc *cogo_spsc_create(size_t capacity, size_t elem_size);
/* [ANY] Frees the ring. Destroy is not synchronized with an active consumer:
 * the caller must ensure no cogo_spsc_read call is in flight (including a
 * coroutine that was notified and has not resumed yet) before destroying.
 * If a consumer is parked in cogo_spsc_read right now, returns COGO_EBADSTATE
 * (refused, ring intact) as a diagnostic. */
COGO_EXPORT cogo_result cogo_spsc_destroy(cogo_spsc *q);

/* [ANY] 1 on success, 0 when full (try_write) / empty (try_read). Never
 * blocks, never allocates, never touches a lock. Safe to call from the SDL
 * callback. */
COGO_EXPORT int cogo_spsc_try_write(cogo_spsc *q, const void *elem);
COGO_EXPORT int cogo_spsc_try_read(cogo_spsc *q, void *out);

/* [ANY] Non-blocking but coroutine-friendly: on empty, a coroutine caller
 * parks (and can be woken by cogo_spsc_notify); a plain-thread caller must
 * use try_read. */
COGO_EXPORT cogo_result cogo_spsc_read(cogo_spsc *q, void *out);

/* [ANY] Called by a consumer that wants to park on cogo_spsc_read. */
COGO_EXPORT void cogo_spsc_notify(cogo_spsc *q);

/* [ANY] Approximate size (two independent loads, never negative - safe
 * from producer OR consumer view). capacity: the rounded-up power of two. */
COGO_EXPORT size_t cogo_spsc_size(cogo_spsc *q);
COGO_EXPORT size_t cogo_spsc_capacity(cogo_spsc *q);

/* ==========================================================================
 * cogo_rwmutex - reader/writer lock (libgo CoRWMutex)
 * --------------------------------------------------------------------------
 * Writer-priority: while any writer is waiting, new readers queue behind it
 * instead of slipping in - a writer cannot starve. (libgo's CoRWMutex takes
 * a writePriority argument it then ignores; cogo fixes the behavior in the
 * type. If a reader-priority lock is ever needed, add it as a flag then.)
 *
 * Readers are only counted, not identified: cogo_rwm_runlock may be called
 * by a different task than the one that locked (keep nesting balanced
 * yourself). The writer is exclusive and owner-checked like cogo_mutex.
 *
 * Same parking rules as cogo_mutex: a coroutine parks (its scheduler thread
 * runs others); a plain OS thread blocks on the same lock. Recursion is NOT
 * supported (a reader that takes a write lock while holding the read lock
 * deadlocks, same as pthread's default).
 * ========================================================================== */

typedef struct cogo_rwmutex { uint64_t _cogo_storage[8]; } cogo_rwmutex; /* 64 B */

COGO_STATIC_ASSERT(sizeof(cogo_rwmutex) == 64, "cogo_rwmutex blob size is ABI");

#define COGO_RWMUTEX_INIT { { 0 } }

/* [ANY] Optional explicit init; zero storage works. COGO_EBADSTATE if the
 * lock is currently held or has waiters. */
COGO_EXPORT cogo_result cogo_rwmutex_init(cogo_rwmutex *m);

/* [ANY] Contract: idle (no holder, no waiter) - COGO_EBADSTATE (refused,
 * lock intact) otherwise, so a parked coroutine never waits on freed
 * storage. Safe on a zero blob. */
COGO_EXPORT cogo_result cogo_rwmutex_destroy(cogo_rwmutex *m);

/* [ANY] Take the read side. Coroutine callers park when a writer holds the
 * lock or waits; OS-thread callers block. */
COGO_EXPORT cogo_result cogo_rwmutex_rlock(cogo_rwmutex *m);
/* [ANY] COGO_OK = acquired, COGO_EBUSY = refused (a writer holds or waits).
 * Never blocks. */
COGO_EXPORT cogo_result cogo_rwmutex_try_rlock(cogo_rwmutex *m);
/* [ANY] Release the read side. */
COGO_EXPORT cogo_result cogo_rwmutex_runlock(cogo_rwmutex *m);

/* [ANY] Take the write side (exclusive). Owner-checked on unlock, like
 * cogo_mutex: cogo_rwmutex_wunlock by anyone else is COGO_EPERM. */
COGO_EXPORT cogo_result cogo_rwmutex_wlock(cogo_rwmutex *m);
/* [ANY] COGO_OK = acquired, COGO_EBUSY = refused (any holder or waiter).
 * Never blocks. */
COGO_EXPORT cogo_result cogo_rwmutex_try_wlock(cogo_rwmutex *m);
/* [ANY] Release the write side. Must be the owner. */
COGO_EXPORT cogo_result cogo_rwmutex_wunlock(cogo_rwmutex *m);

/* [ANY] 1 if completely idle (no reader, no writer, no waiter). Informational
 * only (libgo's IsLock); never use it to skip a lock. */
COGO_EXPORT int cogo_rwmutex_is_idle(const cogo_rwmutex *m);

COGO_EXTERN_C_END

#endif /* COGO_SYNC_H */
