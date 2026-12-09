/*
 * tests/smoke_context.c - context-layer (fcontext) validation, milestone 1.
 *
 * Validates the raw vendored boost asm through the cogo wrapper:
 *   1. fresh-context bootstrap: the entry trampoline receives
 *      {caller_ctx, arg} exactly as documented
 *   2. handle refresh: a context's handle changes on every suspend; we
 *      always resume with the handle from the most recent transfer
 *      (resuming a stale handle is the classic corruption this must catch)
 *   3. stack isolation: two coroutines on separate 1 MB stacks keep private
 *      data intact across 2M switches
 *   4. exit path: the body exits with a one-way jump; nothing ever resumes
 *      a finished context (returning would hit the asm's _exit(0))
 *
 * Benchmark printed: 2,000,000 switches, wall time, ns/switch.
 */
#define _POSIX_C_SOURCE 199309L /* clock_gettime/CLOCK_MONOTONIC under -std=c11 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h> /* QueryPerformanceCounter: MSVC has no clock_gettime */
#endif
#include <time.h>

#include "context.h"

#define STACK_SIZE (1u * 1024u * 1024u)
#define ROUNDS     1000000L

typedef struct coro {
    cogo_fctx     handle;   /* this coroutine's current suspended context   */
    cogo_fctx     peer;     /* where we jump next; refreshed every resume   */
    void         *stack;
    int           id;
    long          switches;
    unsigned char canary[4096];
    int           done;
} coro;

static coro g_a, g_b;

static void ctx_tramp(cogo_transfer t)
{
    coro *self = (coro *)t.data;

    if (t.fctx == NULL || self == NULL || self->id == 0) {
        fprintf(stderr, "bootstrap broken: fctx=%p data=%p\n", t.fctx, t.data);
        exit(2);
    }
    self->peer = t.fctx;
    memset(self->canary, 0xA0 + self->id, sizeof self->canary);

    /* ROUNDS-1 round trips: main performs ROUNDS resumes on us in total
     * (1 bootstrap + ROUNDS-1 returns + 1 final that lands after the loop),
     * and our exit jump rides home on main's last jump. */
    for (long i = 0; i < ROUNDS - 1; i++) {
        cogo_transfer r = cogo_ctx_jump(self->peer, self, NULL);

        if (r.data != (void *)self) {
            fprintf(stderr, "coro %d: resume data mismatch (%p != %p)\n",
                    self->id, r.data, (void *)self);
            exit(2);
        }
        self->peer = r.fctx;
        self->switches++;

        if (self->canary[0] != 0xA0 + self->id ||
            self->canary[sizeof self->canary - 1] != 0xA0 + self->id) {
            fprintf(stderr, "coro %d: canary corrupted after %ld switches\n",
                    self->id, self->switches);
            exit(2);
        }
    }

    self->done = 1;
    cogo_ctx_jump(self->peer, self, NULL);
    fprintf(stderr, "coro %d: resumed after exit jump\n", self->id);
    exit(2);
}

static double now_s(void)
{
#ifdef _WIN32 /* MSVC: no clock_gettime (zig's gnu-compat headers have it, MSVC does not) */
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

int main(void)
{
    memset(&g_a, 0, sizeof g_a);
    memset(&g_b, 0, sizeof g_b);
    g_a.id = 1;
    g_b.id = 2;

    coro *tab[2] = { &g_a, &g_b };
    for (int i = 0; i < 2; i++) {
        coro *c = tab[i];
        c->stack = malloc(STACK_SIZE);
        if (!c->stack) {
            perror("malloc");
            return 1;
        }
        c->handle = cogo_ctx_make((char *)c->stack + STACK_SIZE,
                                  STACK_SIZE, ctx_tramp);
        if (c->handle == NULL) {
            fprintf(stderr, "make_fcontext failed\n");
            return 1;
        }
    }

    double t0 = now_s();
    for (long i = 0; i < ROUNDS; i++) {
        cogo_transfer ta = cogo_ctx_jump(g_a.handle, &g_a, NULL);
        g_a.handle = ta.fctx;
        cogo_transfer tb = cogo_ctx_jump(g_b.handle, &g_b, NULL);
        g_b.handle = tb.fctx;
    }
    double t1 = now_s();

    long jumps = 2L * ROUNDS;
    double ns = (t1 - t0) * 1e9 / (double)jumps;

    if (!g_a.done || !g_b.done) {
        fprintf(stderr, "coroutines did not exit: a.done=%d b.done=%d\n",
                g_a.done, g_b.done);
        return 1;
    }
    if (g_a.switches != ROUNDS - 1 || g_b.switches != ROUNDS - 1) {
        fprintf(stderr, "switch counts wrong: a=%ld b=%ld (want %ld each)\n",
                g_a.switches, g_b.switches, ROUNDS - 1);
        return 1;
    }

    printf("ctx smoke: %ld switches in %.1f ms = %.1f ns/switch\n",
           jumps, (t1 - t0) * 1e3, ns);
    printf("bootstrap OK / handle refresh OK / stack isolation OK / "
           "one-way exit OK\n");
    printf("CTX SMOKE ALL OK\n");
    return 0;
}
