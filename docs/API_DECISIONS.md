# API decisions and their evidence

Every non-obvious choice, and what it came from. If a decision here is wrong,
the fix is a header change — that is the point of writing headers first.

---

## 1. Opaque handles vs. inline blobs

Two object styles, chosen per object, not by taste:

| Style | Used for | Why |
|---|---|---|
| **Inline blob** (fixed-size struct, static initializer, no allocation) | `cogo_mutex`, `cogo_cond`, `cogo_waitgroup`, `cogo_once` | In every real caller these are file-scope globals or members of a bigger object. vpc has `static co_mutex _mtx;` at file scope and `co_mutex mtx_; co_condition_variable cv_;` as members of `WaitGroup`. A `create()`/`destroy()` pair for a mutex would add an allocation and a failure path to code that currently cannot fail. |
| **Opaque pointer** (`sizeof` impossible) | `cogo_chan`, `cogo_scheduler`, `cogo_deadline`, `cogo_timer_set`, `cogo_pacer`, `cogo_spsc` | These have variable internals (channel buffer, reactor registration, timer heap). Pinning their size would be a lie. `tests/opacity.c` proves callers cannot `sizeof` them. |

**The risk of inline blobs** is real and is called out in `sync.h`: the blob
size is an ABI promise. Growing the implementation past 64 bytes for
`cogo_mutex` requires a `COGO_VERSION_MAJOR` bump, because a consumer compiled
against 64 bytes would silently overflow. `tests/abi_check.c` asserts the
lower bounds so an implementation that outgrows the blob fails to compile.

## 2. No closures. `fn + void *ctx`, and the lifetime rule spelled out

`std::function` is the spine of libgo's API (`Task::fn_`,
`Scheduler::CreateTask`, `Processer::Wakeup`, `WaitGroup::Go`). C has no
capture, so the API is `cogo_task_fn(void *ctx)` everywhere.

This is where a port actually breaks, so the header states the two rules
instead of leaving it to the reader:
1. `ctx` points at something long-lived (a player, a connection) — fine.
2. `ctx` points at a local of the submitter — the submitter must not return
   before the task finishes, and `cogo_waitgroup_wait()` is the tool for that.

libgo hid the same hazard behind lambda captures that outlived their scope;
here it is visible at every call site.

**Measured in favour of this:** all 9 lambda capture sites in vpc
(`play.cpp:21,87`, `video.cpp:10,19`, `audio.cpp:19,81`, `decoder.cpp:33`,
`waitgroup.cpp:73,81`) capture exactly one thing — `this`. So the C form is a
near-mechanical translation, not a redesign.

## 3. `[ANY]` / `[CORO]` / `[ANY+]` tags on every function

libgo does not document this, and it is the single easiest way to deadlock:
`Processer::Suspend()` from a non-coroutine thread is not the same operation
as from a coroutine, and `co_sleep` is a macro for `usleep` whose coroutine
safety comes entirely from the hook layer.

`[ANY+]` exists specifically because **the SDL audio callback is a real OS
thread with no coroutine** (`audio.cpp` `_audioCallback`) and it must be able
to take the same lock a coroutine holds. Any `cogo_mutex` that only worked for
coroutines would be unusable there. This is a hard requirement, not a
convenience.

## 4. `cogo_sleep_ms()` is a function, not a `usleep()` macro

libgo: `#define co_sleep(ms) usleep(1000 * ms)`. It only suspends coroutines
because `hook.cpp` replaces `usleep` with `Processer::Suspend`. If the hook
layer is not compiled in, `co_sleep` silently blocks the scheduler thread —
and the predecessor's Linux build shipped in exactly that state for a long
time because `netio/unix/*.cpp` was never added to the build at all.

cogo implements sleep on its own timer. It is correct with hooks on or off.
12 call sites in vpc depend on this (`play.cpp:165,171`, `video.cpp:12,58,78`,
`audio.cpp:22,145,157,213,226`, `decoder.cpp:38,77`).

## 5. Time is `int64_t` microseconds on CLOCK_MONOTONIC. No wall clock anywhere.

Measured, not assumed: on Linux under libstdc++, `std::chrono::high_resolution_clock`
**is** `system_clock` (`is_steady == 0`). The predecessor's
`clocksync.cpp getCurrentTime()` used it, i.e. it used wall-clock time, and NTP
correction moves playback. `av_gettime_relative()` does use `CLOCK_MONOTONIC`
(`libavutil/time.c:56-70`), so ffmpeg was right and the player layer was not.

Consequences in the API: `cogo_us` everywhere, `cogo_now_us()` as the only
clock, and `COGO_NO_DEADLINE == -1` is unambiguous only because a monotonic
clock is never negative — asserted in `abi_check.c` and re-checked at runtime.

