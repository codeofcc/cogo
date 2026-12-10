/* bench_mem.c - resident-coroutine memory footprint.
 * Mirrors bench/go/mem_bench.go: N coroutines, each holding 64B private
 * state, parked once (woken by main), then exit. Reads VmRSS/VmSize from
 * /proc/self/status around the parked phase. Stack size via argv[1] in KiB
 * (0 = library default 1MB).
 */
#define _POSIX_C_SOURCE 199309L
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cogo/cogo.h"

#define N 100000

static atomic_int s_parked;   /* tasks that reached suspend */
static atomic_int s_done;
static cogo_suspend_token s_tok[N];

static cogo_result parker(void *ctx)
{
    intptr_t i = (intptr_t)ctx;
    static __thread char pad_state[64]; /* 64B private state */
    memset(pad_state, (int)(i & 0xff), sizeof pad_state);
    s_tok[i].task_id = cogo_current_task_id();
    s_tok[i].epoch = 0;
    atomic_fetch_add(&s_parked, 1);
    cogo_suspend(); /* parked until main wakes us */
    atomic_fetch_add(&s_done, 1);
    return COGO_OK;
}

static void rss_kb(int *rss, int *size)
{
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    *rss = *size = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "VmRSS:", 6)) *rss = atoi(line + 6);
        if (!strncmp(line, "VmSize:", 7)) *size = atoi(line + 7);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    int stack_kib = (argc > 1) ? atoi(argv[1]) : 0;
    cogo_start(2, 0, NULL);
    int base_rss, base_size, rss, size;
    rss_kb(&base_rss, &base_size);

    struct timespec ts = {0, 1000000};
    for (intptr_t i = 0; i < N; i++) {
        cogo_go_opts o = {0};
        o.stack_size = (uint32_t)((size_t)stack_kib * 1024); /* 0 = default */
        if (cogo_go_with(&o, parker, (void *)i) == (cogo_id)0) {
            fprintf(stderr, "go failed at %ld\n", (long)i);
            return 1;
        }
    }
    while (atomic_load(&s_parked) < N) nanosleep(&ts, NULL);
    rss_kb(&rss, &size);
    printf("mem: %d coros resident (stack=%s), parked phase:\n", N,
           stack_kib ? "sized" : "default-1MB");
    printf("  base RSS=%d KB, resident RSS=%d KB -> %.0f B/coro\n",
           base_rss, rss, (double)(rss - base_rss) * 1024.0 / N);
    printf("  VmSize %d->%d KB -> %.0f KB/coro virtual\n",
           base_size, size, (double)(size - base_size) / N);

    for (int i = 0; i < N; i++) cogo_wakeup(s_tok[i], NULL, NULL);
    while (atomic_load(&s_done) < N) nanosleep(&ts, NULL);
    return 0;
}
