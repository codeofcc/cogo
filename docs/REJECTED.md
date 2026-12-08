# Deliberately not in the API

Each entry has evidence. The rule: **no feature without a caller.**
libgo's full surface is 92 files / 22,906 lines; only 6 files (288 lines)
compiled as C unchanged. The features below are the ones that survived an
audit for actual usage and had none.

---

## `co_cls` / CLS — coroutine-local storage (`cls/co_local_storage.h`, `common/any.h`, `common/anys.h`)

**Not implemented.**

- No caller. `co_cls`, `co_cls_ref`, `CLS(`, `CLS_REF(` — zero hits in `vpc/src`.
- Internally it is loaded only by `netio/unix/hook.cpp`'s `gethostbyname_r`
  path (DNS result buffering / `hostent` lifetime).
- It is the most C-hostile code in libgo: variadic templates, `typeid` /
  `type_info`, placement new, `std::any`, recursive template expansion
  (`clsRef_T<S1,S2,...>`), `Anys<T>` with `Register<T>()` returning a type
  index, and `TaskRefDefine` macros that hide a `static int idx` per type.

**Replacement when a caller appears:** a registry with an explicit integer key.

```c
/* sketch, NOT in v1 */
cogo_result cogo_task_local_register(const char *name, size_t size);
cogo_result cogo_task_local_get(int key, void **out);
```

Do not add this until something needs it. If the DNS path needs per-task
storage, a single named slot inside the fd context is enough and costs nothing.

## `co_defer` / `co_last_defer` (`defer/defer.h`, 132 lines)

**Not implemented.** Zero callers in `vpc/src`.

`co_defer [&] { ... }` is a lambda-returning macro that leans on
`__COUNTER__` for unique variable names and on a destructor to run the body.
In C the honest equivalent is `goto cleanup;` and a single cleanup label,
which is what kernel-style C code does anyway. Adding a defer DSL would add
a macro that looks like C++ while behaving unlike it.

**Replacement:** none. Use `goto`. `tests/lint_raii.sh` (planned) counts exit
paths out of critical sections so hand-written cleanup stays reviewable.

## `co_rwmutex` / `co_rmutex` / `co_wmutex` (`sync/co_rwmutex.h` → `routine_sync/shared_mutex.h`, 67 C++ features)

**Not implemented.** Zero callers in `vpc/src`.

`shared_mutex.h` is the second-densest C++ file in libgo and its
`lock_shared`/`unlock_shared` state machine uses a `-2` sentinel for a
contended transition. Untested code with a sentinel-encoded state machine is
exactly the kind of thing not to carry forward on faith.

**Replacement when a caller appears:** start with `cogo_mutex`. If a real
read-heavy workload is measured, add a shared mutex with a test that
demonstrates it beats the exclusive one. Do not port it first.

## `co_timer` as a class (`timer/timer.h`, `CoTimer`, `TimerId`, `TimerIdImpl`, `weak_ptr`)

**Replaced, not dropped.** `timer.h` exposes `cogo_timer_set` +
`cogo_timer_id` instead.

libgo's `CoTimer` owns a `shared_ptr<CoroutineTimer>` and its `TimerId` holds
a `weak_ptr` to it plus a `TimerIdImplPtr` — three layers of ownership for one
scheduled callback. `cogo_timer_id` is a plain `{id, epoch}` pair: copyable,
comparable, no lifetime to manage, and `cogo_timer_cancel()` returns 0 for a
stale id rather than needing a live handle to ask.

Also: libgo had **two** timer implementations (`RoutineSyncTimer` on
`std::mutex`/`std::condition_variable` used by rutex, and
`RoutineSyncTimerT<Mutex, ConditionVariable>` used by `CoTimer`). cogo has one
(`timer.h` §"two distinct things"), because two timer heaps in one library is
two places for a deadline bug to hide.

## `AsyncCoroutinePool` / `ConnectionPool` (`pool/`, 383 lines)

**Not implemented.** Zero callers in `vpc/src` (`CoroutinePool` grep: no hits).
`coroutine.h` includes both headers, so they are compiled into every consumer
for no reason.

A connection pool is application code, not runtime code. If needed it belongs
in a separate library that *uses* cogo.

## `co_await` (`__async_wait<T>`, thread pool)

**Not implemented.** It is already commented out in libgo's own `coroutine.h`
and `syntax_helper.h`. Zero callers. It required a thread pool
(`GetThreadPool().AsyncWait<R>`) that nothing else uses.

## `debugger` / `listener` (`debug/debugger.h`, `debug/listener.h`, 311 lines)

**Not implemented.** Zero callers in `vpc/src` (`co_debugger`: no hits).

libgo threads `CoDebugger::DebuggerBase<Task>` as a **base class of `Task`**
and `DebuggerId<Mutex>` into mutex/cond/channel, so every object carries
debug identity even in release builds. `ENABLE_DEBUGGER` guards the calls but
not the members.

