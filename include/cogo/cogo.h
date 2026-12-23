/*
 * cogo/cogo.h - coroutines, scheduler, and explicit suspension
 *
 * Read the [ANY] / [CORO] / [ANY+] tags in config.h before using anything
 * here. Mixing them up is the main way to deadlock this library.
 */
#ifndef COGO_COGO_H
#define COGO_COGO_H

#include "config.h"

COGO_EXTERN_C_BEGIN

/* ------------------------------------------------------------------ */
/* Scheduler                                                           */
/* ------------------------------------------------------------------ */

typedef struct cogo_scheduler cogo_scheduler;

/* The process-wide scheduler. Always non-NULL. Usable before start:
 * submitting to an unstarted scheduler queues the task and it runs once
 * a scheduler is started (same as libgo's g_Scheduler lazily working). */
COGO_EXPORT cogo_scheduler *cogo_default_scheduler(void);   /* [ANY] */

/* [ANY] Create an independent scheduler. Needed when you want a separate
 * thread pool that cannot steal from the default one (e.g. an audio path
 * that must never wait behind a network path). */
COGO_EXPORT cogo_scheduler *cogo_scheduler_create(void);

/* [ANY] min_threads: 0 -> number of CPU cores.
 * max_threads: 0 -> == min_threads. Starts with min_threads workers and
 * grows by one toward max_threads when every worker is marked blocked
 * (running past cycle_timeout_us without yielding) and work is queued.
 * Upper bound is COGO_MAX_THREADS.
 *
 * Returns COGO_OK, or COGO_EBADSTATE if already started/shut down,
 * COGO_EINVAL for min_threads < 1 or max < min.
 *
 * Note for players: the number of scheduler threads is how many coroutines
 * can be *executing* at once; it is not how many coroutines can exist.
 * Concurrency of blocked coroutines comes from the reactor, not from here. */
COGO_EXPORT cogo_result cogo_scheduler_start(cogo_scheduler *s,
                                             int min_threads, int max_threads);

/* [ANY] Convenience for the default scheduler.
 * `cores_out` (when non-NULL) is filled with the worker count actually used:
 * the started pool's thread count on COGO_OK, 0 on failure. */
COGO_EXPORT cogo_result cogo_start(int min_threads, int max_threads,
                                   int *cores_out /* may be NULL */);

/* [ANY] Blocking libgo Scheduler::Start()-style start: the calling thread
 * itself becomes worker 0 and runs the scheduler until it is stopped, so
 * this call does not return while the scheduler is running. Only
 * min_threads - 1 additional worker threads are created; min_threads == 0
 * means CPU cores including the caller. max_threads/growth semantics match
 * cogo_scheduler_start.
 *
 * Must be called from a plain OS thread (not from a coroutine and not from
 * a scheduler worker): otherwise returns COGO_EBADSTATE without starting.
 * Returns COGO_OK after cogo_scheduler_stop() / cogo_shutdown() stops and
 * drains the scheduler; startup errors match cogo_scheduler_start. After
 * it returns the caller is a plain OS thread again. */
COGO_EXPORT cogo_result cogo_scheduler_start_here(cogo_scheduler *s,
                                                  int min_threads,
                                                  int max_threads);

/* [ANY] Convenience for the default scheduler: blocking start on the
 * calling thread (libgo Start() semantics). `cores_out` (when non-NULL) is
 * filled with the worker count including the caller before blocking; 0 on
 * failure. Returns when the scheduler stops, same as start_here. */
COGO_EXPORT cogo_result cogo_start_here(int min_threads, int max_threads,
                                        int *cores_out /* may be NULL */);

/* [ANY] One-way: a stopped scheduler cannot be restarted. COGO_EBADSTATE. */
COGO_EXPORT cogo_result cogo_scheduler_stop(cogo_scheduler *s);

/* [ANY] 1 while started and not yet stopped, 0 before start and after stop
 * (stop is terminal - this never returns to 1). NULL means the default
 * scheduler, same as everywhere else. */
