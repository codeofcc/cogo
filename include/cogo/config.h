/*
 * cogo - general-purpose C coroutines (clean-room successor to libgo)
 *
 * cogo/config.h - version, export macros, error codes, options.
 *
 * Language floor: C11.  Consumable from C++ unchanged (every public symbol
 * is declared inside extern "C").
 */
#ifndef COGO_CONFIG_H
#define COGO_CONFIG_H

/* nanosleep/CLOCK_MONOTONIC are hidden under -std=c11 (strict ANSI) unless
 * _POSIX_C_SOURCE >= 199309L is defined before <time.h> is FIRST included.
 * config.h is the root of every cogo header chain (public cogo.h/sync.h and
 * internal internal.h/os.h), so this is the earliest reliable point: a TU
 * that includes sync.h before internal.h must already have the feature macro
 * set when time.h is pulled in further down the chain. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
/* 200809L: nanosleep/CLOCK_MONOTONIC (199309) plus pthread_mutexattr_
 * settype (200112) used by sync.c's adaptive mutex init. */
#define _POSIX_C_SOURCE 200809L
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/* Language / attribute compatibility                                   */
/* ------------------------------------------------------------------ */

#if defined(__cplusplus)
#  define COGO_EXTERN_C_BEGIN extern "C" {
#  define COGO_EXTERN_C_END   }
#else
#  define COGO_EXTERN_C_BEGIN
#  define COGO_EXTERN_C_END
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define COGO_EXPORT __attribute__((visibility("default")))
#  define COGO_PRINTF_FMT(fmtno, first) __attribute__((format(printf, fmtno, first)))
#  define COGO_DEPRECATED __attribute__((deprecated))
#else
#  define COGO_EXPORT
#  define COGO_PRINTF_FMT(fmtno, first)
#  define COGO_DEPRECATED
#endif

/* C11 and C++11 spell these differently, and this header must be valid in
 * both (vpc is C++20; the library itself is C11). GCC rejects the C11
 * spellings in C++ mode, so every C11-only keyword below is dispatched. */
#if defined(__cplusplus)
#  define COGO_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#  define COGO_NORETURN [[noreturn]]
#  define COGO_THREAD_LOCAL thread_local
#  define COGO_ALIGNOF(T) alignof(T)
#else
#  define COGO_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#  define COGO_NORETURN _Noreturn
#  define COGO_THREAD_LOCAL _Thread_local
#  define COGO_ALIGNOF(T) _Alignof(T)
#endif

/* ------------------------------------------------------------------ */
/* Version                                                             */
/* ------------------------------------------------------------------ */

/* API/ABI identity. Bump major on any incompatible signature change.
 * The wire layout of every public struct below is part of this contract. */
#define COGO_VERSION_MAJOR 1
#define COGO_VERSION_MINOR 0
#define COGO_VERSION_PATCH 0
/* encoded as 0x00MMmmpp so it can be compared numerically */
#define COGO_VERSION                                                     \
    ((COGO_VERSION_MAJOR << 16) | (COGO_VERSION_MINOR << 8) |           \
     COGO_VERSION_PATCH)

/* Library version this API was derived from, for traceability only.
 * cogo is NOT libgo: it is a clean-room C rewrite of the subset of libgo
 * that is actually consumed, with the C++ features that had no callers
 * removed outright. */
#define COGO_PROVENANCE "libgo 300 (r6551952)"

/* ------------------------------------------------------------------ */
/* Feature gates. A build can compile without a module; code that uses  */
/* it then fails at compile time rather than at link time.             */
/* ------------------------------------------------------------------ */

/* MSVC has no __attribute__; unused is the only one we ever need. */
#if defined(_MSC_VER)
#define COGO_UNUSED
#else
#define COGO_UNUSED __attribute__((unused))
#endif

#ifndef COGO_ENABLE_NETIO
#  if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || \
      defined(__ANDROID__) || defined(_WIN32)
#    define COGO_ENABLE_NETIO 1
#  else
#    define COGO_ENABLE_NETIO 0
#  endif
#endif

/* Socket/file-descriptor event driving (epoll / kqueue). */
#ifndef COGO_ENABLE_REACTOR
#  define COGO_ENABLE_REACTOR COGO_ENABLE_NETIO
#endif

/* Replace libc calls so blocking syscalls suspend the coroutine instead of
 * the OS thread. This is the whole reason the library is fast; do not turn
 * it off unless you are debugging. */
#ifndef COGO_ENABLE_LIBC_HOOK
#  define COGO_ENABLE_LIBC_HOOK COGO_ENABLE_NETIO
#endif

