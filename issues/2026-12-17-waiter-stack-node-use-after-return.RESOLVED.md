# sync: wake walks read waiter stack nodes after the waiter could return (ASan)

- Date: 2026-12-17
- Component: src/cogo/sync.c (cond notify_all, waitgroup wake, rwmutex wake chain, once)
- Severity: use-after-return / memory corruption
- Status: FIXED same day

## Discovery

ASan caught `stack-use-after-return` in `rwm_wake_chain` (sync.c old line 1995):
a batch-granted reader/writer stack node was read while walking the wake chain.
The same pattern existed in cond notify_all, waitgroup zero, and once completion.

## Root cause

Waiter nodes live on the coroutine's stack. The old rule "copy `next` before
calling `cogo_wakeup_now()` with the lock released" protects only the walk
pointer, not the node itself: a waiter woken early by cancel can resume, return
from the wait function, and tear down its stack frame before the notifier walks
to its node. Lock-protected notification must keep the lock until every node has
been woken because every waiter re-acquires that lock after suspend before it
may return.

## Fix

- cond notify_all: walk and wake the detached chain while holding `ci->mu`.
- cond notify_one: copy token under lock, wake after unlock (single node only).
- cond_wait: always reconcile under `ci->mu` after suspend (even when granted),
  and `cogo_mutex_lock_retake()` keeps the mutex held even if canceled.
- waitgroup zero: `wg_wake_zero` wakes chain before unlocking `w->mu`.
- rwmutex: `rwm_wake_chain` called under `r->mu` on all release/cancel paths.
- once completion: added `cogo_wakeup_now_locked()` (body without g_lock take;
  scheduler.c) and wakes waiters while g_lock is held; OS cv broadcast also
  under g_lock.
- Documented invariant 4b in sync.c.

## Verification

Clean ASan+UBSan `smoke_sync` 60 parallel runs, `smoke_chan` 80 runs, all unit
suites (155 cases / 2092 checks, trace 159 / 2140) green; gcc/clang Linux x64,
arm64 board, Windows x64 msvc/mingw/zig matrices green.