COGO_EXPORT int cogo_scheduler_is_running(cogo_scheduler *s);

/* [ANY] Live coroutine count on this scheduler. NULL = default scheduler.
 * Diagnostic only; racy against submit/finish. */
COGO_EXPORT uint64_t cogo_scheduler_task_count(cogo_scheduler *s);

/* [ANY] True if the calling OS thread is currently inside a coroutine of
 * any scheduler. This is the guard you should assert at the top of every
 * [CORO] function you write. */
COGO_EXPORT int cogo_is_coroutine(void);

/* [ANY] Which scheduler owns the current coroutine. 0 if not in one. */
COGO_EXPORT cogo_scheduler *cogo_current_scheduler(void);

/* ------------------------------------------------------------------ */
/* Tasks                                                               */
/* ------------------------------------------------------------------ */

/* A task body.
 *
 * `ctx` is exactly what the submitter passed to cogo_go(). C has no closures,
 * so capturing means: define a struct, fill it, pass it. The library never
 * copies, moves, or frees it, and never touches it after the body returns -
 * lifetime is the caller's problem, and it is the single biggest source of
 * bugs when porting C++ lambdas here.
 *
 * Two lifetime rules that cover almost every real case:
 *   1. ctx points to a long-lived object (a player, a connection) -> fine.
 *   2. ctx points to a local of the submitter -> the submitter must not
 *      return before the task finishes (use a waitgroup for that).
 *
 * Return COGO_OK on success. A non-OK return is reported through
 * options.fault_policy; it does not affect the scheduler. */
typedef cogo_result (*cogo_task_fn)(void *ctx);

/* Options for one submission. NULL -> all defaults. */
typedef struct cogo_go_opts {
    cogo_scheduler *scheduler;   /* NULL -> scheduler of the current
                                  * coroutine, else the default scheduler */
    uint32_t stack_size;         /* 0 -> options.stack_size */
    const char *name;            /* debug label; may be NULL. The string is
                                  * NOT copied: it must outlive the task
                                  * (a literal is the safe choice). */
} cogo_go_opts;

/* [ANY] Submit a coroutine. Returns its id, or 0 if it could not be created
 * (COGO_ENOMEM / COGO_EBADSTATE after shutdown - check cogo_last_error()).
 *
 * The task may start running before this call returns, which is why ctx
 * must already be valid at the call site. */
COGO_EXPORT cogo_id cogo_go(cogo_task_fn fn, void *ctx);
/* Same contract as cogo_go; `opts` selects the target scheduler, stack
 * size and debug name per task (see cogo_go_opts above). */
COGO_EXPORT cogo_id cogo_go_with(const cogo_go_opts *opts,
                                 cogo_task_fn fn, void *ctx);

/* [ANY] Submit a task that must run on a plain OS thread instead of as a
 * coroutine - for bodies that call code which cannot be suspended (some
 * third-party blocking APIs). Runs on a library-managed worker thread.
 * Not a coroutine: cogo_is_coroutine() is false inside it, and [CORO]
 * functions are invalid there. */
COGO_EXPORT cogo_id cogo_spawn_thread(cogo_task_fn fn, void *ctx);

/* [ANY] Ask a running/queued task to stop.
 * The task is not killed mid-instruction. Effect depends on where it is:
 *   - queued, not yet started  -> it will never run; COGO_OK
 *   - suspended on a wait      -> it wakes with COGO_ECANCELED from that wait
 *   - actively executing       -> COGO_OK, but it runs to completion.
 *                                  Use cogo_task_canceled() to notice.
 * The queued/active boundary is linearized with worker dispatch: a cancel
 * that observes "queued" guarantees the body never starts; once a worker
 * has claimed the task it is "active" and returns COGO_OK on that path too.
 * COGO_ENOENT if the task already finished. */
COGO_EXPORT cogo_result cogo_task_cancel(cogo_id task_id);

/* [CORO] True if this coroutine has been canceled. Poll it at the top of
 * every loop iteration in long-running tasks; that is the cancellation
 * contract this library offers (no unwinding, no exceptions). */
