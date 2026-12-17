/*
 * os.h - OS mutex/condvar abstraction for cogo internals.
 *
 * Why: winpthreads (the pthread shim zig cc links on Windows) has a
 * wake-loss bug when the same mutex is cycled across fiber switches on
 * one thread and then contended by another OS thread: the other thread's
 * pthread_mutex_lock never returns even though the mutex is free
 * (reproduced 2026-12-08 on Win10 22H2 ARM64, probe wg8h/wg8g: task fiber
 * locks+unlocks the global lock, then the main thread's first lock hangs;
 * same binary passes when the poll loop happens to win the race).
 * Native SRWLOCK/CONDITION_VARIABLE do not go through winpthreads and are
 * used directly on Windows. POSIX keeps pthread primitives verbatim.
 *
 * Semantics kept:
 *  - non-recursive mutex (SRWLOCK exclusive, like pthread_mutex_t)
 *  - wait/signal/broadcast (CONDITION_VARIABLE pairs with SRWLOCK)
 *  - relative-millisecond timed wait replaces CLOCK_MONOTONIC abstime
 *    (Windows has no condattr clock selection; callers convert deadline
 *    -> remaining ms before waiting)
 */
#ifndef COGO_OS_H
#define COGO_OS_H

#if defined(_WIN32)

/* SRWLOCK/CONDITION_VARIABLE need Vista+; MinGW defaults to XP-level
 * _WIN32_WINNT where they are invisible. Floor to Win7. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif

#include <stdint.h> /* uint64_t for cogo_os_sleep_us below (MinGW's windows.h
                      * does not pull stdint in, so smoke_sync.c's include
                      * order tripped on it) */
#include <windows.h>
#include <time.h> /* struct timespec (UCRT provides it) */

typedef SRWLOCK           cogo_os_mu;
typedef CONDITION_VARIABLE cogo_os_cv;

#define COGO_OS_MU_INIT     SRWLOCK_INIT
#define COGO_OS_CV_INIT     CONDITION_VARIABLE_INIT

#define cogo_os_mu_init(m)    ((void)(m))   /* SRWLOCK needs no init    */
#define cogo_os_mu_destroy(m) ((void)(m))
#define cogo_os_mu_lock(m)    AcquireSRWLockExclusive(m)
#define cogo_os_mu_unlock(m)  ReleaseSRWLockExclusive(m)
#define cogo_os_mu_trylock(m) (TryAcquireSRWLockExclusive(m) ? 0 : 1)

#define cogo_os_cv_init(cv)     InitializeConditionVariable(cv)
#define cogo_os_cv_destroy(cv)  ((void)(cv))
/* pthread_cond_wait returns 0 on success; keep that shape. */
#define cogo_os_cv_wait(cv, mu) \
    (SleepConditionVariableSRW((cv), (mu), INFINITE, 0) ? 0 : 1)
/* relative milliseconds; 0/INFINITE both valid, FALSE means timeout */
#define cogo_os_cv_wait_for(cv, mu, ms) \
    (SleepConditionVariableSRW((cv), (mu), (DWORD)(ms), 0) ? 0 : 1)
/* Unix-epoch helpers. Win32 condition variables have no clock attribute;
 * the abstime contract matches CLOCK_REALTIME (wall clock). Wall time on
 * Windows = GetSystemTimeAsFileTime (100ns units since 1601). */
#define COGO_EPOCH_TICKS_1601_1970 116444736000000000ULL

/* Now in Unix-epoch 100ns ticks (the abstime clock Win32 cv waits use). */
static __inline ULONGLONG cogo_os_epoch_100ns(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULONGLONG t = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t - COGO_EPOCH_TICKS_1601_1970;
}

/* deadline = now + ms, as a Unix-epoch timespec (cv_wait_until contract) */
static __inline void cogo_os_deadline_after_ms(struct timespec *ts, long ms)
{
    ULONGLONG tgt = cogo_os_epoch_100ns() + (ULONGLONG)ms * 10000ULL;
    ts->tv_sec = (time_t)(tgt / 10000000ULL);
    ts->tv_nsec = (long)((tgt % 10000000ULL) * 100ULL);
}

/* abstime in Unix epoch: convert to relative ms for the SRW wait (>=0).
 * SleepConditionVariableSRW returns FALSE (ERROR_TIMEOUT) on timeout. */
