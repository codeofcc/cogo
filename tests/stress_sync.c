/* stress_sync.c - correctness stress for sync primitives under contention.
 *
 * Fills the pressure gap left by unit_sync (which is functional-only:
 * 3 coros / one OS-thread round-trip). Every scenario asserts an exact
 * invariant (critical-section counter == total ops, wakeup count ==
 * exact) over N repetitions, across a worker-count matrix and both slow
 * paths (coroutine park and OS cv_wait - the latter is where the v11a
 * pre-park final check lives and has no timeout).
 *
 * Build (repo root):
 *   clang -std=c11 -O2 -Iinclude -Isrc -o /tmp/stress_sync tests/stress_sync.c \
 *     src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c \
 *     src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c \
 *     src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S \
 *     -lpthread -ldl -lm
 * Run: /tmp/stress_sync              (all scenarios, 10 reps, default workers)
 *      /tmp/stress_sync <name>       (single scenario)
 *      /tmp/stress_sync <name> <reps> <workers>
 * Worker matrix is driven by running the binary once per worker count.
 */
#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#if !defined(_WIN32)
#include <unistd.h> /* alarm */
#else
/* Win32 watchdog: SetTimer + a console ctrl handler is overkill; the
 * alarm() watchdog only exists to abort a hung run with rc=2, so on
 * Windows a watchdog thread + _exit(2) gives the same guarantee. */
#include <windows.h>
static DWORD WINAPI wdt_thread(LPVOID p)
{
    (void)p;
    Sleep(600UL * 1000); /* must match ALARM_SEC below */
    fprintf(stderr, "WATCHDOG: timeout, aborting\n");
    _exit(2);
    return 0;
}
#define alarm(sec) do { \
    HANDLE h_ = CreateThread(NULL, 0, wdt_thread, NULL, 0, NULL); \
    (void)h_; \
} while (0)
#endif

#include "cogo/cogo.h"
#include "cogo/sync.h"

#define REPS_DEFAULT 10
#define ALARM_SEC 600 /* global watchdog: any hang aborts with rc=2 */

/* USE_CPU_TIME switches clock_gettime(CLOCK_PROCESS_CPUTIME_ID): cpu
 * stays near zero when a hung thread sleeps without waking (lost
 * wakeup), and burns near wall time when it spins (busy loop). */
#include <time.h>
#ifdef USE_CPU_TIME
static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}
#else
static double now_s(void) { return cogo_now_us() * 1e-6; }
#endif

static const char *g_scen = "init";
static int g_rep = 0;
static double t_start = 0.0;

static void on_alarm(int sig)
{
    (void)sig;
    fprintf(stderr, "\nSTRESS WATCHDOG: hung past %.1fs - FAIL\n",
            now_s() - t_start);
    _exit(2);
}

static int g_failed;

static void fail(const char *what, long got, long want)
{
    fprintf(stderr, "FAIL: %s got=%ld want=%ld\n", what, got, want);
    exit(3);
}

static void set_phase(const char *scen, int rep)
{
    g_scen = scen;
    g_rep = rep;
    t_start = now_s();
}

/* ------------------------------------------------------------------ */
/* S1: coroutine mutual exclusion (worker count from argv)            */
/* ------------------------------------------------------------------ */

typedef struct s1_ctx {
    cogo_mutex mu;
    long cs;             /* critical-section counter (invariant: exact) */
    int per_task;        /* ops per task */
    atomic_int tasks_left;
} s1_ctx;

static cogo_result s1_task(void *arg)
{
    s1_ctx *c = arg;
    for (int i = 0; i < c->per_task; i++) {
        cogo_mutex_lock(&c->mu);
        c->cs++; /* under the lock: increments must serialize exactly */
        cogo_mutex_unlock(&c->mu);
    }
    atomic_fetch_sub(&c->tasks_left, 1);
    return COGO_OK;
}

static int s1_run(int ntasks, int per_task, int reps)
{
    for (int r = 1; r <= reps; r++) {
        s1_ctx c;
        memset(&c, 0, sizeof(c));
        if (cogo_mutex_init(&c.mu) != COGO_OK) { fail("S1 init", 0, 0); return 1; }
        c.per_task = per_task;
        atomic_store(&c.tasks_left, ntasks);
        for (int k = 0; k < ntasks; k++)
            if (cogo_go(s1_task, &c) == 0) { fail("S1 go", k, ntasks); return 1; }
        while (atomic_load(&c.tasks_left) > 0) cogo_sleep_us(200);
        long want = (long)ntasks * per_task;
        if (c.cs != want) {
            char msg[64];
            snprintf(msg, sizeof(msg), "S1 rep%d cs", r);
            fail(msg, c.cs, want);
            return 1;
        }
        cogo_mutex_destroy(&c.mu);
        printf("  S1 rep %d/%d: cs=%ld exact OK\n", r, reps, c.cs);
    }
    return 0;
}