COGO_EXPORT int cogo_task_canceled(void);

/* [ANY] Finished-task bookkeeping, for leak hunting:
 * tasks_done counts bodies that returned, tasks_leaked counts contexts the
 * library had to release that were still referenced by a caller. */
COGO_EXPORT void cogo_task_stats(uint64_t *created, uint64_t *done,
                                 uint64_t *canceled);

/* [CORO] Id of the current coroutine. 0 when not in one. Ids start at 1. */
COGO_EXPORT cogo_id cogo_current_task_id(void);

/* [CORO] Per-coroutine storage slot (libgo CLS / co_cls). The slot lives on
 * the task, so the value survives suspends and worker migration and dies
 * with the coroutine - exactly the semantics of a C++ `captured lambda
 * state` without the lambda. NULL until set; each coroutine starts with
 * its own slot, a child spawned later does NOT inherit it.
 *
 * From a plain OS thread these read/write a thread-local slot instead,
 * matching libgo's fallback (handy for the init/main path that seeds
 * context a coroutine later reads). */
COGO_EXPORT void *cogo_cls_get(void);
/* Stores p (NULL clears the slot). Takes effect immediately for the current
 * coroutine; a child spawned later does not inherit it. */
COGO_EXPORT void  cogo_cls_set(void *p);

/* [CORO] How many times this coroutine has been switched (libgo's
 * GetCurrentTaskYieldCount). A suspiciously high number is the signature of
 * a spin-wait bug - that is exactly how the video-only clock deadlock was
 * found (103 idle rounds per frame). */
COGO_EXPORT uint64_t cogo_current_yield_count(void);

/* ------------------------------------------------------------------ */
/* Yielding and sleeping                                               */
/* ------------------------------------------------------------------ */

/* [CORO] Give the CPU to another coroutine on this thread. No-op (never an
 * error) when not in a coroutine. */
COGO_EXPORT cogo_result cogo_yield(void);

/* [ANY+] Suspend for a wall duration.
 * Inside a coroutine: suspends the coroutine, the OS thread keeps running
 * other coroutines. From a plain OS thread: suspends that thread.
 * Implemented with the library timer, NOT by calling usleep() - so it is
 * correct even when COGO_ENABLE_LIBC_HOOK=0. (libgo's co_sleep was a macro
 * for usleep and only became coroutine-safe because the hook layer replaced
 * it; that indirection is what this version removes.)
 *
 * ms <= 0 behaves like cogo_yield(). us <= 0 likewise. */
COGO_EXPORT cogo_result cogo_sleep_ms(cogo_ms ms);
COGO_EXPORT cogo_result cogo_sleep_us(cogo_us us);

/* ------------------------------------------------------------------ */
/* Explicit suspension (advanced)                                     */
/* ------------------------------------------------------------------ */
/*
 * This is how you build your own wait. cogo_sleep_ms, the mutex, the
 * condition variable, and the channel are all built on exactly these three
 * calls, so if you are reimplementing a wait loop from libgo, this is the
 * pair to copy.
 *
 * Protocol, and it is strict:
 *   1. Register whatever condition you are waiting for (push yourself onto
 *      the waiter list, store your token where the notifier can find it).
 *   2. token = cogo_suspend();
 *   3. Unlock your mutex.  <-- must happen after step 1 and 2, otherwise a
 *      notifier can miss you entirely (lost wakeup).
 *   4. cogo_wakeup(token) happens somewhere else, later.
 *   5. cogo_wakeup returns 1 only if it is *this* call that resumed you.
 *      A token can only be consumed once; later callers get 0.
 *
 * Rules:
 *   - cogo_suspend() must be called at most once per suspension. Calling it
 *     twice without a wakeup in between is COGO_EBADSTATE, not UB.
 *   - A token is only valid while the coroutine that created it is alive.
 *     Keep tokens inside a mutex-protected structure that the notifier also
 *     holds, or use cogo_token_is_valid() before dereferencing.
 *   - Never store a token in a place a canceled coroutine can no longer
 *     reach; cancellation wakes the coroutine, and a stale token in a queue
 *     is a use-after-free of its stack.
 */