## 6. Channels: capacity 0 means RENDEZVOUS, not "queue of size 0"

Verified in `routine_sync/channel.h`: `ChannelImpl::push/pop` dispatch on
`if (cap_)`. The `cap_ == 0` path uses `pushQ_`/`popQ_` pointer handoff
(`push_impl_with_signal`), copying the value directly from pusher to popper
while both are parked. The `cap_ > 0` path is a `std::deque` FIFO
(`push_impl_with_cap`).

This matters because vpc's channel is `const co_chan<std::shared_ptr<IMessage>> _audioChan`
(`audio.cpp:11`) — **default capacity, so rendezvous**, not a queue. A C
implementation that modelled capacity 0 as "unbuffered-but-queue-like" would
have different blocking behaviour and the audio message broadcast
(`audio.cpp:249-250` `while (_audioChan.try_pop(msg))`) would behave differently.
`sync.h` documents both shapes and `cogo_chan_drain()` exists to serve that
drain-loop shape directly.

## 7. Condition variables require the mutex (pthread shape)

`cogo_cond_wait(c, m)` — you must hold `m`. Not ceremony: it is what prevents
the lost wakeup. vpc's own `waitgroup.cpp:38` records this lesson in a comment:
*"持锁可以避免 lost wakeup 问题（libgo 的 co_condition_variable 行为可能与 std 不同）"*
— it had to notify under the lock to work.

cogo makes the mutex a required argument so the mistake cannot be written.

## 8. `cogo_waitgroup_go()` is a first-class function

`WaitGroup::Go()` is the hottest pattern in the source codebase: `play.cpp:21`,
`video.cpp:19`, `audio.cpp:81`, `decoder.cpp:32`. Its C++ implementation needs a
destructor-based guard to guarantee `Done()` on every exit path
(`waitgroup.cpp` `struct Guard { ~Guard(){ _wg->Done(); } }`). C has no
destructors, so if this were left to callers, every caller would hand-roll a
different, subtly wrong version. The library does it once.

Also fixed here: libgo's counter-underflow path threw *after* already
corrupting the counter, and its own comment notes that a concurrent rollback
made it worse. `cogo_waitgroup_add` validates first and leaves the counter
unchanged on `COGO_EINVAL`.

## 9. No exceptions. `cogo_result` + `cogo_last_error()`.

22 `throw` sites in libgo plus `Task::eptr_` and `processer.cpp:167`
`rethrow_exception` (carrying a coroutine's exception back to the scheduler
thread). There is no faithful C translation of that, and pretending otherwise
produces a library that silently swallows errors.

Instead: every fallible call returns `cogo_result`; `cogo_last_error()` gives a
thread-local explanation (this is what `cogo_go()` returning `0` refers to);
task-body faults go through `options.fault_policy` / `fault_hook`. The stated
rule — *a non-OK return does not mutate the object* — is what makes the code
auditable without unwinding.

## 10. Netio stays a real layer, and hooking stays available

Not optional for a media player: ffmpeg calls `recv`/`read`/`poll` inside
`avformat`/`avcodec`. Explicit APIs alone would still block a scheduler thread
inside `avformat_open_input()` and stall every other player on that thread.

Evidence for how much the hook layer matters, from the predecessor's
measurements on a single scheduler thread:
- hooks compiled in: `spinInWindow = 20391328` (the coroutine kept running
  while a socket read was pending)
- hooks compiled out: `spinInWindow = 0` (the thread was stuck in the syscall)
- ffmpeg reading a throttled HTTP MPEG-TS: `tick = 71359760` with hooks,
  `tick = 1` without.

Two design fixes carried from the predecessor's bugs:
- **Hook mode is explicit** (`COGO_HOOK_AUTO/DYNAMIC/STATIC/NONE`). The
  predecessor detected "static link" as `BUILD_SHARED_LIBS == "OFF"` **or**
  `CMAKE_EXE_LINKER_FLAGS MATCHES "-static"`. The first is unrelated to libc
  linkage, and the second is a *substring* match that the NDK's always-present
  `-static-libstdc++` satisfied — so Android builds were misclassified and
  `static_hook.cpp` was compiled in, referencing 23 symbols bionic's `libc.a`
  does not provide.
- **`cogo_netio_get_hooks()` / `cogo_netio_hook_active(name)`** exist so a test
  can distinguish "the reactor is broken" from "the hook was never installed".
  That ambiguity is what hid the broken Linux build.

## 11. `ioctl()` prototype is platform-conditional