/* Export a same-named fclose() wrapper that detaches registered fds before
 * closing. It reaches the real fclose through the glibc-internal alias
 * __new_fclose, which is GLIBC_PRIVATE and NO LONGER RESOLVES from
 * executables on current glibc (2.43: the weak reference binds nil, so the
 * wrapper would jump to 0 on the first in-binary fclose). bionic and musl
 * never had the alias. Default 0 = no wrapper: in-binary fclose calls reach
 * real libc directly, the hook-table slot stays NULL (the state bionic/musl
 * already ran in), and registered fds are still detached by the close()
 * hook or reclaimed by the waiter stale-fire guard. Set 1 only on a
 * platform where the alias verifiably resolves. */
#ifndef COGO_HOOK_FCLOSE
#  define COGO_HOOK_FCLOSE 0
#endif

/* Not implemented in v1 (no callers were found in any known consumer):
 *   - co_defer
 *   - debugger / listener hooks
 *   - async coroutine pool, connection pool
 *   - co_await
 *   - task affinity
 * Those are recorded in docs/REJECTED.md with the evidence for why they
 * were dropped. Do not re-add them without a caller.
 * Implemented since m10 (kept out in v1 on purpose, callers exist now):
 *   - coroutine-local storage: cogo_cls_get/set (cogo.h)
 *   - reader/writer mutex:     cogo_rwmutex (sync.h)
 * Multiple scheduler instances were always implemented
 * (cogo_scheduler_create / cogo_go_opts.scheduler). */

/* ------------------------------------------------------------------ */
/* Platform detection                                                  */
/* ------------------------------------------------------------------ */

#if defined(__linux__) || defined(__ANDROID__)
#  define COGO_PLATFORM_LINUX 1
#elif defined(__APPLE__)
#  define COGO_PLATFORM_MACOS 1
#  define COGO_PLATFORM_BSD 1
#elif defined(__FreeBSD__)
#  define COGO_PLATFORM_FREEBSD 1
#  define COGO_PLATFORM_BSD 1
#elif defined(_WIN32)
#  define COGO_PLATFORM_WINDOWS 1
#endif

#if !defined(COGO_PLATFORM_LINUX) && !defined(COGO_PLATFORM_BSD) && \
    !defined(COGO_PLATFORM_WINDOWS)
#  error "cogo: unsupported platform. Add it to config.h or do not build cogo here."
#endif

/* ------------------------------------------------------------------ */
/* Basic types                                                         */
/* ------------------------------------------------------------------ */

/* All library time is MICROSECONDS on a monotonic clock.
 *
 * Deliberately not wall-clock: on Linux std::chrono::high_resolution_clock
 * is an alias of system_clock (is_steady == false), so a wall-clock player
 * clock jumps when NTP corrects the system time. cogo uses CLOCK_MONOTONIC
 * everywhere and never exposes a wall-clock value.
 *
 * int64_t is enough for ~292000 years of microseconds. */
typedef int64_t  cogo_us;
typedef int64_t  cogo_ms;
typedef uint64_t cogo_id;

#define COGO_US_MAX INT64_MAX

/* "no deadline" sentinel for every *_until / *_for entry point. */
#define COGO_NO_DEADLINE ((cogo_us)-1)

/* ------------------------------------------------------------------ */
/* Error codes                                                         */
/* ------------------------------------------------------------------ */
/*
 * No exceptions. Every fallible call returns cogo_result.
 * COGO_OK is 0 so `if (cogo_...)` reads naturally.
 *
 * Rule: a function that returns anything other than COGO_OK has not
 * mutated the object it failed on, unless its documentation says otherwise.
 */
typedef enum cogo_result {
    COGO_OK             = 0,   /* success                                   */
    COGO_ERROR          = 1,   /* unspecified internal failure              */
    COGO_EINVAL         = 2,   /* bad argument (NULL handle, bad size, ...)  */
    COGO_EAGAIN         = 3,   /* would block, non-blocking form refused     */
    COGO_EBUSY          = 4,   /* held by someone else (try_lock failure)    */
    COGO_ECLOSED        = 5,   /* operation on a closed channel              */
    COGO_ETIMEDOUT      = 6,   /* deadline reached                           */
    COGO_ECANCELED      = 7,   /* cancelled / invalidated by a seek or stop   */
    COGO_ENOENT         = 8,   /* handle/id not found (already gone)         */
    COGO_EPERM          = 9,   /* legal object, wrong context (see below)    */
    COGO_ENOMEM         = 10,  /* allocation failed                          */
    COGO_EBADSTATE      = 11,  /* object in a state that forbids this call   */
    COGO_EUNSUPPORTED   = 12,  /* compiled out (feature gate) or not in v1   */
    COGO_EINTERNAL      = 13   /* invariant broken: report it as a bug       */
} cogo_result;