typedef struct cogo_suspend_token { cogo_id task_id; uint64_t epoch; } cogo_suspend_token;

/* [CORO] Suspend the current coroutine indefinitely. */
COGO_EXPORT cogo_suspend_token cogo_suspend(void);

/* [CORO] Suspend with a self-waking deadline. Returns COGO_ETIMEDOUT when
 * the deadline arrives with no wakeup. deadline is an absolute
 * monotonic time from cogo_now_us(); COGO_NO_DEADLINE means forever. */
COGO_EXPORT cogo_result cogo_suspend_until(cogo_us deadline_us,
                                           cogo_suspend_token *out);
/* Relative form: suspend_until(now + duration_us). Same contract. */
COGO_EXPORT cogo_result cogo_suspend_for(cogo_us duration_us,
                                         cogo_suspend_token *out);

/* [ANY] Resume a suspended coroutine, exactly once.
 * Returns 1 if this call resumed it, 0 if it was already resumed, timed out,
 * canceled, or gone. Never blocks, never crashes on a stale token.
 *
 * `then` runs on the resuming thread *before* the coroutine continues, with
 * `then_ctx`. Use it when the notifier must hand something over atomically
 * (e.g. move a packet into the woken coroutine's slot) instead of racing it.
 * `then` must not suspend. NULL is fine. */
COGO_EXPORT int cogo_wakeup(cogo_suspend_token token,
                            cogo_task_fn then, void *then_ctx);

/* [ANY] Cheap "is this token still worth waking?" check.
 * 1 = possibly alive, 0 = definitely dead (timed out / canceled / finished).
 * A 1 can still go stale before you call cogo_wakeup - that call is safe,
 * it just returns 0. */
COGO_EXPORT int cogo_token_is_valid(cogo_suspend_token token);

/* [ANY] The current coroutine's own token (zero outside a coroutine).
 * This is how a task publishes its token for a waker BEFORE suspending:
 * cogo_suspend() only returns a token at RESUME time, so
 *   my_tok = cogo_self_token(); ... ; cogo_suspend();
 * is the documented wakeup pattern's first two steps in code. */
COGO_EXPORT cogo_suspend_token cogo_self_token(void);

/* [ANY] cogo_wakeup without the `then` trampoline: resume the parked
 * coroutine immediately on the caller's thread. Same one-shot contract
 * and return value as cogo_wakeup(token, NULL, NULL). If the target is
 * still RUNNING, the wake is recorded in its wake_flag and its next
 * suspend returns immediately (pre-suspend delivery). Internal emitters
 * (timer dispatch, sync primitives) use this for guaranteed delivery. */
COGO_EXPORT int cogo_wakeup_now(cogo_suspend_token token);

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

/* [ANY] Monotonic clock in microseconds (CLOCK_MONOTONIC on Linux/BSD).
 * Never wall-clock, never affected by settimeofday/NTP.
 * Only meaningful as a difference against another cogo_now_us(). */
COGO_EXPORT cogo_us cogo_now_us(void);

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

/* [ANY] Thread-local message for the most recent failure in this thread.
 * Never NULL. Valid until the next failing call on the same thread.
 * This exists because a C library cannot throw; it is what `cogo_go()`
 * returning 0 refers to. */
COGO_EXPORT const char *cogo_last_error(void);

/* [ANY] Set a debug name for the current coroutine (the string is not
 * copied - pass a literal). Appears in debug lines and fault reports. */
COGO_EXPORT cogo_result cogo_set_task_name(const char *name);

/* [ANY] Install a signal handler that turns SIGINT/SIGTERM into a
 * cogo_shutdown() on the default scheduler. Off unless called. Provided
 * because every example binary needs it and getting it wrong is common. */
COGO_EXPORT cogo_result cogo_install_signal_shutdown(void);

COGO_EXTERN_C_END

#endif /* COGO_COGO_H */