static __inline DWORD cogo_os_epoch_rel_ms(const struct timespec *ts)
{
    ULONGLONG tgt = (ULONGLONG)ts->tv_sec * 10000000ULL
                  + (ULONGLONG)ts->tv_nsec / 100ULL;
    LONGLONG rel = (LONGLONG)tgt - (LONGLONG)cogo_os_epoch_100ns();
    LONGLONG ms = rel / 10000LL;
    return ms < 0 ? 0 : (DWORD)ms;
}

#define cogo_os_cv_wait_until(cv, mu, ts)                                   \
    (SleepConditionVariableSRW((cv), (mu),                                  \
        cogo_os_epoch_rel_ms(ts), 0) ? 0 : 1)
#define cogo_os_cv_signal(cv) WakeConditionVariable(cv)
#define cogo_os_cv_bcast(cv)  WakeAllConditionVariable(cv)

/* ---- threads: pure Win32 (no winpthreads dependency at all) ---------- */
#include <process.h>

typedef HANDLE cogo_os_thread;

/* thread entry keeps the POSIX shape (void *(*fn)(void *)); the trampoline
 * adapts it to unsigned __stdcall for _beginthreadex. The return value is
 * not consumed (join only waits for exit). */
typedef struct cogo_os_tramp {
    void *(*fn)(void *);
    void *arg;
} cogo_os_tramp;

static __inline unsigned __stdcall cogo_os_tramp_run(void *p)
{
    cogo_os_tramp t = *(cogo_os_tramp *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}

static __inline int cogo_os_thread_create(cogo_os_thread *t,
                                          void *(*fn)(void *), void *arg)
{
    cogo_os_tramp *tr = (cogo_os_tramp *)malloc(sizeof *tr);
    if (!tr) {
        return -1;
    }
    tr->fn = fn;
    tr->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, cogo_os_tramp_run, tr, 0, NULL);
    if (!h) {
        free(tr);
        return -1;
    }
    *t = (HANDLE)h;
    return 0;
}

static __inline void cogo_os_thread_join(cogo_os_thread t)
{
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}

/* detached: the thread keeps running, nobody can join it. On Win32 closing
 * the only handle is exactly that (the thread object outlives the handle). */
static __inline void cogo_os_thread_detach(cogo_os_thread t)
{
    CloseHandle(t);
}

/* identity for owner re-entry checks: the numeric thread id is stable and
 * unique for the process lifetime - no handle needed. */
typedef DWORD cogo_os_tid;
#define cogo_os_tid_self()     GetCurrentThreadId()
#define cogo_os_tid_equal(a,b) ((a) == (b))

#define cogo_os_yield()        SwitchToThread()
#define cogo_os_cpu_relax()    YieldProcessor()   /* PAUSE/YIELD instr */

/* sleep for us microseconds; rounds up to whole ms (Sleep granularity). */
static __inline void cogo_os_sleep_us(uint64_t us)
{
    Sleep((DWORD)((us + 999u) / 1000u));
}

#else /* POSIX */

/* nanosleep/CLOCK_MONOTONIC are hidden under -std=c11 (strict ANSI) unless
 * _POSIX_C_SOURCE >= 199309L is defined before <time.h> is first included.
 * Consumers used to leak these in via <unistd.h>; the library no longer
 * relies on that (MSVC builds include os.h with no unistd in the chain). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE                     /* PTHREAD_MUTEX_ADAPTIVE_NP      */
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 199506L         /* sigwait/pthread_sigmask family */
#endif
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>              /* uint64_t: keep this header self-contained */

typedef pthread_mutex_t cogo_os_mu;
typedef pthread_cond_t  cogo_os_cv;

#define COGO_OS_MU_INIT     PTHREAD_MUTEX_INITIALIZER
#define COGO_OS_CV_INIT     PTHREAD_COND_INITIALIZER

#define cogo_os_mu_init(m)    pthread_mutex_init((m), NULL)
#define cogo_os_mu_destroy(m) pthread_mutex_destroy(m)
#define cogo_os_mu_lock(m)    pthread_mutex_lock(m)
#define cogo_os_mu_unlock(m)  pthread_mutex_unlock(m)
#define cogo_os_mu_trylock(m) pthread_mutex_trylock(m)

