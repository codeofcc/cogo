# sync: cogo_cond_wait cancel return must hold the mutex

- Date: 2026-12-17
- Component: src/cogo/sync.c (`cogo_cond_wait`, `cogo_mutex_lock_retake`)
- Severity: contract violation -> EPERM / lock leak in callers
- Status: FIXED same day

## Discovery

Waiter-chain churn returned unexpected codes `7 9 0 0 0` / `9` from
`cogo_cond_wait` and callers saw `cogo_mutex_unlock` EPERM. Header contract only
said "ECANCELED if coroutine was canceled while parked"; the implementation
returned ECANCELED from the re-lock step while not holding the mutex, so the
caller's unconditional unlock failed, or the mutex was left in a half-granted
state during cancel/failed-lock races.

## Fix

- Documented in include/cogo/sync.h that on BOTH COGO_OK and COGO_ECANCELED the
  mutex is held on return (caller unlocks in either case).
- Added internal `cogo_mutex_lock_retake()` -> `mux_lock_impl(m, honor_cancel=0)`
  which ignores task cancellation so cond_wait always re-acquires the mutex;
  cond_wait then reports COGO_ECANCELED with the mutex held.
- Public `cogo_mutex_lock()` uses `mux_lock_impl(m, 1)`; an already-granted
  canceled waiter hands the lock on instead of leaking it.

## Verification

`smoke_sync` waiter-chain churn now only observes OK/ECANCELED and never
EPERM; 640 parallel gcc + 60 ASan runs = 0 failures; unit_sync 31/277 includes
W-12 cond wait canceled contract; all platform matrices green.
