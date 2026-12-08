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

#include <windows.h>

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
#define cogo_os_cv_signal(cv) WakeConditionVariable(cv)
#define cogo_os_cv_bcast(cv)  WakeAllConditionVariable(cv)

#else /* POSIX */

#include <pthread.h>
#include <time.h>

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
#define cogo_os_cv_signal(cv)   pthread_cond_signal(cv)
#define cogo_os_cv_bcast(cv)    pthread_cond_broadcast(cv)

#endif /* _WIN32 */

#endif /* COGO_OS_H */
