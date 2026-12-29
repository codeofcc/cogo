# cogo

**C11 coroutines** with a scheduler, synchronization, timers, and
coroutine-aware socket and file I/O. A clean-room successor to
[libgo](https://github.com/chaoslawful/libgo)-style coroutines, scoped to what
real callers actually use.

**Status: v1.0.0 — implemented and tested.** 165 exported functions across
the five public headers, 13,948 lines of C, and a regression net that runs on
every change.

```
include/cogo/config.h    version, errors, options, [ANY]/[CORO]/[ANY+] contract
include/cogo/cogo.h      scheduler, tasks, yield, sleep, suspend/wakeup
include/cogo/sync.h      mutex, rwmutex, cond, waitgroup, once, chan, spsc ring
include/cogo/timer.h     timer sets, cancelable deadlines, pacer
include/cogo/netio.h     reactor, fd waits, explicit socket API, libc hook layer
include/cogo/trace.h     test-only probes (compile out unless COGO_TEST_TRACE=1)
include/cogo_all.h       umbrella header: include this
src/cogo/*.c             implementation (11 files, 13,948 lines)
src/cogo/asm/*.S         vendored fcontext assembly: 24 files, 12 make/jump pairs
tests/unit/              white-box suites (6 + trace), harness in tests/testlib
tests/smoke_*.c          black-box smoke programs (9)
tests/integ/             cross-module integration (8 cases)
scripts/build.sh         multi-platform build gate (x86|arm64|windows-*|android-*|asm-check)
scripts/test_unit.sh     ASan+UBSan / TSan / trace test gate
scripts/check_headers.sh the header contract: compile, C++ consume, ABI layout
docs/API_DECISIONS.md    22 decisions and the evidence for each
docs/REJECTED.md         what was left out, and why
CMakeLists.txt           installable CMake package: cogo::cogo
NOTES.md                 dated implementation log, per milestone
```

Verify the header contract in one command: `bash scripts/check_headers.sh`.

---

## Quick start

```c
#include <cogo_all.h>

static cogo_result worker(void *ctx) {
    int n = *(int *)ctx;
    cogo_sleep_ms(100);
    printf("worker %d done\n", n);
    return COGO_OK;
}

int main(void) {
    cogo_start(0, 0, NULL);              // cores, no growth
    int ids[4] = {0, 1, 2, 3};
    cogo_waitgroup wg = COGO_WAITGROUP_INIT;
    for (int i = 0; i < 4; i++)
        cogo_waitgroup_go(&wg, worker, &ids[i]);
    cogo_waitgroup_wait(&wg);            // ids[] is still alive here
    cogo_shutdown();
    return 0;
}
```

Link `cogo::cogo` (CMake) or compile `src/cogo/*.c` plus the asm pair for the
target (see Building below).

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

The coroutine core was proven standalone first. `tests/smoke_context.c` drives
the vendored `boost_context` assembly (x86_64 SysV ELF and arm64 AAPCS ELF)
through 2,000,000 switches and checks bootstrap, handle refresh, stack
isolation, and one-way exit.

---

## API surface

**165 public functions, 1,874 lines of header** (5 exporting headers + the
`trace.h` test probe + `cogo_all.h` umbrella).

| Header | Exports | Lines | Contents |
|---|---:|---:|---|
| `config.h` | 7 | 388 | version, `cogo_result`, options, init/shutdown |
| `cogo.h` | 35 | 315 | scheduler, tasks, yield, sleep, suspend/wakeup, clock |
| `sync.h` | 64 | 469 | mutex, rwmutex, cond, waitgroup, once, chan, spsc |
| `timer.h` | 23 | 176 | timer sets, deadlines, pacer |
| `netio.h` | 36 | 424 | reactor, fd waits, explicit socket API, hook table |
| `trace.h` | 0 | 64 | `COGO_TEST_TRACE=1` white-box probes (compiled out by default) |
| `cogo_all.h` | 0 | 38 | umbrella include |

### Types

```c
/* opaque: sizeof() is impossible, by design (tests prove it) */
cogo_scheduler  cogo_chan  cogo_deadline  cogo_timer_set  cogo_pacer  cogo_spsc

/* inline blobs: static initializer, no allocation, ABI-pinned size */
cogo_mutex      COGO_MUTEX_INIT       /* 64 B */
cogo_cond       COGO_COND_INIT        /* 64 B */
cogo_waitgroup  COGO_WAITGROUP_INIT   /* 48 B */
cogo_once       COGO_ONCE_INIT        /*  8 B */
cogo_rwmutex    COGO_RWMUTEX_INIT     /* 64 B */

/* values */
cogo_result  cogo_us  cogo_ms  cogo_id  cogo_options  cogo_go_opts
cogo_suspend_token  cogo_timer_id  cogo_io_event  cogo_libc_hooks
```

Blob sizes are `==` assertions in the headers (`COGO_STATIC_ASSERT`), so an
implementation that outgrows one fails to compile; `tests/abi_check.c`
re-checks every layout claim at runtime. Changing a blob size is a
`COGO_VERSION_MAJOR` bump.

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
`cogo_netio_describe()` reports what actually got installed and which libc
aliases resolved.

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

## Platforms

| Platform | Reactor / I/O backend | Status |
|---|---|---|
| Linux x64 | epoll + libc hooks + io_uring file hooks (kernel 5.1+) | supported, tested |
| Linux arm64 (glibc) | same | supported, tested on board |
| Windows x64 | IOCP (net + files + timers on one hub); no libc hooks | supported, tested |
| Windows arm64 | same as x64 | supported, tested |
| Android arm64/x64 | epoll (bionic); FILE hooks `EUNSUPPORTED` | build-verified only (NDK, API 24+) |
| macOS / FreeBSD | — | not supported: platform macros exist, no reactor backend |

Platform × compiler matrix (last full run 12-17, on the 155-case baseline):

| Platform | Compilers | White-box (6 suites) |
|---|---|---:|
| Linux x64 | gcc 15.2, clang 21.1.8 | 155 cases / 2092 checks |
| Linux arm64 (Firefly board) | gcc 9.2.1 cross, clang 21 cross | 155 / 2092 |
| Windows x64 | MSVC 14.44, MinGW-w64 gcc 8.1, zig cc | 151 / 2062 |
| Windows arm64 | zig cc | 151 / 2062 |

Windows runs 4 fewer netio cases (POSIX-only) and 1 fewer integ case. The
current source (after 9987aa6) has been re-run on Linux x64 only — 159 cases /
2154 checks; the Windows and arm64 rows have not been re-run since.

Windows specifics: `cogo_hook_install(COGO_HOOK_TARGET_NET)` returns
`EUNSUPPORTED` (there is no preload) — use the explicit `cogo_net_*` API;
`COGO_HOOK_TARGET_FILE` installs the IOCP file hooks. One process-wide IOCP
hub hosts net, file and timer completions (docs/API_DECISIONS.md §22).

Linux specifics: one shared epoll reactor; the io_uring ring fd and timerfd
are tagged sources on reactor 0; a `min == max == 1` pool creates no
dispatcher thread (§21).

---

## Building

`scripts/build.sh` is the canonical multi-platform gate:

```sh
bash scripts/build.sh x86          # native: clang, all 9 smokes + stress + diag
bash scripts/build.sh arm64        # cross, static, for the Firefly board
bash scripts/build.sh windows-x64  # zig cc, mingw-w64 crt
bash scripts/build.sh windows-arm64
bash scripts/build.sh android-arm64   # or android-x64 (NDK; build-verify only)
bash scripts/build.sh asm-check    # assemble all 24 vendored .S files
bash scripts/build.sh x86 bench    # also build build/bench_switch
```

CMake (installable package, `cogo::cogo`, public headers only under
`include/`; `src/` stays a private include path):

```sh
cmake -S . -B build-cmake -DCOGO_BUILD_TESTS=ON && cmake --build build-cmake
cmake --install build-cmake        # installs cogo::cogo + find_package config
```

## Testing

```sh
bash scripts/check_headers.sh      # strict compile, C++ consume, negative sizeof, abi_check
bash scripts/test_unit.sh          # 6 suites, ASan+UBSan (the gate after a change)
bash scripts/test_unit.sh --trace  # + unit_trace: 7 suites with COGO_TEST_TRACE=1
bash scripts/test_unit.sh --tsan   # ThreadSanitizer pass
bash scripts/test_unit.sh --filter rendezvous
```

Measured on the current source (Linux x64, clang 21.1.8):

- `test_unit.sh` — **159 cases / 2154 checks**, 0 failed
  (sched 31/553, chan 30/490, sync 32/302, timer 20/377, netio 25/259,
  boundary 21/173)
- `test_unit.sh --trace` — **163 / 2202**, 0 failed (adds unit_trace 4/48)
- `tests/integ/integ_core.c` — 8 cases / 229 checks
- `check_headers.sh` — ALL HEADER CONTRACT CHECKS PASSED
- `build.sh x86` + all nine smokes — pass (`smoke_fs_hook` prints
  ALL PASSED)

TSan note: the TSan build forces one scheduler worker
(`COGO_TSAN` in `scheduler.c`), and `wb_dispatcher_grows_to_max_threads`
is expected to fail there because growing the pool is exactly what the
TSan build disables. It is a known TSan-only limitation, not a regression.

Two test documents, kept in the repo: `tests/unit/README.md` (case → contract
index) and `tests/unit/WHITEBOX.md` (function → case coverage, gaps, matrix).
`bench/HISTORY.md` has the benchmark record.

## Decisions

`docs/API_DECISIONS.md` has 22 numbered decisions with their evidence;
`docs/REJECTED.md` records what was left out, and why.

What was open at header-review time is now closed: blob sizes are asserted
(64/64/48/8/64 B), `cogo_chan` elements are fixed-size copies capped at
`COGO_CHAN_MAX_ELEM` (256) with `COGO_OWN_NONE/TAKE/SHARE`, `cogo_fd_wait`
keeps one waiter per (fd, event set) → `COGO_EBUSY` (§12), `cogo_pacer`
refuses to burst-catch-up (§15), `cogo_spawn_thread` is implemented, and
Windows is supported (§22).

Not ported from libgo (no callers): `co_defer`, `debugger` / `listener`,
async coroutine pool, connection pool, `co_await`, task affinity.
Coroutine-local storage (`cogo_cls_get/set`) and `cogo_rwmutex` were added
after m10 because callers appeared.