static int s1(int reps, int workers)
{
    set_phase("s1", 0);
    printf("S1: coroutine mutex, %d workers x 8 tasks x 25k ops\n", workers);
    return s1_run(8, 25000, reps);
}

/* ------------------------------------------------------------------ */
/* S2: OS-thread mutual exclusion (spawn_thread path: OS cv_wait with */
/* pre-park final check - the no-timeout slow path)                   */
/* ------------------------------------------------------------------ */

typedef struct s2_ctx {
    cogo_mutex mu;
    long cs;
    int per_thread;
    atomic_int threads_left;
} s2_ctx;

static cogo_result s2_thread(void *arg)
{
    s2_ctx *c = arg;
    for (int i = 0; i < c->per_thread; i++) {
        cogo_mutex_lock(&c->mu);
        c->cs++;
        cogo_mutex_unlock(&c->mu);
    }
    atomic_fetch_sub(&c->threads_left, 1);
    return COGO_OK;
}

static int s2_run(int nthreads, int per_thread, int reps)
{
    for (int r = 1; r <= reps; r++) {
        s2_ctx c;
        memset(&c, 0, sizeof(c));
        if (cogo_mutex_init(&c.mu) != COGO_OK) { fail("S2 init", 0, 0); return 1; }
        c.per_thread = per_thread;
        atomic_store(&c.threads_left, nthreads);
        for (int k = 0; k < nthreads; k++)
            if (cogo_spawn_thread(s2_thread, &c) == 0) {
                fail("S2 spawn", k, nthreads);
                return 1;
            }
        while (atomic_load(&c.threads_left) > 0) cogo_sleep_us(200);
        long want = (long)nthreads * per_thread;
        if (c.cs != want) {
            char msg[64];
            snprintf(msg, sizeof(msg), "S2 rep%d cs", r);
            fail(msg, c.cs, want);
            return 1;
        }
        cogo_mutex_destroy(&c.mu);
        printf("  S2 rep %d/%d: cs=%ld exact OK\n", r, reps, c.cs);
    }
    return 0;
}

static int s2(int reps, int workers)
{
    (void)workers;
    set_phase("s2", 0);
    printf("S2: OS-thread mutex (cogo_spawn_thread), 8 threads x 25k ops\n");
    return s2_run(8, 25000, reps);
}

/* ------------------------------------------------------------------ */
/* S3: mixed - OS threads and coroutines contending on the same lock  */
/* ------------------------------------------------------------------ */

static cogo_result s3_body(void *arg)
{
    s2_ctx *c = arg;
    for (int i = 0; i < c->per_thread; i++) {
        cogo_mutex_lock(&c->mu);
        c->cs++;
        cogo_mutex_unlock(&c->mu);
    }
    atomic_fetch_sub(&c->threads_left, 1);
    return COGO_OK;
}