glibc: `int ioctl(int, unsigned long, ...)`; bionic: `int ioctl(int, int, ...)`.
Getting this wrong is a hard `conflicting types for 'ioctl'` error on Android —
it is exactly the error the predecessor hit once `netio/unix` was compiled at
all. `netio.h` branches on `__ANDROID__`, and `abi_check.c` includes
`<sys/ioctl.h>` alongside it to prove they do not conflict.

## 12. One waiter per (fd, event set) — `COGO_EBUSY`

libgo's `Reactor::AddEvent(fd, addEvent, promiseEvent)` cannot promise which of
two parked coroutines kernel data belongs to. Rather than leaving that as a
latent race, `cogo_fd_wait` returns `COGO_EBUSY`. Two readers need two fds or a
dispatcher coroutine.

## 13. Deadlines are cancelable objects (`cogo_deadline`)

libgo had no way to cancel a parked read except by closing the fd and hoping
the waiter noticed. `cogo_deadline_cancel()` wakes every attached wait with
`COGO_ECANCELED`, and `cogo_fd_set_deadline()` extends that to **hooked libc
calls made by third-party code** — which is what makes "abort this stuck HTTP
read" work for ffmpeg, a library you cannot edit.

## 14. Reactor thread count is a measurable knob, not a "fix"

The predecessor hard-coded 1 (`netio/unix/reactor.cpp: InitializeReactorCount(1)`)
and raising it to 8 measured almost no end-to-end gain at 24 concurrent network
players (`N=24: 8 → 12 instances producing frames`). `cogo_options.reactor_count`
exists so this can be measured again, and its documentation says explicitly:
treat raising it as an experiment, not a fix.

## 15. `cogo_pacer` — and it refuses to burst-catch-up

A stalled player that "catches up" dumps 200 frames at once. `cogo_pacer_tick`
reports lateness in `behind_us_out` and rebases to now instead of firing a
burst. This is the pacing bug the predecessor's clock work hit from the other
direction (video-only deadlock: 1 frame in 1.5 s), where `delay = pts diff`
never terminated because the clock was only advanced *after* the wait.

## 16. `cogo_spsc` replaces the audioringbuffer

The SDL audio callback must never park and never block. The predecessor used a
mutex-protected ring buffer for exactly this, and had **two copies of
`audioringbuffer.h`** (one in `vpc/src`, one in `ffi/src`) — a duplication that
is its own bug source. `cogo_spsc` is one implementation, lock-free, and the
single-producer/single-consumer requirement is part of the API contract rather
than a comment.

## 17. `COGO_VERSION` is checked at compile time *and* runtime

`cogo_version()` exists as a function so an FFI binding (Dart `dart:ffi`,
Python ctypes) — which cannot see the header — can still verify it is bound to
the library it expects. This project's whole reason to exist is a clean C ABI,
so version checking must be reachable from outside C.

## 18. Blob sizes are `==` in the header, `>=` in the test

`sync.h` asserts exactness (`sizeof(cogo_mutex) == 64`) because it is *declaring*
the ABI. `abi_check.c` asserts `>= 48` because it is *checking* that the
implementation fits. Same fact, two different purposes, deliberately not
duplicated.

## 19. Check policy is layered, not uniform — hot paths are `[RAW]`

Uniform null-checking was tried and rejected: every check swallows the
evidence. A bad pointer passed to a checked API becomes `COGO_EINVAL`, the
caller ignores the return, and the fault surfaces several steps later — a
hang, a corrupt queue, a wrong value — far from its cause, at 3 a.m. The fix
is to let it crash *now*, at the call site, with the offender's stack in the
core. A crash is a high-priority, one-and-done bug: fix it and it is gone.
Defensive checking is how bugs survive forever.

Policy:

- **Data plane (chan/spsc per-message entry points): no checks.** `[RAW]` in
  the header. `cogo_chan_push(NULL, x)` faults; that is the diagnosis. This
  also removes a predictable branch and a store-to-`last_error` from every
  message.
- **Management plane (create/destroy/close/init/start/stop): checks stay.**
  Once per object, error code is the cheapest diagnosis there.
- **Semantic returns are features, not checks**: `EAGAIN` (rendezvous try),
  `ECLOSED`, `EPERM` (suspend off-scheduler), `ETIMEDOUT`, `EBADSTATE`
  (rwm_destroy non-idle), `EINVAL` for out-of-domain *values* (negative
  waitgroup delta, `elem_size > MAX`), stale-id no-ops. They encode the
  contract; they never encode "you passed NULL".

Unit `tests/unit/unit_boundary.c` asserts the contract, both ways: in-domain
values get their documented codes (`b_*`), and the raw data plane *must*
fault on bad pointers (`c_*`, fork-based).