/* Human-readable, never NULL, static storage, locale-independent.
 * Unknown / out-of-range codes get a fixed "unknown result code" string
 * rather than NULL. */
COGO_EXPORT const char *cogo_strerror(cogo_result r);

/* ------------------------------------------------------------------ */
/* Calling-context contract                                            */
/* ------------------------------------------------------------------ */
/*
 * Every function in this API carries exactly one of these tags in its
 * comment. It is not decoration - it is the difference between working and
 * deadlock, and it is the single easiest thing to get wrong when porting.
 *
 *   [ANY]    safe from any OS thread, coroutine or not. Never suspends.
 *            (If called from inside a coroutine it still never suspends.)
 *   [CORO]   must be called from inside a coroutine. May suspend the
 *            coroutine. Calling it from a plain OS thread is COGO_EPERM
 *            (or worse, if the implementation cannot detect it).
 *   [ANY+]   safe from any OS thread AND suspends correctly in both
 *            worlds: inside a coroutine it suspends the coroutine; from a
 *            plain OS thread it suspends that thread. This is what the SDL
 *            audio callback (a real OS thread with no coroutine) needs.
 *
 * Anything not tagged is a bug in this header; report it.
 */

/* ------------------------------------------------------------------ */
/* Options                                                             */
/* ------------------------------------------------------------------ */

typedef void *(*cogo_stack_malloc_fn)(size_t size);
typedef void  (*cogo_stack_free_fn)(void *ptr);

/* Coroutine fault policy. Replaces libgo's std::exception_ptr plumbing:
 * there is no exception to carry, so a fault is reported as a code plus an
 * optional message produced by the faulting task itself. */
typedef enum cogo_fault_policy {
    COGO_FAULT_IGNORE = 0,   /* drop it silently (not recommended)          */
    COGO_FAULT_LOG    = 1,   /* fprintf to options.debug_output             */
    COGO_FAULT_HOOK   = 2    /* call options.fault_hook                     */
} cogo_fault_policy;

/* Called when a task body reports a fault.
 * `code` is the value the task returned to the library, or COGO_ERROR if it
 * could not say. `msg` may be NULL. Runs on a scheduler thread: it must not
 * suspend and must not throw (it can be called from C++ too). */
typedef void (*cogo_fault_hook)(cogo_id task_id, cogo_result code,
                                const char *msg, void *ctx);

/* v0.1 status (all options are live): protect_stack_page needs Linux and
 * the built-in stack allocator (ignored with a custom stack_malloc_fn);
 * reactor_count and epoll_event_size are read before netio install and are
 * honored by the epoll backend (Windows IOCP always uses one reactor).
 * enable_task_stat=0 makes cogo_task_stats/cogo_current_yield_count report
 * zero and skips the per-event counters. */
typedef struct cogo_options {
    /* ---- coroutine stacks ----
     * Per-coroutine stack bytes. 0 -> COGO_OPT_DEFAULT_STACK_SIZE.
     * libgo measured 2 MB stacks costing ~10x the committed memory of 1 MB
     * on Linux, so the default stays at 1 MB and this is not a free knob. */
    uint32_t stack_size;

    /* Guard pages at the stack limit (Linux only). 0 = none.
     * When non-zero, stack_size must be at least (guard_pages + 1) * page. */
    int protect_stack_page;

    /* Custom stack allocator. Both must be set together, or both NULL
     * (then the library uses malloc/free). */
    cogo_stack_malloc_fn stack_malloc_fn;
    cogo_stack_free_fn   stack_free_fn;

    /* ---- scheduling ---- */

    /* A coroutine running longer than this on one scheduler thread marks
     * that thread "blocked"; the dispatcher then steals its other
     * coroutines away. 0 -> default. Microseconds. */
    uint32_t cycle_timeout_us;

    /* How often the dispatcher thread re-evaluates load. Microseconds. */
    uint32_t dispatcher_thread_cycle_us;

    /* Load-balance trigger, 0.0 - 1.0. A scheduler thread whose coroutine
     * count falls below average * this rate gets work stolen to it.
     * Lower it for heavy coroutines, raise it for light ones. */
    float load_balance_rate;

    /* epoll/kqueue reactor threads.
     *
     * libgo hard-coded this to 1 (netio/unix/reactor.cpp:
     * InitializeReactorCount(1)) and raising it to 8 measured almost no
     * end-to-end improvement at 24 concurrent players. The knob exists here
     * because it must be measurable, not because 1 is known to be right.
     * 0 -> implementation default (currently 1). Reactor 0 also services
     * internal sources (the Linux io_uring ring fd and timerfds) via
     * tagged epoll events, so those never add extra threads.
     */
    int reactor_count;

    /* Events collected per epoll_wait. */
    uint32_t epoll_event_size;

    /* ---- faults ---- */
    cogo_fault_policy fault_policy;
    cogo_fault_hook   fault_hook;   /* used only when fault_policy == COGO_FAULT_HOOK */
    void             *fault_hook_ctx;

    /* ---- diagnostics ---- */
    /* Bitmask of COGO_DBG_*. 0 = off. Debug builds only: enabling a bit
     * costs a lock + fprintf per event. */
    uint64_t debug;
    FILE    *debug_output;          /* NULL -> stderr */

    /* Expose per-coroutine counters (cogo_task_stat). Slight cost. */
    int enable_task_stat;
} cogo_options;