static int s3(int reps, int workers)
{
    (void)workers;
    printf("S3: mixed OS+coro contention, 4 threads + 8 coros x 25k ops each\n");
    set_phase("s3", 0);
    for (int r = 1; r <= reps; r++) {
        s2_ctx c;
        memset(&c, 0, sizeof(c));
        if (cogo_mutex_init(&c.mu) != COGO_OK) { fail("S3 init", 0, 0); return 1; }
        c.per_thread = 25000;
        atomic_store(&c.threads_left, 4 + 8);
        for (int k = 0; k < 4; k++)
            if (cogo_spawn_thread(s3_body, &c) == 0) { fail("S3 spawn", k, 4); return 1; }
        for (int k = 0; k < 8; k++)
            if (cogo_go(s3_body, &c) == 0) { fail("S3 go", k, 8); return 1; }
        while (atomic_load(&c.threads_left) > 0) cogo_sleep_us(200);
        long want = 12L * 25000;
        if (c.cs != want) {
            char msg[64];
            snprintf(msg, sizeof(msg), "S3 rep%d cs", r);
            fail(msg, c.cs, want);
            return 1;
        }
        cogo_mutex_destroy(&c.mu);
        printf("  S3 rep %d/%d: cs=%ld exact OK\n", r, reps, c.cs);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* S4: ticket handoff - 2 producers notify_one per ticket, 8 waiters  */
/* race for tickets under the lock. Invariant: every notify_one mints */
/* exactly one ticket and tickets taken == tickets minted, exactly.   */
/* A lost wakeup strands a ticket -> final count mismatch; a spurious */
/* double-take over-counts.                                           */
/* ------------------------------------------------------------------ */

#define S4_M 8

typedef struct s4_ctx {
    cogo_mutex mu;
    cogo_cond cv;
    long minted;             /* tickets minted (producer, under lock) */
    long taken;              /* tickets taken  (waiters,  under lock) */
    int per_producer;
    atomic_int producers_left;
    atomic_int waiters_left;
} s4_ctx;

static cogo_result s4_producer(void *arg)
{
    s4_ctx *c = arg;
    for (int i = 0; i < c->per_producer; i++) {
        cogo_mutex_lock(&c->mu);
        c->minted++;
        cogo_cond_notify_one(&c->cv);
        cogo_mutex_unlock(&c->mu);
        if ((i & 255) == 0) cogo_sleep_us(1);
    }
    atomic_fetch_sub(&c->producers_left, 1);
    return COGO_OK;
}

static cogo_result s4_waiter(void *arg)
{
    s4_ctx *c = arg;
    for (;;) {
        cogo_mutex_lock(&c->mu);
        while (c->taken >= c->minted && atomic_load(&c->producers_left) > 0)
            cogo_cond_wait(&c->cv, &c->mu);
        int finished = c->taken >= c->minted &&
                       atomic_load(&c->producers_left) == 0;
        if (!finished) c->taken++;
        cogo_mutex_unlock(&c->mu);
        if (finished) break;
    }
    atomic_fetch_sub(&c->waiters_left, 1);
    return COGO_OK;
}

static int s4(int reps, int workers)
{
    (void)workers;
    printf("S4: ticket handoff, 2 producers notify_one x25k -> %d waiters\n", S4_M);
    set_phase("s4", 0);
    for (int r = 1; r <= reps; r++) {
        s4_ctx c;
        memset(&c, 0, sizeof(c));
        if (cogo_mutex_init(&c.mu) != COGO_OK) { fail("S4 mu init", 0, 0); return 1; }
        if (cogo_cond_init(&c.cv) != COGO_OK) { fail("S4 cv init", 0, 0); return 1; }
        c.per_producer = 25000;
        atomic_store(&c.producers_left, 2);
        atomic_store(&c.waiters_left, S4_M);
        for (int k = 0; k < S4_M; k++)
            if (cogo_go(s4_waiter, &c) == 0) { fail("S4 go", k, S4_M); return 1; }
        for (int k = 0; k < 2; k++)
            if (cogo_go(s4_producer, &c) == 0) { fail("S4 prod", k, 2); return 1; }
        while (atomic_load(&c.waiters_left) > 0 ||
               atomic_load(&c.producers_left) > 0) cogo_sleep_us(500);
        long want = 2L * 25000;
        if (c.minted != want || c.taken != want) {
            char msg[64];
            snprintf(msg, sizeof(msg), "S4 rep%d tickets", r);
            fail(msg, c.taken, want);
            return 1;
        }
        cogo_cond_destroy(&c.cv);
        cogo_mutex_destroy(&c.mu);
        printf("  S4 rep %d/%d: minted=%ld taken=%ld exact OK\n", r, reps,
               c.minted, c.taken);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* S5: cond produce/consume - 2 OS producers, 2 coro + 2 OS consumers */
/* every item must be consumed exactly once                           */
/* ------------------------------------------------------------------ */

typedef struct s5_ctx {
    cogo_mutex mu;
    cogo_cond cv;
    /* atomic so the main thread's 20ms progress poller can read them
     * without taking mu (writers still hold mu; TSan-clean telemetry) */
    atomic_long produced;
    atomic_long consumed;
    int per_producer;
    atomic_int producers_left;
    atomic_int consumers_left;
} s5_ctx;

static cogo_result s5_producer(void *arg)
{
    s5_ctx *c = arg;
    for (int i = 0; i < c->per_producer; i++) {
        cogo_result rc = cogo_mutex_lock(&c->mu);
        if (rc != COGO_OK) fail("S5 prod lock", rc, i);
        atomic_fetch_add(&c->produced, 1);
        cogo_cond_notify_one(&c->cv);   /* returns woken count, not cogo_result */
        rc = cogo_mutex_unlock(&c->mu);
        if (rc != COGO_OK) fail("S5 prod unlock", rc, i);
        if ((i & 255) == 0) cogo_sleep_us(1); /* let consumers drain */
    }
    atomic_fetch_sub(&c->producers_left, 1);
    return COGO_OK;
}

static cogo_result s5_consumer(void *arg)
{
    s5_ctx *c = arg;
    for (;;) {
        cogo_result rc = cogo_mutex_lock(&c->mu);
        if (rc != COGO_OK) fail("S5 cons lock", rc, 0);
        while (atomic_load(&c->consumed) >= atomic_load(&c->produced) &&
               atomic_load(&c->producers_left) > 0) {
            rc = cogo_cond_wait(&c->cv, &c->mu);
            if (rc != COGO_OK) fail("S5 cons wait", rc, (int)atomic_load(&c->consumed));
        }
        int done = atomic_load(&c->consumed) >= atomic_load(&c->produced) &&
                   atomic_load(&c->producers_left) == 0;
        if (!done) atomic_fetch_add(&c->consumed, 1);
        rc = cogo_mutex_unlock(&c->mu);
        if (rc != COGO_OK) fail("S5 cons unlock", rc, (int)atomic_load(&c->consumed));
        if (done) break;
    }
    atomic_fetch_sub(&c->consumers_left, 1);
    return COGO_OK;
}

static int s5(int reps, int workers)
{
    (void)workers;
    printf("S5: cond produce/consume, 2 producers + 4 consumers (2 OS + 2 coro)\n");
    set_phase("s5", 0);
    for (int r = 1; r <= reps; r++) {
        s5_ctx c;
        memset(&c, 0, sizeof(c));
        if (cogo_mutex_init(&c.mu) != COGO_OK) { fail("S5 mu init", 0, 0); return 1; }
        if (cogo_cond_init(&c.cv) != COGO_OK) { fail("S5 cv init", 0, 0); return 1; }
        c.per_producer = 25000;
        atomic_store(&c.producers_left, 2);
        atomic_store(&c.consumers_left, 4);
        for (int k = 0; k < 2; k++)
            if (cogo_spawn_thread(s5_producer, &c) == 0) { fail("S5 spawn", k, 2); return 1; }
        for (int k = 0; k < 2; k++)
            if (cogo_go(s5_consumer, &c) == 0) { fail("S5 go", k, 2); return 1; }
        for (int k = 0; k < 2; k++)
            if (cogo_spawn_thread(s5_consumer, &c) == 0) { fail("S5 spawn c", k, 2); return 1; }
        /* consumers self-terminate on drain; wait for all four to leave
         * the cv/mu before destroying (S5 destroy-race guard).
         * Exit protocol: once the last producer leaves, idle consumers
         * parked on the cv have no future notify_one to wake them (each
         * item was already handed to exactly one consumer) - broadcast
         * once so every parked consumer re-runs its exit check. */
        int kicked = 0;
        long last_p = -1, last_c = -1;
        for (;;) {
            cogo_sleep_us(20000);
            long p = atomic_load(&c.produced), cc = atomic_load(&c.consumed);
            int pl = atomic_load(&c.producers_left);
            int cl = atomic_load(&c.consumers_left);
            if (cl == 0) break;
            if (pl == 0 && !kicked) {
                kicked = 1;
                cogo_mutex_lock(&c.mu);
                cogo_cond_notify_all(&c.cv);
                cogo_mutex_unlock(&c.mu);
                continue;
            }
            if (p != last_p || cc != last_c) {
                fprintf(stderr, "  [s5 progress] produced=%ld consumed=%ld prods_left=%d cons_left=%d\n",
                        p, cc, pl, cl);
                last_p = p; last_c = cc;
            }
        }
        long want = 2L * 25000;
        if (atomic_load(&c.consumed) != want) {
            char msg[64];
            snprintf(msg, sizeof(msg), "S5 rep%d consumed", r);
            fail(msg, atomic_load(&c.consumed), want);
            return 1;
        }
        cogo_cond_destroy(&c.cv);
        cogo_mutex_destroy(&c.mu);
        printf("  S5 rep %d/%d: consumed=%ld exact OK\n", r, reps, c.consumed);
    }
    return 0;
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
#if !defined(_WIN32)
    signal(SIGALRM, on_alarm);   /* watchdog: on_alarm aborts with rc=2 */
#else
    /* Windows: no SIGALRM; the watchdog thread _exit(2)s directly */
#endif
    t_start = now_s();
    alarm(ALARM_SEC);

    const char *only = (argc > 1) ? argv[1] : NULL;
    int reps = (argc > 2) ? atoi(argv[2]) : REPS_DEFAULT;
    int workers = (argc > 3) ? atoi(argv[3]) : 2;

    if (cogo_start(workers, workers, NULL) != COGO_OK) {
        fprintf(stderr, "cogo_start(%d) failed\n", workers);
        return 1;
    }
    printf("cogo started: workers=%d reps=%d\n", workers, reps);

    struct { const char *name; int (*fn)(int, int); } sc[] = {
        { "s1", s1 }, { "s2", s2 }, { "s3", s3 }, { "s4", s4 }, { "s5", s5 },
    };
    for (unsigned i = 0; i < sizeof(sc) / sizeof(sc[0]); i++) {
        if (only && strcmp(only, sc[i].name) != 0) continue;
        if (sc[i].fn(reps, workers)) {
            fprintf(stderr, "scenario %s FAILED\n", sc[i].name);
            return 1;
        }
    }

    cogo_scheduler_stop(NULL);
    if (g_failed) return 1;
    printf("\nALL STRESS PASSED (%d reps per scenario, exact invariants)\n",
           reps);
    return 0;
}
