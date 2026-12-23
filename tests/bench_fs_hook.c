/*
 * bench_fs_hook.c - Linux FILE hook (io_uring) vs non-hook benchmark.
 *
 * Same shape as win_hook_compare.c: one coroutine on one worker does random
 * 4 KiB reads from a 64 MiB file via pread(); "nohook" leaves the FILE
 * target uninstalled (pread goes straight to the raw syscall), "hook"
 * installs COGO_HOOK_TARGET_FILE and repeats the identical workload.
 * cached: 100000 ops, O_RDONLY, file warmed before each rep.
 * direct: 16000 ops, O_DIRECT + aligned buffer.
 * Prints RESULT lines with wall IOPS, ns/op and process CPU ms.  3 reps,
 * median taken by the caller (or scripts).  Override via env:
 *   FS_HOOK_DIR, FS_HOOK_CACHED_OPS, FS_HOOK_DIRECT_OPS, FS_HOOK_FILE
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cogo/cogo.h"
#include "cogo/netio.h"
#include "cogo/sync.h"

#define BLK 4096u
#define FILE_SIZE (64u * 1024u * 1024u)

static char g_path[1024];

static double mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static double cpu_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static inline uint8_t pat_byte(uint64_t off)
{
    return (uint8_t)((off * 131u + (off >> 8) * 17u + 0x5au) & 0xffu);
}

static int verify_block(const unsigned char *buf, size_t len, uint64_t off)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != pat_byte(off + i)) {
            fprintf(stderr, "verify mismatch off=%llu i=%zu got=%02x want=%02x\n",
                    (unsigned long long)off, i, buf[i], pat_byte(off + i));
            return -1;
        }
    }
    return 0;
}

static int fill_pattern_file(const char *path, size_t size)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "fopen fill failed: %s\n", strerror(errno));
        return -1;
    }
    const size_t chunk = 1u << 20;
    unsigned char *buf = (unsigned char *)malloc(chunk);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    for (size_t base = 0; base < size; base += chunk) {
        size_t n = size - base < chunk ? size - base : chunk;
        for (size_t i = 0; i < n; i++) buf[i] = pat_byte((uint64_t)(base + i));
        if (fwrite(buf, 1, n, fp) != n) {
            fprintf(stderr, "fwrite fill failed\n");
            free(buf);
            fclose(fp);
            return -1;
        }
    }
    fflush(fp);
    fclose(fp);
    free(buf);
    return 0;
}

static int warm_cache_file(const char *path, size_t size)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "fopen warm failed: %s\n", strerror(errno));
        return -1;
    }
    const size_t chunk = 1u << 20;
    unsigned char *buf = (unsigned char *)malloc(chunk);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    size_t got = 0;
    for (size_t base = 0; base < size; base += chunk) {
        size_t n = size - base < chunk ? size - base : chunk;
        if (fread(buf, 1, n, fp) != n) {
            fprintf(stderr, "fread warm failed\n");
            free(buf);
            fclose(fp);
            return -1;
        }
        got += n;
    }
    free(buf);
    fclose(fp);
    return got == size ? 0 : -1;
}

typedef struct task_box {
    int (*fn)(void *);
    void *arg;
    int ok;
    cogo_waitgroup wg;
    int started;
} task_box;

static cogo_result task_tramp(void *p)
{
    task_box *b = (task_box *)p;
    b->ok = b->fn(b->arg);
    b->started = 1;
    cogo_waitgroup_done(&b->wg);
    return COGO_OK;
}

static int run_sync(int (*fn)(void *), void *arg)
{
    task_box b;
    memset(&b, 0, sizeof(b));
    b.fn = fn;
    b.arg = arg;
    cogo_waitgroup_init(&b.wg);
    cogo_waitgroup_add(&b.wg, 1);
    if (cogo_go(task_tramp, &b) == 0) {
        fprintf(stderr, "cogo_go failed\n");
        cogo_waitgroup_destroy(&b.wg);
        return -1;
    }
    cogo_waitgroup_wait(&b.wg);
    cogo_waitgroup_destroy(&b.wg);
    return b.started ? b.ok : -1;
}

typedef struct bench_ctx {
    const char *mode;
    const char *cache;
    int rep;
    int ops;
    int direct;
} bench_ctx;

static uint64_t next_rand(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *s = x;
    return x * 2685821657736338717ull;
}

static int bench_task(void *arg)
{
    bench_ctx *b = (bench_ctx *)arg;
    int flags = O_RDONLY | (b->direct ? O_DIRECT : 0);
    int fd = open(g_path, flags);
    if (fd < 0) {
        fprintf(stderr, "%s open(%s) failed: %s\n", b->mode,
                b->direct ? "O_DIRECT" : "O_RDONLY", strerror(errno));
        return -1;
    }
    void *buf = NULL;
    if (posix_memalign(&buf, BLK, BLK) != 0 || !buf) {
        fprintf(stderr, "posix_memalign failed\n");
        close(fd);
        return -1;
    }
    uint64_t *offs = (uint64_t *)malloc((size_t)b->ops * sizeof(uint64_t));
    if (!offs) {
        free(buf);
        close(fd);
        return -1;
    }
    uint64_t st = 0x9e3779b97f4a7c15ull + (uint64_t)b->rep * 1000003ull;
    uint64_t nblk = FILE_SIZE / BLK;
    for (int i = 0; i < b->ops; i++) offs[i] = (next_rand(&st) % nblk) * BLK;

    int verify = 1;
    int fail = 0;
    double t0 = mono_ns();
    double c0 = cpu_ms();
    for (int i = 0; i < b->ops; i++) {
        ssize_t r = pread(fd, buf, BLK, (off_t)offs[i]);
        if (r != (ssize_t)BLK) {
            fprintf(stderr, "%s pread failed off=%llu r=%zd errno=%d\n",
                    b->mode, (unsigned long long)offs[i], r, errno);
            fail = 1;
            break;
        }
        if (verify) {
            if (verify_block((unsigned char *)buf, BLK, offs[i]) != 0) {
                fail = 1;
                break;
            }
            verify = 0;
        }
    }
    double c1 = cpu_ms();
    double t1 = mono_ns();
    close(fd);
    free(buf);
    free(offs);
    if (fail) return -1;
    double wall_ns = t1 - t0;
    printf("RESULT cache=%s mode=%s rep=%d ops=%d iops=%.0f ns_per_op=%.1f cpu_ms=%.1f\n",
           b->cache, b->mode, b->rep, b->ops,
           (double)b->ops * 1e9 / wall_ns, wall_ns / (double)b->ops, c1 - c0);
    fflush(stdout);
    return 0;
}

typedef struct conc_run {
    const char *mode;
    int rep;
    int tasks;
    int ops_per_task;
    int fail;
} conc_run;

typedef struct conc_task_arg {
    conc_run *run;
    int id;
    cogo_waitgroup *wg;
} conc_task_arg;

static cogo_result conc_worker(void *p)
{
    conc_task_arg *a = (conc_task_arg *)p;
    conc_run *run = a->run;
    int fail = 0;
    int fd = open(g_path, O_RDONLY | O_DIRECT);
    if (fd < 0) {
        fprintf(stderr, "%s_conc task %d open failed: %s\n", run->mode, a->id,
                strerror(errno));
        fail = 1;
    }
    void *buf = NULL;
    if (!fail && (posix_memalign(&buf, BLK, BLK) != 0 || !buf)) {
        fprintf(stderr, "conc posix_memalign failed\n");
        fail = 1;
    }
    uint64_t st = 0x9e3779b97f4a7c15ull + (uint64_t)run->rep * 1000003ull +
                  (uint64_t)a->id * 7919ull;
    uint64_t nblk = FILE_SIZE / BLK;
    for (int i = 0; i < run->ops_per_task && !fail; i++) {
        uint64_t off = (next_rand(&st) % nblk) * BLK;
        ssize_t r = pread(fd, buf, BLK, (off_t)off);
        if (r != (ssize_t)BLK) {
            fprintf(stderr, "%s_conc task %d pread failed off=%llu r=%zd errno=%d\n",
                    run->mode, a->id, (unsigned long long)off, r, errno);
            fail = 1;
            break;
        }
        if (i == 0 && verify_block((unsigned char *)buf, BLK, off) != 0) {
            fail = 1;
            break;
        }
    }
    free(buf);
    if (fd >= 0) close(fd);
    if (fail) run->fail = 1;
    cogo_waitgroup_done(a->wg);
    return COGO_OK;
}

static int conc_run_task(void *p)
{
    conc_run *run = (conc_run *)p;
    conc_task_arg *args = (conc_task_arg *)calloc((size_t)run->tasks,
                                                  sizeof(conc_task_arg));
    if (!args) return -1;
    cogo_waitgroup wg;
    cogo_waitgroup_init(&wg);
    cogo_waitgroup_add(&wg, run->tasks);
    for (int i = 0; i < run->tasks; i++) {
        args[i].run = run;
        args[i].id = i;
        args[i].wg = &wg;
    }
    double t0 = mono_ns();
    double c0 = cpu_ms();
    for (int i = 0; i < run->tasks; i++) {
        if (cogo_go(conc_worker, &args[i]) == 0) {
            fprintf(stderr, "conc cogo_go failed\n");
            run->fail = 1;
            cogo_waitgroup_done(&wg);
        }
    }
    cogo_waitgroup_wait(&wg);
    double c1 = cpu_ms();
    double t1 = mono_ns();
    cogo_waitgroup_destroy(&wg);
    free(args);
    if (run->fail) return -1;
    int total = run->tasks * run->ops_per_task;
    double wall_ns = t1 - t0;
    printf("RESULT cache=direct mode=%s_conc tasks=%d rep=%d ops=%d iops=%.0f ns_per_op=%.1f cpu_ms=%.1f\n",
           run->mode, run->tasks, run->rep, total,
           (double)total * 1e9 / wall_ns, wall_ns / (double)total, c1 - c0);
    fflush(stdout);
    return 0;
}

static int hook_smoke_task(void *arg)
{
    (void)arg;
    int fail = 0;
    int fd = open(g_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "hook smoke open failed: %s\n", strerror(errno));
        return -1;
    }
    unsigned char *buf = (unsigned char *)malloc(BLK);
    if (!buf) {
        close(fd);
        return -1;
    }
    /* sequential read path (lseek + read) */
    off_t off0 = (off_t)(12345ull * BLK);
    if (lseek(fd, off0, SEEK_SET) != off0) {
        fprintf(stderr, "hook smoke lseek failed\n");
        fail = 1;
    } else {
        ssize_t r = read(fd, buf, BLK);
        if (r != (ssize_t)BLK || verify_block(buf, BLK, (uint64_t)off0) != 0) {
            fprintf(stderr, "hook smoke sequential read failed r=%zd\n", r);
            fail = 1;
        }
    }
    /* pread path */
    for (int i = 0; i < 32 && !fail; i++) {
        uint64_t off = (uint64_t)(i * 777ull) * BLK % FILE_SIZE;
        ssize_t r = pread(fd, buf, BLK, (off_t)off);
        if (r != (ssize_t)BLK || verify_block(buf, BLK, off) != 0) {
            fprintf(stderr, "hook smoke pread failed off=%llu r=%zd\n",
                    (unsigned long long)off, r);
            fail = 1;
        }
    }
    free(buf);
    close(fd);
    printf("hook correctness %s\n", fail ? "FAIL" : "PASS");
    fflush(stdout);
    return fail ? -1 : 0;
}