cogo's replacement is the debug bitmask (`COGO_DBG_*`) plus
`cogo_set_task_name()` plus `cogo_current_yield_count()`. That is enough to
reproduce the two diagnoses that mattered:
- the hook layer being inert (`spinInWindow`-style measurement), and
- a spin-wait bug (`yield_count` ≈ 103 per frame in the video-only deadlock).

## Task affinity (`opt_affinity`, `__go_option<opt_affinity>`)

**Not implemented.** Zero callers. `TaskOpt::affinity_` is set by nothing in
`vpc/src`, and `Scheduler` never reads it into a `pthread_setaffinity_np` call
on the unix path.

## `Scheduler::UseAloneTimerThread()` as-is

**Kept but renamed** → `cogo_timer_set_alone_thread(ts, alone)`, because it
belongs on the timer set, not on the scheduler: the predecessor had
`Scheduler::TimerType` = `RoutineSyncTimer` and a `timer_` pointer *or* a
static fallback (`GetTimer()`), which is two timer sources selected at runtime.

## `co_chan` element type `std::shared_ptr<T>`

**Replaced by explicit ownership flags** (`COGO_OWN_NONE/TAKE/SHARE` +
`cogo_elem_destroy`). A C library cannot implement `shared_ptr` correctly by
accident, and "who frees this" is the question that decides whether the audio
channel leaks. The default is `COGO_OWN_NONE` — the safe default, i.e. the
channel never touches the pointee.

## `ErrnoStore` / `DebugPrint` / `Format` / `P()` (`common/util.h`, 118 C++ features)

**Not in the public API.** These are internal helpers; `std::string` return
values are not exposable across a C ABI. `cogo_strerror()` and
`cogo_netio_describe()` are the two pieces of that capability that genuinely
need to be public.

## Windows support (`netio/windows/`, 11,442 lines, incl. vendored xhook 10,087)

**Not in v1.** The predecessor's Windows coroutine layer is a separate
implementation (`context/fiber/context.h`, `CreateFiberEx`) plus a full
Winsock/select emulation layer.

Not ported because: (a) the vendored `xhook` is third-party and already
near-C, so it is a *dependency* question, not a port; (b) the fiber backend
has a different suspension model than `fcontext`, so it is a second
implementation to validate, not a translation; (c) there is no Windows test
machine here. `config.h` defines `COGO_PLATFORM_WINDOWS` and `netio.h` fails
with a clear `#error` rather than pretending.

**Update 2026-12-08: reason (c) is resolved.** A Windows ARM64 test machine
is available: MateBook E Go (Snapdragon 8cx Gen 3, Win11 Pro 23H2 22631,
`nie@192.168.0.12`, ssh). The full loop is verified end-to-end with zero
installation on the box: `zig cc -target aarch64-windows-gnu` cross-compile
on the Linux dev host → SFTP push → run over ssh. The fiber primitive was
measured on that machine (`fiber_smoke.c`, mediaserver-eval/winarm64/):
2,000,000 switches in 47.3 ms = **24 ns/switch**, FLS isolation OK,
main-scheduler round-robin OK. Reason (a) and (b) still stand; Windows stays
out of v1 unless a caller appears — but v2 now has a verified context
backend (Fibers, zero asm, covers x86/x64/arm64) and a validation harness.

If Windows matters, that is `COGO_VERSION_MAJOR` 2's job, and it should start
by keeping xhook and swapping only the reactor.

## `context/fiber/context.h` (Windows fibers)

**Not in v1**, same reason. The vendored `third_party/boost_context/src/asm/*.S`
set (36 files, 8 architectures × ELF + Mach-O) already covers Linux, Android
and macOS without any C++ at all, and was cross-assembled file-by-file to
confirm it. Windows is the only remaining gap.

---

## The one thing that must be built before any of this is trusted

**There are no tests in libgo.** No `test/`, the `tutorial/` the README
references is not in this fork, and `package.json` says
`"test": "echo \"Error: no test specified\" && exit 1"`. The probe harness
that proved the predecessor's P0 fix (`/tmp/p0probe/`, probe4 / probe11, the
`spinInWindow` judge) is now empty: 0 `.cpp`, 0 `.sh`.

Rewriting ~11,500 lines of concurrency code without a regression net does not
fail at "can I write it". It fails at "did I write it correctly", and RAII →
manual-unlock conversions fail exactly there: 54 destructors and 59
`unique_lock` sites, with 32 return paths in one `rutex.h` function relying on
automatic unlock. Those do not produce compile errors. They produce occasional
deadlocks.

So the first implementation milestone is not a feature. It is re-creating the
three measurements:
1. `spinInWindow` on a single scheduler thread → proves the hook layer is live.
2. video-only playback with no audio device → the deadlock case.
3. N=8 / 24 / 40 concurrent instances, local and throttled-network → the
   regression baseline that caught every other change.
