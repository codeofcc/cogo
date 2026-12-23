/*
 * cogo/timer.h - timers, and the deadline/cancellation plumbing around them
 *
 * Two distinct things live here and they must not be confused:
 *
 *   1. A TIMER: "run this callback at time T". The callback runs as a
 *      coroutine on the scheduler. libgo's CoTimer / co_timer equivalent.
 *   2. DEADLINE PLUMBING: every blocking call in this library (mutex, cond,
 *      chan, fd wait, suspend) needs "wake me by time T if nobody wakes me".
 *      That is a timer too, and it is the same machinery. libgo kept them
 *      separate (CoTimer on top of RoutineSyncTimer, which rutex also used);
 *      cogo has one implementation and exposes both faces.
 */
#ifndef COGO_TIMER_H
#define COGO_TIMER_H

#include "config.h"
#include "cogo.h"

COGO_EXTERN_C_BEGIN

/* ==========================================================================
 * Timer sets
 * ==========================================================================
 * A cogo_timer_set owns a set of scheduled callbacks. One exists per
 * scheduler by default, so a timer fires on the scheduler whose coroutines
 * need it - which is what makes a per-player timeout land on that player's
 * scheduler instead of on a global thread. */

typedef struct cogo_timer_set cogo_timer_set;

/* [ANY] The timer set of a scheduler. NULL if that scheduler has none. */
COGO_EXPORT cogo_timer_set *cogo_scheduler_timer(cogo_scheduler *s);

/* [ANY] The default scheduler's timer set. Always non-NULL after init. */
COGO_EXPORT cogo_timer_set *cogo_default_timer(void);

/* [ANY] Select dedicated-timer-thread mode (validated: alone must be 0/1).
 * The flag is recorded but does not change dispatch in v0.1: 0 and 1 behave
 * identically. Linux full-library builds drive timer sets from a timerfd on
 * reactor 0 of the shared epoll reactor (no per-set thread); Windows builds
 * drive them from the process-wide IOCP hub reactor shared with netio/file
 * IOCP (no per-set thread, dedicated thread only as fallback); core-only
 * builds that do not link netio.c, and other platforms, use a dedicated
 * timer thread. (libgo called this UseAloneTimerThread.) */
COGO_EXPORT cogo_result cogo_timer_set_alone_thread(cogo_timer_set *ts, int alone);

/* [ANY] Stop the timer set. After this, pending timers are cancelled,
 * coroutines parked on this set's deadlines are woken with COGO_ECANCELED,
 * and cogo_timer_at/after/after_ms return {0,0} with cogo_last_error()
 * reporting the stopped set. Idempotent. */
COGO_EXPORT cogo_result cogo_timer_set_stop(cogo_timer_set *ts);

/* ==========================================================================
 * Scheduling a callback
 * ========================================================================== */

/* A timer callback.
 * Runs AS A COROUTINE, so it may suspend, take a cogo_mutex, use channels,
 * and call anything tagged [CORO]. It must not assume it runs on a
 * particular OS thread. */
typedef cogo_result (*cogo_timer_fn)(void *ctx);

typedef struct cogo_timer_id { cogo_id id; uint32_t epoch; } cogo_timer_id;

/* [ANY] Schedule. `at_us` is an ABSOLUTE monotonic time from cogo_now_us().
 * A time in the past fires as soon as possible (next dispatch pass), it is
 * not skipped and not an error. Negative at_us is clamped to 0, which is
 * likewise in the past and fires on the next pass.
 * Returns the id; {0,0} means failure (see cogo_last_error()). */
COGO_EXPORT cogo_timer_id cogo_timer_at(cogo_timer_set *ts, cogo_us at_us,
                                        cogo_timer_fn fn, void *ctx);
/* Relative forms: after = at(now + delay_us), after_ms = at(now + ms*1000).
 * Same contract otherwise. */
COGO_EXPORT cogo_timer_id cogo_timer_after(cogo_timer_set *ts, cogo_us delay_us,
                                           cogo_timer_fn fn, void *ctx);
COGO_EXPORT cogo_timer_id cogo_timer_after_ms(cogo_timer_set *ts, cogo_ms delay_ms,
                                              cogo_timer_fn fn, void *ctx);

/* [ANY] Cancel.
 * 1 = cancelled before it started running.
 * 0 = it already started, or already ran, or the id is stale.
 * It does NOT wait for a callback that is already executing. If your callback
 * has side effects that must not be half-applied, guard them with your own
 * state - cancellation is a "won't happen again" promise, not an undo. */
COGO_EXPORT int cogo_timer_cancel(cogo_timer_set *ts, cogo_timer_id id);

