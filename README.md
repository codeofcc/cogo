# cogo

General-purpose **C11 coroutines** with coroutine-aware socket I/O.
Clean-room successor to [libgo](https://github.com/chaoslawful/libgo)-style
coroutines, scoped to what real callers actually use.

**Status: headers only. API under review. No implementation yet.**

```
include/cogo/config.h    version, errors, options, [ANY]/[CORO] contract
include/cogo/cogo.h      scheduler, tasks, yield, sleep, suspend/wakeup
include/cogo/sync.h      mutex, cond, waitgroup, once, chan, spsc ring
include/cogo/timer.h     timers, cancelable deadlines, pacer
include/cogo/netio.h     reactor, hooked libc I/O, fd waits
include/cogo_all.h       umbrella: include this
tests/abi_check.c        every layout claim in the headers, verified
tests/consumer_cpp.cpp   a C++20 consumer using the headers unmodified
scripts/check_headers.sh one command: does the API hold up?
docs/API_DECISIONS.md    18 decisions and the evidence for each
docs/REJECTED.md         what was left out, and why
```

Verify: `bash scripts/check_headers.sh`

---

## Why a new project instead of porting libgo

Measured against the real tree (92 files / 22,906 lines):

- **6 of 91 files (288 lines) compile as C unchanged.** 85 files / 22,695 lines
  need rewriting. So "port libgo" is really "write a new library".
- **Callers use a tiny fraction of libgo.** `co_sleep`, `goStart`, `co_mutex`,
  `co_condition_variable`, one `co_chan`, `WaitGroup::Go` ×3, plus the implicit
  hook layer. `co_cls`, `co_defer`, `co_rwmutex`, `co_timer`, `co_await`,
  `debugger`, both pools, affinity: **zero callers**.
- The hard part is not coroutines. It is closures (19 `std::function`), RAII
  (54 destructors, 59 `unique_lock`), and exceptions (22 `throw` +
  `rethrow_exception`). A port inherits all of it; a rewrite chooses a
  different, C-shaped answer for each — and `docs/` records which answer.

The coroutine core itself was already proven in pure C: vendored
`boost_context` assembly + `clang -std=gnu17` with zero C++ reproduced the
full round-trip, including the two ABI traps that took a debugging session to
find in the predecessor. See `docs/PROVEN.md`.

---

## API surface

**148 public functions, 5 headers, 1,379 lines of header.**

| Header | Exports | Contents |
|---|---:|---|
| `config.h` | 9 | version, `cogo_result`, options, init/shutdown |
| `cogo.h` | 29 | scheduler, tasks, yield, sleep, suspend/wakeup, clock |
| `sync.h` | 55 | mutex, cond, waitgroup, once, chan, spsc |
| `timer.h` | 23 | timer sets, deadlines, pacer |
| `netio.h` | 32 | reactor, hooked libc calls, fd waits, hook table |

### Types

```c
/* opaque: sizeof() is impossible, by design (tests prove it) */
cogo_scheduler  cogo_chan  cogo_deadline  cogo_timer_set  cogo_pacer  cogo_spsc

/* inline blobs: static initializer, no allocation, ABI-pinned size */
cogo_mutex      COGO_MUTEX_INIT       /* 64 B */
cogo_cond       COGO_COND_INIT        /* 64 B */
cogo_waitgroup  COGO_WAITGROUP_INIT   /* 48 B */
cogo_once       COGO_ONCE_INIT        /*  8 B */

/* values */
cogo_result  cogo_us  cogo_ms  cogo_id  cogo_options  cogo_go_opts
cogo_suspend_token  cogo_timer_id  cogo_io_event  cogo_libc_hooks
```

### Enabling hooks

Hooks are opt-in and selected by a bitmask target (`0` = none, `2` = network,
`4` = file, `6` = both):

```c
#include "cogo/cogo.h"
#include "cogo/netio.h"

cogo_hook_install(COGO_HOOK_TARGET_NET);  /* POSIX: libc socket/poll hooks */
cogo_hook_install(COGO_HOOK_TARGET_FILE); /* Linux: io_uring file hooks; Windows: IOCP */
/* COGO_HOOK_TARGET_ALL (6) asks for both; returns EUNSUPPORTED when the
 * requested backend is unavailable on this platform, including Linux kernels
 * without io_uring (5.1+). */
cogo_hook_install(COGO_HOOK_TARGET_NONE); /* explicit API only */
```

`cogo_hook_install(target)` is process-wide, idempotent and must be called before
starting coroutines/I/O. `cogo_netio_uninstall()` detaches the hooks.

### The calling-context contract

Every function is tagged. This is the main way to get a port wrong.

| Tag | Meaning |
|---|---|
| `[ANY]` | Safe from any OS thread. **Never suspends.** |
| `[CORO]` | Must be called from a coroutine. May suspend it. |
| `[ANY+]` | Safe anywhere **and** suspends correctly in both worlds: coroutine → suspends the coroutine; plain thread → blocks the thread. |

`[ANY+]` exists because the SDL audio callback is a real OS thread that must
take the same lock a coroutine holds. Non-negotiable for a media player.

---

## Design positions worth reading before reviewing

1. **No closures.** `cogo_task_fn(void *ctx)` everywhere, with the two
   `ctx` lifetime rules written into the header. All 9 lambda capture sites in
   the originating codebase capture only `this`, so translation is mechanical.
2. **No exceptions.** `cogo_result` + `cogo_last_error()`. Rule: a non-OK
   return does not mutate the object.
3. **Monotonic time only.** `int64_t` microseconds, `CLOCK_MONOTONIC`. No
   wall clock anywhere — measured fact: `high_resolution_clock` on Linux *is*
   `system_clock` (`is_steady == 0`).
4. **`capacity == 0` channels are rendezvous, not queues.** Verified against
   libgo's `if (cap_)` dispatch. The originating codebase's channel is
   default-capacity, i.e. rendezvous.
5. **`cogo_sleep_ms()` is a function on the library's own timer**, not a
   `usleep()` macro that only works if the hook layer happens to be compiled in.
6. **Netio is not optional**, because ffmpeg blocks inside `recv`/`read`/`poll`
   and no explicit-API-only design can rescue a scheduler thread from that.
   Hook target is explicit (`cogo_hook_install(COGO_HOOK_TARGET_NONE/ NET/ FILE/ ALL)`) — the predecessor's static-link heuristic misclassified Android and shipped a broken build.
7. **Every wait has a cancelable deadline** (`cogo_deadline`), including for
   hooked libc calls made by third-party code you cannot edit.
8. **One waiter per (fd, event set)** → `COGO_EBUSY`. A reactor cannot promise
   which parked coroutine kernel data belongs to.
9. **Crash as the error-handling strategy.** A C/C++ program gets more stable
   by *using* crashes, not by surviving them: a crash is by definition a
   high-severity, high-priority bug — fix it and it is gone forever.
   Defensive checks that silently swallow bad pointers hide those bugs: the
   fault surfaces several steps later (a wrong error code, a corrupt queue,
   a hang), far from its cause, and never gets fixed. So:
   - **Hot paths (chan/spsc data plane) do no pointer checks.** Passing NULL
     or a destroyed object faults immediately at the call site — the crash
     *is* the diagnosis. This also removes a predictable branch from every
     message send/receive.
   - **Management-plane APIs (create/destroy/close/init/start) keep checks**
     and return error codes, because they run once per object, not per
     message, and there an error code is the cheapest diagnosis.
   - Semantic results (`EAGAIN`, `ECLOSED`, `EPERM`, `ETIMEDOUT`, `EINVAL`
     for out-of-domain *values*) are features, not defensiveness; they stay.
   Header comments mark hot-path entry points `[RAW]`: *caller must ensure
   the arguments are valid; invalid pointers fault by design.*

---

## Known open questions (deliberately unresolved)

- **Blob sizes.** 64 B for mutex/cond is a guess until the implementation
  exists. If it needs more, `COGO_VERSION_MAJOR` must bump — that is a real
  cost of inline blobs. Alternative: make them opaque and pay an allocation per
  mutex. **Needs your call.**
- **`cogo_chan` element copying.** Fixed `elem_size`, copied by value, with
  explicit ownership flags. Alternative: `void *` payloads only. Value copying
  is safer but forces `COGO_OWN_*` semantics that callers must understand.
- **`cogo_fd_wait` refusing two waiters.** Could be relaxed to "one waiter per
  (fd, direction)" which is enough for a reader + a writer on one socket.
  Current form is stricter than necessary.
- **`cogo_pacer`'s no-burst policy.** Correct for video, probably wrong for
  audio, which *wants* to catch up. May need a policy flag.
- **`cogo_spawn_thread()`** is in the API but has no design yet. It exists
  because some third-party blocking calls cannot be suspended. Might belong in
  v2.
- **Windows.** Excluded from v1 (`netio/windows` is 11,442 lines including
  vendored xhook). If it matters, say so now — it changes the reactor
  abstraction, not just adds a backend.

## Prerequisite for implementation

The predecessor has **no tests**: no `test/`, and its `package.json` says
`"test": "echo \"Error: no test specified\" && exit 1"`. The probe harness that
validated its P0 fix is gone. RAII → manual-unlock conversions (54 destructors,
59 `unique_lock` sites, 32 return paths in one `rutex.h` function) do not fail
at compile time; they fail as occasional deadlocks.

**First implementation milestone is the regression net, not a feature:**
1. single-scheduler-thread hook-liveness measurement,
2. video-only no-audio-device case,
3. N=8 / 24 / 40 concurrent instances, local and throttled network.