#define cogo_os_cv_init(cv)     pthread_cond_init((cv), NULL)
#define cogo_os_cv_destroy(cv)  pthread_cond_destroy(cv)
#define cogo_os_cv_wait(cv, mu) pthread_cond_wait((cv), (mu))
/* POSIX caller supplies an absolute CLOCK_MONOTONIC abstime via its own
 * path (timer.c), so wait_for is unused there; provided for symmetry. */
#define cogo_os_cv_wait_for(cv, mu, ms) pthread_cond_wait((cv), (mu))
/* abstime is CLOCK_REALTIME (the default condattr clock used by
 * cogo_os_cv_init). Returns 0 on signal, nonzero (ETIMEDOUT) on timeout. */
/* deadline = now(CLOCK_REALTIME) + ms: the abstime contract of
 * cv_wait_until (default condattr clock). Shared by sync.c's OS-thread
 * timed waits so no TU touches clock_gettime directly (MSVC has none). */
static inline void cogo_os_deadline_after_ms(struct timespec *ts, long ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += (time_t)(ms / 1000);
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

#define cogo_os_cv_wait_until(cv, mu, ts) pthread_cond_timedwait((cv), (mu), (ts))
#define cogo_os_cv_signal(cv)   pthread_cond_signal(cv)
#define cogo_os_cv_bcast(cv)    pthread_cond_broadcast(cv)

/* ---- threads: pthreads verbatim -------------------------------------- */
typedef pthread_t cogo_os_thread;

static inline int cogo_os_thread_create(cogo_os_thread *t,
                                        void *(*fn)(void *), void *arg)
{
    return pthread_create(t, NULL, fn, arg);
}

static inline void cogo_os_thread_join(cogo_os_thread t)
{
    pthread_join(t, NULL);
}

static inline void cogo_os_thread_detach(cogo_os_thread t)
{
    pthread_detach(t);
}

typedef pthread_t cogo_os_tid;
#define cogo_os_tid_self()     pthread_self()
#define cogo_os_tid_equal(a,b) pthread_equal((a), (b))

#define cogo_os_yield()        sched_yield()

/* brief in-spin wait: PAUSE on x86 (speculation/DRAM friendly), YIELD on
 * aarch64, compiler barrier elsewhere. Never sleeps. */
#if defined(__x86_64__) || defined(__i386__)
#define cogo_os_cpu_relax()    __builtin_ia32_pause()
#elif defined(__aarch64__)
#define cogo_os_cpu_relax()    __asm__ __volatile__("yield")
#else
#define cogo_os_cpu_relax()    do { } while (0)
#endif

/* User-space spinlock for nanosecond-scale critical sections whose
 * holders never block (mutex queue surgery, cond queue push/pop): skips
 * the futex round-trips a pthread mutex pays under cross-thread
 * contention. TTAS + PAUSE; there is NO sleep fallback on purpose -
 * callers must keep the hold window below a few hundred cycles. */
typedef struct cogo_os_spin {
    _Atomic int v;                     /* 0 = free, 1 = held            */
} cogo_os_spin;

#define COGO_OS_SPIN_INIT { 0 }

/* CAS spinlock (uncontended = one CAS; contention spins on cpu_relax).
 * For sub-microscope critical sections only - never hold across suspend. */
static inline void cogo_os_spin_lock(cogo_os_spin *s)
{
    for (;;) {
        int e = 0;
        if (atomic_compare_exchange_weak_explicit(&s->v, &e, 1,
                                                  memory_order_acquire,
                                                  memory_order_relaxed)) {
            return;
        }
        while (atomic_load_explicit(&s->v, memory_order_relaxed) != 0) {
            cogo_os_cpu_relax();
        }
    }
}

/* Release store: the waiting CPU's relaxed poll sees it immediately. */
static inline void cogo_os_spin_unlock(cogo_os_spin *s)
{
    atomic_store_explicit(&s->v, 0, memory_order_release);
}

/* sleep for us microseconds, restart on EINTR. */
static inline void cogo_os_sleep_us(uint64_t us)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)((us % 1000000u) * 1000u);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

#endif /* _WIN32 */

#endif /* COGO_OS_H */