/* [ANY] Move an already-scheduled timer to a new absolute time. Useful for
 * idle timeouts that keep getting pushed back.
 * 1 = moved; 0 = refused (already started/ran, stale id, or stopped set) -
 * the timer is left untouched in every refused case. */
COGO_EXPORT int cogo_timer_reschedule(cogo_timer_set *ts, cogo_timer_id id,
                                      cogo_us new_at_us);

/* [ANY] Number of timers currently pending on this set. */
COGO_EXPORT size_t cogo_timer_pending(cogo_timer_set *ts);

/* ==========================================================================
 * Deadlines and cancellation
 * ========================================================================== */

/* A deadline handle: something that can be canceled from another coroutine
 * while it is parked, and that reports COGO_ECANCELED when it is.
 *
 * This is the piece libgo never exposed cleanly: to cancel a blocked read you
 * had to close the fd from another coroutine and hope the waiter noticed.
 * Here every wait has an explicit handle. */

typedef struct cogo_deadline cogo_deadline;

/* [ANY] Create. at_us == COGO_NO_DEADLINE -> no timeout, cancellation only. */
COGO_EXPORT cogo_deadline *cogo_deadline_new(cogo_us at_us);
/* [ANY] Release the handle. Detaches it from any fds first (a hooked fd
 * never dereferences a freed deadline). Best practice: cancel() first if
 * waits may still be attached - cancel is the "wake them" step, free is
 * only the "return memory" step. NULL returns COGO_EINVAL. */
COGO_EXPORT cogo_result cogo_deadline_free(cogo_deadline *dl);

/* [ANY] Shorten or extend an existing deadline. Returns COGO_ETIMEDOUT if it
 * has already expired. */
COGO_EXPORT cogo_result cogo_deadline_reset(cogo_deadline *dl, cogo_us at_us);

/* [ANY] Expire it now. Every wait attached to it wakes with COGO_ECANCELED.
 * Never blocks, safe from a signal handler's deferred path, safe on an
 * already-expired handle (returns COGO_ENOENT). */
COGO_EXPORT cogo_result cogo_deadline_cancel(cogo_deadline *dl);

/* [ANY] 1 = at_us has passed (or the handle is NULL/expired), 0 = not yet.
 * Point-in-time snapshot; does not fire anything by itself. */
COGO_EXPORT int cogo_deadline_expired(cogo_deadline *dl);

/* [ANY] Attach a deadline to a file descriptor, so hooked libc calls on that
 * fd (recv/read/poll from third-party code) honour it too. This is what makes
 * "abort this stuck HTTP read" work for ffmpeg, which you cannot edit.
 * dl == NULL detaches. */
COGO_EXPORT cogo_result cogo_fd_set_deadline(int fd, cogo_deadline *dl);

/* ==========================================================================
 * Rate limiting / pacing
 * ==========================================================================
 * Small, but it belongs here: a media player paces frames, and doing that
 * with a wall clock is the bug that makes playback jump when the system clock
 * is corrected. These use cogo_now_us() and nothing else. */

typedef struct cogo_pacer cogo_pacer;

/* [ANY] interval_us <= 0 disables pacing (every tick returns immediately). */
COGO_EXPORT cogo_pacer *cogo_pacer_new(cogo_us interval_us);
/* Releases it. NULL returns COGO_EINVAL (management-plane check). */
COGO_EXPORT cogo_result cogo_pacer_destroy(cogo_pacer *p);

/* [ANY] Change the interval. Takes effect on the next tick; already-committed
 * timing is not retroactively rewritten. */
COGO_EXPORT cogo_result cogo_pacer_set_interval(cogo_pacer *p, cogo_us interval_us);

/* [ANY] Next due time (absolute). COGO_NO_DEADLINE if not scheduled. */
COGO_EXPORT cogo_us cogo_pacer_due_us(cogo_pacer *p);

/* [CORO] Sleep until the next tick, then advance. Returns COGO_OK, or
 * COGO_ECANCELED if the coroutine was canceled mid-wait.
 * If the schedule has slipped (due time already passed), it does NOT try to
 * catch up by firing a burst: `behind_us_out`, when non-NULL, receives how
 * far behind it is and the schedule is rebased to now. Burst-to-catch-up is
 * how a stalled player dumps 200 frames at once. */
COGO_EXPORT cogo_result cogo_pacer_tick(cogo_pacer *p, cogo_us *behind_us_out);

/* [ANY] Advance without sleeping (for a caller that already waited by other
 * means, e.g. driven by an audio callback). */
COGO_EXPORT cogo_result cogo_pacer_advance(cogo_pacer *p);

/* [ANY] Drop any accumulated lateness and rebase to now. */
COGO_EXPORT cogo_result cogo_pacer_rebase(cogo_pacer *p);

COGO_EXTERN_C_END

#endif /* COGO_TIMER_H */