/* Field-by-field defaults: no memset(0) shortcut, because 0 means different
 * things per field (0 stack_size = default, 0 reactor_count = default,
 * but 0 debug = off and 0 fault_policy = IGNORE). */
COGO_EXPORT void cogo_options_init(cogo_options *opt);

/* Set global options. Must be called before the first scheduler start or
 * netio install; later calls return COGO_EBADSTATE.
 * Copies the struct; the caller may free its own. */
COGO_EXPORT cogo_result cogo_set_options(const cogo_options *opt);
/* [ANY] Reads back the options currently in force: the copy set_options()
 * made, or the defaults if set_options was never called. NULL out returns
 * COGO_EINVAL. */
COGO_EXPORT cogo_result cogo_get_options(cogo_options *out);

#define COGO_OPT_DEFAULT_STACK_SIZE        (1u * 1024u * 1024u)
#define COGO_OPT_DEFAULT_CYCLE_TIMEOUT_US  100000u
#define COGO_OPT_DEFAULT_DISPATCHER_US      1000u
#define COGO_OPT_DEFAULT_LOAD_RATE         0.01f
#define COGO_OPT_DEFAULT_EPOLL_EVENTS      10240u

/* ------------------------------------------------------------------ */
/* Debug bitmask (mirrors libgo's dbg_* so old logs can be mapped)     */
/* ------------------------------------------------------------------ */
#define COGO_DBG_NONE              0ULL
#define COGO_DBG_HOOK              (1ULL << 0)
#define COGO_DBG_YIELD             (1ULL << 1)
#define COGO_DBG_SCHEDULER         (1ULL << 2)
#define COGO_DBG_TASK              (1ULL << 3)
#define COGO_DBG_SWITCH            (1ULL << 4)
#define COGO_DBG_IOBLOCK           (1ULL << 5)
#define COGO_DBG_SUSPEND           (1ULL << 6)
#define COGO_DBG_TIMER             (1ULL << 9)
#define COGO_DBG_FDCTX             (1ULL << 13)
#define COGO_DBG_CHANNEL           (1ULL << 16)
#define COGO_DBG_RUTEX             (1ULL << 18)
#define COGO_DBG_MUTEX             (1ULL << 19)
#define COGO_DBG_COND              (1ULL << 20)

/* ------------------------------------------------------------------ */
/* Library lifecycle                                                   */
/* ------------------------------------------------------------------ */

/* [ANY] Returns COGO_VERSION. Usable for a runtime API check from FFI
 * bindings (Dart/Python) that cannot see the header. */
COGO_EXPORT int cogo_version(void);

/* [ANY] Optional explicit init. Every other entry point calls it lazily.
 * Provided so embedders can control init order and check for failure. */
COGO_EXPORT cogo_result cogo_init(const cogo_options *opt /* may be NULL */);

/* [ANY] Stops the default scheduler and the netio layer. Custom schedulers
 * are not stopped by this call; stop them yourself. One-way door: after
 * this, starting a scheduler again returns COGO_EBADSTATE.
 * A scheduler thread stuck inside a coroutine that is blocked on a dead
 * socket will not return until that block ends - same caveat libgo had. */
COGO_EXPORT cogo_result cogo_shutdown(void);

#endif /* COGO_CONFIG_H */
