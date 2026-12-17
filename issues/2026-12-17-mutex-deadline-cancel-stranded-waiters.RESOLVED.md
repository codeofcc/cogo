# sync: mutex lock_until timeout/cancel could strand queued waiters

- Date: 2026-12-17
- Component: src/cogo/sync.c (`cogo_mutex_lock_until`, `mux_pass_baton`)
- Severity: hang (shutdown stall under churn)
- Status: FIXED same day

## Discovery

High-concurrency `smoke_sync` mutex wait churn (blocking waiters + lock_for
deadlines + cancel) intermittently hit `FAIL: mutex wait churn finished every
round` and timed out (process killed after 12s); 800 parallel runs reproduced
13 times. A concurrent repro showed the lock free with WAITER bits/queue still
present and all workers parked.

## Root cause

1. `mux_release_wake_locked` pops the FIFO head ungranted and clears LOCKED:
   the woken head is expected to re-race as baton holder. If that waiter wakes
   via cancel or its deadline timer and returns without touching the lock,
   other waiters behind it are never woken (lock free, queue non-empty).
2. `cogo_mutex_lock_until` timer-arm failure (`cogo_timer_arm_wake` returns
   id 0) unlinked the waiter while holding `mi->mu` and returned COGO_ERROR.
   If an unlock had already popped/granted the waiter, the grant was lost; if
   it was the ungranted head, the queue was stranded the same way.

## Fix

- Added `mux_pass_baton(mi)`: under `mi->mu`, if LOCKED is clear and waiters
  exist, run `mux_release_wake_locked` to wake the next head / OS waiters and
  post OS wakes after dropping `mi->mu`. Called on lock_until timeout and
  cancel returns.
- Timer-arm failure path now checks `w.granted` (handoff the granted lock via
  `mux_handoff_locked`) or passes the baton via `mux_release_wake_locked` if
  still head and lock free.
- Documented baton-handoff contract next to `mux_pass_baton`.

## Verification

Post-fix gcc x86_64 `smoke_sync` 640 parallel runs = 0 failures; clean ASan
60/60; all Linux/arm64/Windows x64 matrices green.
