/*
 * diag_mixed.c - board repro for the rare test_mixed_os_thread hang
 * (firefly run1: 3000ms POLL missed stage==3, then pthread_join hung).
 *
 * Loop the mixed OS-thread/coroutine mutex handoff N times on a
 * single-worker scheduler.  A per-round watchdog prints heartbeats
 * (stage + lock state + per-thread kernel wait channels) once a round
 * exceeds its soft deadline, so a hang shows exactly where it is stuck.
 *
 * Build (x86):
 *   clang -std=c11 -O2 -pthread -Iinclude -Isrc -o build/diag_mixed \
 *     experiments/diag_mixed.c src/cogo/{context,scheduler,sync,chan,spsc,timer}.c \
 *     src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S
 */
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "cogo_all.h"

static cogo_mutex mux  = COGO_MUTEX_INIT;
static atomic_int  stage;
static atomic_int  round_now;
static atomic_int  unlocked_ok;   /* coro_side's unlock() returned OK  */
static atomic_int  hung;          /* set by watchdog when round stalls */

static void msleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, 0);
}

/* print per-thread kernel wait channel + state; no root needed */
static void dump_threads(void)
{
    DIR *d = opendir("/proc/self/task");
    if (!d) {
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') {
            continue;
        }
        char p[128], buf[256];
        snprintf(p, sizeof p, "/proc/self/task/%s/stat", e->d_name);
        FILE *f = fopen(p, "r");
        char state = '?';
        if (f) {
            /* stat: state is the 3rd field, after "pid (comm)" */
            int  pid;
            char comm[64];
            if (fscanf(f, "%d %63s %c", &pid, comm, &state) != 3) {
                state = '?';
            }
            fclose(f);
        }
        snprintf(p, sizeof p, "/proc/self/task/%s/wchan", e->d_name);
        f = fopen(p, "r");
        buf[0] = 0;
        if (f) {
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            if (n > 0 && buf[n - 1] == '\n') {
                buf[n - 1] = 0;
            }
            fclose(f);
        }
        printf("  tid=%s state=%c wchan=%s\n", e->d_name, state, buf);
    }
    closedir(d);
    fflush(stdout);
}

/* worker-side coroutine: take lock, hold 2ms, release; then re-take. */
static cogo_result coro_side(void *ctx)
{
    (void)ctx;
    cogo_result r = cogo_mutex_lock(&mux);
    if (r != COGO_OK) {
        atomic_store(&stage, -1);
        return COGO_EAGAIN;
    }
    atomic_store(&stage, 1);
    msleep_ms(2);                       /* hold briefly */
    r = cogo_mutex_unlock(&mux);
    atomic_store(&unlocked_ok, r == COGO_OK);
    if (r != COGO_OK) {
        atomic_store(&stage, -2);
        return COGO_EAGAIN;
    }
    while (atomic_load(&stage) < 2) {
        cogo_yield();
    }
    r = cogo_mutex_lock(&mux);
    if (r != COGO_OK) {
        atomic_store(&stage, -3);
        return COGO_EAGAIN;
    }
    atomic_store(&stage, 3);
    cogo_mutex_unlock(&mux);
    return COGO_OK;
}

/* OS-thread side: block on the mutex, then release.
 * Wait until the coroutine holds the lock first: if the OS thread
 * races ahead and takes a free lock, it sets stage=2 before the
 * coroutine sets stage=1, and the coroutine's `while (stage < 2)`
 * spin then hangs forever (test-protocol race, not a mutex bug). */
static void *os_side(void *ctx)
{
    (void)ctx;
    while (atomic_load(&stage) < 1) {
        sched_yield();
    }
    cogo_result r = cogo_mutex_lock(&mux);
    if (r != COGO_OK) {
        atomic_store(&stage, -4);
        return NULL;
    }
    atomic_store(&stage, 2);
    cogo_mutex_unlock(&mux);
    return NULL;
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 300;

    cogo_scheduler *s = cogo_default_scheduler();
    cogo_result      sr = cogo_scheduler_start(s, 1, 1);
    if (sr != COGO_OK) {
        printf("scheduler_start=%d\n", (int)sr);
        return 1;
    }

    for (int i = 0; i < rounds; i++) {
        atomic_store(&stage, 0);
        atomic_store(&unlocked_ok, 0);
        atomic_store(&round_now, i);
        atomic_store(&hung, 0);
        cogo_go(coro_side, NULL);
        pthread_t th;
        int rc = pthread_create(&th, NULL, os_side, NULL);
        if (rc != 0) {
            printf("ROUND %d pthread_create rc=%d\n", i, rc);
            fflush(stdout);
        }

        /* soft deadline 2s; heartbeat every 500ms afterwards */
        for (int ms = 0; ms < 10000; ms += 50) {
            int st = atomic_load(&stage);
            if (st == 3) {
                break;
            }
            if (ms >= 2000 && !atomic_exchange(&hung, 1)) {
                printf("ROUND %d STALL: stage=%d locked=%d unlocked=%d "
                       "elapsed=%dms\n",
                       i, st, cogo_mutex_is_locked(&mux),
                       atomic_load(&unlocked_ok), ms);
                dump_threads();
                fflush(stdout);
            }
            if (atomic_load(&hung) && ms % 500 == 0) {
                printf("ROUND %d still: stage=%d locked=%d unlocked=%d "
                       "elapsed=%dms\n",
                       i, st, cogo_mutex_is_locked(&mux),
                       atomic_load(&unlocked_ok), ms);
                fflush(stdout);
            }
            msleep_ms(50);
        }

        int st = atomic_load(&stage);
        pthread_join(th, NULL);
        if (st != 3) {
            printf("ROUND %d FAILED stage=%d\n", i, st);
            fflush(stdout);
            return 1;
        }
    }

    printf("MIXED %d rounds ALL OK\n", rounds);
    cogo_scheduler_stop(s);
    return 0;
}
