# sync: slot_lazy_init built two impls for one static blob (split-brain)

- Date: 2026-12-17
- Component: src/cogo/sync.c (`slot_lazy_init`)
- Severity: correctness / hang (mutex and cond observed two different impls)
- Status: FIXED same day

## Discovery

High-concurrency `smoke_sync` waiter-chain churn (16 parallel processes x 60-120
runs) surfaced intermittent `DBG cond_wait EPERM` with `state=1 owner_task=<other
task>`, plus `cwc diagnosis ... codes 7 9 0 ...`. Event-ring instrumentation showed
the waiter had never crossed the mutex lock transition under the impl the owner
held, and `cogo_mutex_unlock` trusted `owner_task==0` during slow releases 88/640
times. Root cause: the same static blob had been initialized twice, yielding two
`mux_impl`s; a task locked through impl A and called `cond_wait`/`unlock` against
impl B.

## Root cause

Old protocol used `_cogo_storage[1]` (slot) as the CAS gate and published
`slot=impl` with a relaxed store before `hdr(MAGIC)` with a release store. A
second thread could read `hdr != MAGIC` while the builder had already stored
`slot=impl`, classify the blob as garbage, overwrite `slot=SLOT_BUSY`, and build
a second impl. The window is tiny but reproducible under preemption.

## Fix

- Use `_cogo_storage[0]` (hdr) as the single init state machine and single CAS
  gate: MAGIC (built), SLOT_BUSY (builder owns init), anything else (unbuilt /
  garbage takeover).
- Builder writes `slot = impl` (relaxed), then publishes `hdr = MAGIC` with
  release; readers acquire-load hdr then relaxed-load slot.
- All sync object types (mutex/cond/waitgroup/rwmutex) share this helper.
- Added the protocol rationale and invariant #5 comment at top of sync.c.

## Verification

Clean build (no debug scaffolding) gcc x86_64: `smoke_sync` 640 parallel runs
(16 workers) = 0 failures; `smoke_chan` 800 parallel runs = 0 failures; ASan+UBSan
`smoke_sync` 60/60 and `smoke_chan` 80/80 = 0 failures. Linux x64 gcc/clang,
arm64 gcc/clang on Firefly board, and Windows x64 msvc/mingw/zig matrices all
green.