int main(int argc, char **argv)
{
    int reps = argc > 1 ? atoi(argv[1]) : 3;
    if (reps < 1) reps = 1;
    if (reps > 32) reps = 32;
    int cached_ops = getenv("FS_HOOK_CACHED_OPS")
                         ? atoi(getenv("FS_HOOK_CACHED_OPS"))
                         : 100000;
    int direct_ops = getenv("FS_HOOK_DIRECT_OPS")
                         ? atoi(getenv("FS_HOOK_DIRECT_OPS"))
                         : 16000;
    int tasks = getenv("FS_HOOK_TASKS") ? atoi(getenv("FS_HOOK_TASKS")) : 8;
    if (tasks < 1) tasks = 1;
    if (tasks > 64) tasks = 64;
    if (direct_ops < tasks) direct_ops = tasks;
    const char *file_env = getenv("FS_HOOK_FILE");
    if (file_env && file_env[0]) {
        snprintf(g_path, sizeof(g_path), "%s", file_env);
    } else {
        const char *dir_env = getenv("FS_HOOK_DIR");
        const char *dir = (dir_env && dir_env[0]) ? dir_env : ".";
        snprintf(g_path, sizeof(g_path), "%s/fs_hook_compare.bin", dir);
    }

    if (fill_pattern_file(g_path, FILE_SIZE) != 0 ||
        warm_cache_file(g_path, FILE_SIZE) != 0) {
        fprintf(stderr, "fill/warm failed\n");
        return 1;
    }
    if (cogo_start(1, 1, NULL) != COGO_OK) {
        fprintf(stderr, "cogo_start failed\n");
        return 2;
    }

    for (int rep = 0; rep < reps; rep++) {
        for (int c = 0; c < 2; c++) {
            bench_ctx b;
            memset(&b, 0, sizeof(b));
            b.mode = "nohook";
            b.cache = c == 0 ? "cached" : "direct";
            b.rep = rep;
            b.direct = (c == 1);
            b.ops = c == 0 ? cached_ops : direct_ops;
            if (c == 0 && warm_cache_file(g_path, FILE_SIZE) != 0) return 1;
            if (run_sync(bench_task, &b) != 0) {
                fprintf(stderr, "nohook bench failed\n");
                return 1;
            }
        }
        conc_run cr;
        memset(&cr, 0, sizeof(cr));
        cr.mode = "nohook";
        cr.rep = rep;
        cr.tasks = tasks;
        cr.ops_per_task = direct_ops / tasks;
        if (run_sync(conc_run_task, &cr) != 0) {
            fprintf(stderr, "nohook conc bench failed\n");
            return 1;
        }
    }

    cogo_result hr = cogo_hook_install(COGO_HOOK_TARGET_FILE);
    printf("cogo_hook_install(FILE)=%d active_open=%d active_pread=%d installed=%d\n",
           (int)hr, cogo_netio_hook_active("open"),
           cogo_netio_hook_active("pread"), cogo_netio_is_installed());
    if (hr != COGO_OK) return 3;
    if (run_sync(hook_smoke_task, NULL) != 0) {
        cogo_netio_uninstall();
        return 4;
    }

    for (int rep = 0; rep < reps; rep++) {
        for (int c = 0; c < 2; c++) {
            bench_ctx b;
            memset(&b, 0, sizeof(b));
            b.mode = "hook";
            b.cache = c == 0 ? "cached" : "direct";
            b.rep = rep;
            b.direct = (c == 1);
            b.ops = c == 0 ? cached_ops : direct_ops;
            if (c == 0 && warm_cache_file(g_path, FILE_SIZE) != 0) return 1;
            if (run_sync(bench_task, &b) != 0) {
                fprintf(stderr, "hook bench failed\n");
                cogo_netio_uninstall();
                return 1;
            }
        }
        conc_run cr;
        memset(&cr, 0, sizeof(cr));
        cr.mode = "hook";
        cr.rep = rep;
        cr.tasks = tasks;
        cr.ops_per_task = direct_ops / tasks;
        if (run_sync(conc_run_task, &cr) != 0) {
            fprintf(stderr, "hook conc bench failed\n");
            cogo_netio_uninstall();
            return 1;
        }
    }

    cogo_netio_uninstall();
    unlink(g_path);
    return 0;
}
