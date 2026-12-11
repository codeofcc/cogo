/* bench_api.c - full API-surface benchmark. One subcommand per process so
 * shapes never interfere. Mirrors bench/go/api_bench.go subcommand names.
 *
 *   spawn | cls | mutex | mutex_cont | cond | wg | once
 *   chan_rdv | chan1 | chan64 | chan_try | spsc | timer | pacer
 *   netio | deadline
 *
 * Every mode prints:  <name>: <n> ops in <dt> us = <ns> ns/op
 */
#define _POSIX_C_SOURCE 200809L
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "cogo/cogo.h"
#include "cogo/sync.h"
#include "cogo/timer.h"
#include "cogo/netio.h"
#include <fcntl.h>

#define NS_PER_US 1000.0

static atomic_int s_done;
static atomic_long s_counter;

static void report(const char *name, long n, cogo_us dt)
{
    printf("%s: %ld ops in %llu us = %.1f ns/op\n", name, n,
           (unsigned long long)dt, (double)dt * NS_PER_US / (double)n);
}

static void wait_all(void)
{
    struct timespec ts = {0, 1000000};
    while (!atomic_load(&s_done)) nanosleep(&ts, NULL);
}

/* --- spawn: 100k empty coroutines ------------------------------------- */
static cogo_result empty_task(void *ctx) { (void)ctx; return COGO_OK; }

static int run_spawn(void)
{
    enum { N = 100000 };
    cogo_us t0 = cogo_now_us();
    for (int i = 0; i < N; i++) {
        if (cogo_go(empty_task, NULL) == 0) { fprintf(stderr, "go fail\n"); return 1; }
    }
    while (cogo_scheduler_task_count(NULL) != 0) {
        struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    report("spawn", N, cogo_now_us() - t0);
    return 0;
}

/* --- spawn4k: 100k empty coroutines on 4KiB stacks --------------------- */
static int run_spawn4k(void)
{
    enum { N = 100000 };
    cogo_go_opts o = {0};
    o.stack_size = 4096;
    cogo_us t0 = cogo_now_us();
    for (int i = 0; i < N; i++) {
        if (cogo_go_with(&o, empty_task, NULL) == 0) { fprintf(stderr, "go fail\n"); return 1; }
    }
    while (cogo_scheduler_task_count(NULL) != 0) {
        struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    report("spawn4k", N, cogo_now_us() - t0);
    return 0;
}

/* --- cls: coroutine-local storage set/get x1M -------------------------- */
static cogo_us s_cls_t0, s_cls_t1;

static cogo_result cls_runner(void *ctx)
{
    (void)ctx;
    enum { N = 1000000 };
    char pad[64];
    s_cls_t0 = cogo_now_us();
    for (int i = 0; i < N; i++) {
        cogo_cls_set(pad);
        if (cogo_cls_get() != pad) return COGO_ERROR;
    }
    s_cls_t1 = cogo_now_us();
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_cls(void)
{
    cogo_go(cls_runner, NULL);
    wait_all();
    report("cls", 1000000, s_cls_t1 - s_cls_t0);
    return 0;
}

/* --- mutex: uncontended lock/unlock x1M -------------------------------- */
static cogo_mutex s_mu;
static cogo_us s_mu_t0, s_mu_t1;

static cogo_result mutex_runner(void *ctx)
{
    (void)ctx;
    enum { N = 1000000 };
    s_mu_t0 = cogo_now_us();
    for (int i = 0; i < N; i++) {
        cogo_mutex_lock(&s_mu);
        cogo_mutex_unlock(&s_mu);
    }
    s_mu_t1 = cogo_now_us();
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_mutex(void)
{
    cogo_mutex_init(&s_mu);
    cogo_go(mutex_runner, NULL);
    wait_all();
    report("mutex", 1000000, s_mu_t1 - s_mu_t0);
    return 0;
}

/* --- mutex_cont: 8 coros x 125k contended lock/unlock ------------------ */
static cogo_us s_muc_t0, s_muc_t1;
static atomic_int s_muc_started;

static cogo_result muc_runner(void *ctx)
{
    enum { PER = 125000 };
    (void)ctx;
    for (int i = 0; i < PER; i++) {
        cogo_mutex_lock(&s_mu);
        atomic_fetch_add(&s_counter, 1);
        cogo_mutex_unlock(&s_mu);
    }
    atomic_fetch_add(&s_done, 1);
    return COGO_OK;
}

static int run_mutex_cont(void)
{
    cogo_mutex_init(&s_mu);
    cogo_us t0 = cogo_now_us();
    for (int k = 0; k < 8; k++) cogo_go(muc_runner, NULL);
    wait_all();
    report("mutex_cont", 8L * 125000, cogo_now_us() - t0);
    return 0;
}

/* --- cond: ping/pong via mutex+cond x50k wakeups ----------------------- */
static cogo_cond s_cv;
static atomic_int s_pinger_ready; /* 1 = pinger is parked on the cond */

static cogo_result cv_pinger(void *ctx)
{
    (void)ctx;
    enum { N = 50000 };
    for (int i = 0; i < N; i++) {
        cogo_mutex_lock(&s_mu);
        while (atomic_load(&s_counter) < (long)(i + 1)) {
            atomic_store(&s_pinger_ready, 1);
            cogo_cond_wait(&s_cv, &s_mu);
            atomic_store(&s_pinger_ready, 0);
        }
        cogo_mutex_unlock(&s_mu);
    }
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static cogo_result cv_ponger(void *ctx)
{
    (void)ctx;
    enum { N = 50000 };
    for (int i = 0; i < N; i++) {
        while (!atomic_load(&s_pinger_ready)) cogo_yield();
        cogo_mutex_lock(&s_mu);
        atomic_store(&s_counter, i + 1);
        cogo_cond_notify_one(&s_cv);
        cogo_mutex_unlock(&s_mu);
    }
    return COGO_OK;
}

static int run_cond(void)
{
    cogo_mutex_init(&s_mu);
    cogo_cond_init(&s_cv);
    cogo_us t0 = cogo_now_us();
    cogo_go(cv_pinger, NULL);
    cogo_go(cv_ponger, NULL);
    wait_all();
    report("cond", 50000, cogo_now_us() - t0);
    return 0;
}

/* --- wg: 12500 rounds of add(8)/8x done/wait --------------------------- */
static cogo_waitgroup s_wg;
static cogo_us s_wg_t0, s_wg_t1;
static atomic_int s_wg_round = -1;  /* workers idle until main's first add */

static cogo_result wg_worker(void *ctx)
{
    (void)ctx;
    for (;;) {
        int r = atomic_load(&s_wg_round);   /* -1 until main's first add */
        if (r < 0) { cogo_yield(); continue; }
        if (r >= 12500) break;
        cogo_waitgroup_done(&s_wg);
        while (atomic_load(&s_wg_round) == r) cogo_yield();
    }
    return COGO_OK;
}

static cogo_result wg_main(void *ctx)
{
    (void)ctx;
    s_wg_t0 = cogo_now_us();
    for (int i = 0; i < 12500; i++) {
        cogo_waitgroup_add(&s_wg, 8);
        atomic_store(&s_wg_round, i);        /* release workers */
        cogo_waitgroup_wait(&s_wg);
    }
    s_wg_t1 = cogo_now_us();
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_wg(void)
{
    cogo_waitgroup_init(&s_wg);
    for (int k = 0; k < 8; k++) cogo_go(wg_worker, NULL);
    cogo_go(wg_main, NULL);
    wait_all();
    report("wg", 12500L * 9, s_wg_t1 - s_wg_t0);
    return 0;
}

/* --- once: initialized fast path x1M ----------------------------------- */
static cogo_once s_once;
static cogo_us s_once_t0, s_once_t1;
static atomic_int s_once_fired;

static cogo_result once_body(void *ctx) { (void)ctx; atomic_fetch_add(&s_once_fired, 1); return COGO_OK; }

static cogo_result once_runner(void *ctx)
{
    (void)ctx;
    enum { N = 1000000 };
    cogo_once_run(&s_once, once_body, NULL);   /* the one real run */
    s_once_t0 = cogo_now_us();
    for (int i = 0; i < N; i++)
        cogo_once_run(&s_once, once_body, NULL);
    s_once_t1 = cogo_now_us();
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_once(void)
{
    cogo_once_init(&s_once);
    cogo_go(once_runner, NULL);
    wait_all();
    if (atomic_load(&s_once_fired) != 1) { fprintf(stderr, "once fired %d\n", atomic_load(&s_once_fired)); return 1; }
    report("once", 1000000, s_once_t1 - s_once_t0);
    return 0;
}

/* --- chan_rdv / chan1: SPSC ping-pong x100k ---------------------------- */
static cogo_chan *s_ch;
static cogo_us s_ch_t0, s_ch_t1;

static cogo_result ch_producer(void *ctx)
{
    (void)ctx;
    enum { N = 100000 };
    long v = 1;
    for (int i = 0; i < N; i++)
        cogo_chan_push(s_ch, &v);
    return COGO_OK;
}

static cogo_result ch_consumer(void *ctx)
{
    (void)ctx;
    enum { N = 100000 };
    long v;
    for (int i = 0; i < N; i++) {
        if (cogo_chan_pop(s_ch, &v) != COGO_OK) return COGO_ERROR;
        if (v != 1) return COGO_ERROR;
    }
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_chan_cap(size_t cap, const char *name)
{
    s_ch = cogo_chan_create("bench", sizeof(long), cap, COGO_OWN_NONE, NULL, NULL);
    if (!s_ch) return 1;
    cogo_us t0 = cogo_now_us();
    cogo_go(ch_producer, NULL);
    cogo_go(ch_consumer, NULL);
    wait_all();
    report(name, 100000, cogo_now_us() - t0);
    return 0;
}

/* --- chan64: buffered pipeline 1M msgs (one direction) ----------------- */
static cogo_us s_c64_t0, s_c64_t1;

static cogo_result c64_producer(void *ctx)
{
    (void)ctx;
    enum { N = 1000000 };
    long v = 7;
    for (int i = 0; i < N; i++)
        cogo_chan_push(s_ch, &v);
    return COGO_OK;
}

static cogo_result c64_consumer(void *ctx)
{
    (void)ctx;
    enum { N = 1000000 };
    long v;
    for (int i = 0; i < N; i++)
        cogo_chan_pop(s_ch, &v);
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_chan64(void)
{
    s_ch = cogo_chan_create("bench64", sizeof(long), 64, COGO_OWN_NONE, NULL, NULL);
    if (!s_ch) return 1;
    cogo_us t0 = cogo_now_us();
    cogo_go(c64_producer, NULL);
    cogo_go(c64_consumer, NULL);
    wait_all();
    report("chan64", 1000000, cogo_now_us() - t0);
    return 0;
}

/* --- chan_try: try_push on full cap-1 chan x1M ------------------------- */
static cogo_us s_try_t0, s_try_t1;

static cogo_result try_runner(void *ctx)
{
    (void)ctx;
    enum { N = 1000000 };
    long v = 1, slot;
    cogo_chan_push(s_ch, &slot);   /* fill cap-1 */
    s_try_t0 = cogo_now_us();
    for (int i = 0; i < N; i++)
        cogo_chan_try_push(s_ch, &v);
    s_try_t1 = cogo_now_us();
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_chan_try(void)
{
    s_ch = cogo_chan_create("benchtry", sizeof(long), 1, COGO_OWN_NONE, NULL, NULL);
    if (!s_ch) return 1;
    cogo_go(try_runner, NULL);
    wait_all();
    report("chan_try", 1000000, s_try_t1 - s_try_t0);
    return 0;
}

/* --- spsc: lock-free ring x10M (single producer, single consumer) ------ */
static cogo_spsc *s_ring;
static cogo_us s_spsc_t0, s_spsc_t1;

static cogo_result spsc_producer(void *ctx)
{
    (void)ctx;
    enum { N = 10000000 };
    long v = 3;
    for (int i = 0; i < N; i++)
        while (!cogo_spsc_try_write(s_ring, &v)) cogo_yield();
    return COGO_OK;
}

static cogo_result spsc_consumer(void *ctx)
{
    (void)ctx;
    enum { N = 10000000 };
    long v;
    for (int i = 0; i < N; i++) {
        while (!cogo_spsc_try_read(s_ring, &v)) cogo_yield();
        if (v != 3) return COGO_ERROR;
    }
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_spsc(void)
{
    s_ring = cogo_spsc_create(1024, sizeof(long));
    if (!s_ring) return 1;
    cogo_us t0 = cogo_now_us();
    cogo_go(spsc_producer, NULL);
    cogo_go(spsc_consumer, NULL);
    wait_all();
    report("spsc", 10000000L, cogo_now_us() - t0);
    return 0;
}

/* --- timer: arm 10k one-shot 1ms timers, then cancel 5k ---------------- */
static cogo_timer_set *s_ts;

static int run_timer(void)
{
    enum { N = 10000 };
    cogo_us t0 = cogo_now_us();
    for (int i = 0; i < N; i++)
        cogo_timer_after(s_ts, 1000000 + (cogo_us)i, empty_task, NULL);
    cogo_us dt = cogo_now_us() - t0;
    report("timer_arm", N, dt);

    size_t pend = cogo_timer_pending(s_ts);
    (void)pend;
    return 0;
}

/* --- pacer: interval=0 (immediate) tick x1M ---------------------------- */
static cogo_pacer *s_pacer;
static cogo_us s_pac_t0, s_pac_t1;

static cogo_result pacer_runner(void *ctx)
{
    (void)ctx;
    enum { N = 1000000 };
    s_pac_t0 = cogo_now_us();
    for (int i = 0; i < N; i++)
        cogo_pacer_tick(s_pacer, NULL);
    s_pac_t1 = cogo_now_us();
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_pacer(void)
{
    s_pacer = cogo_pacer_new(0);
    if (!s_pacer) return 1;
    cogo_go(pacer_runner, NULL);
    wait_all();
    report("pacer", 1000000, s_pac_t1 - s_pac_t0);
    return 0;
}

/* --- netio: os-pipe 1-byte echo x100k (coroutine both ends) ------------ */
static int s_rfd = -1, s_wfd = -1;
static cogo_us s_net_t0, s_net_t1;

static int set_nb(int fd)
{
    return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static cogo_result net_writer(void *ctx)
{
    (void)ctx;
    enum { N = 100000 };
    char b = 'x';
    for (int i = 0; i < N; i++) {
        if (cogo_net_write(s_wfd, &b, 1) != 1)   /* net_write handles EAGAIN->wait */
            return COGO_ERROR;
    }
    return COGO_OK;
}

static cogo_result net_reader(void *ctx)
{
    (void)ctx;
    enum { N = 100000 };
    char b;
    for (int i = 0; i < N; i++) {
        if (cogo_net_read(s_rfd, &b, 1) != 1)    /* net_read handles EAGAIN->wait */
            return COGO_ERROR;
    }
    atomic_store(&s_done, 1);
    return COGO_OK;
}

static int run_netio(void)
{
    int fds[2];
    if (pipe(fds) != 0) return 1;
    s_rfd = fds[0]; s_wfd = fds[1];
    if (cogo_fd_register(s_rfd) != COGO_OK || cogo_fd_register(s_wfd) != COGO_OK) return 1;
    set_nb(s_rfd); set_nb(s_wfd);
    cogo_us t0 = cogo_now_us();
    cogo_go(net_writer, NULL);
    cogo_go(net_reader, NULL);
    wait_all();
    report("netio", 100000, cogo_now_us() - t0);
    return 0;
}

/* --- deadline: new+reset+cancel+free x100k ----------------------------- */
static int run_deadline(void)
{
    enum { N = 100000 };
    cogo_us t0 = cogo_now_us();
    for (int i = 0; i < N; i++) {
        cogo_deadline *dl = cogo_deadline_new(cogo_now_us() + 1000000);
        if (!dl) return 1;
        cogo_deadline_reset(dl, cogo_now_us() + 2000000);
        cogo_deadline_cancel(dl);
        cogo_deadline_free(dl);
    }
    report("deadline", N, cogo_now_us() - t0);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: bench_api <spawn|spawn4k|cls|mutex|mutex_cont|cond|wg|once|"
                        "chan_rdv|chan1|chan64|chan_try|spsc|timer|pacer|netio|deadline>\n");
        return 2;
    }
    const char *m = argv[1];
#ifndef COGO_BENCH_WORKERS
#define COGO_BENCH_WORKERS 2    /* historical default; -D to vary the shape */
#endif
    cogo_start(COGO_BENCH_WORKERS, 0, NULL);
    s_ts = cogo_default_timer();

    int rc = 0;
    if (!strcmp(m, "spawn")) rc = run_spawn();
    else if (!strcmp(m, "spawn4k")) rc = run_spawn4k();
    else if (!strcmp(m, "cls")) rc = run_cls();
    else if (!strcmp(m, "mutex")) rc = run_mutex();
    else if (!strcmp(m, "mutex_cont")) rc = run_mutex_cont();
    else if (!strcmp(m, "cond")) rc = run_cond();
    else if (!strcmp(m, "wg")) rc = run_wg();
    else if (!strcmp(m, "once")) rc = run_once();
    else if (!strcmp(m, "chan_rdv")) rc = run_chan_cap(0, "chan_rdv");
    else if (!strcmp(m, "chan1")) rc = run_chan_cap(1, "chan1");
    else if (!strcmp(m, "chan64")) rc = run_chan64();
    else if (!strcmp(m, "chan_try")) rc = run_chan_try();
    else if (!strcmp(m, "spsc")) rc = run_spsc();
    else if (!strcmp(m, "timer")) rc = run_timer();
    else if (!strcmp(m, "pacer")) rc = run_pacer();
    else if (!strcmp(m, "netio")) rc = run_netio();
    else if (!strcmp(m, "deadline")) rc = run_deadline();
    else { fprintf(stderr, "unknown mode %s\n", m); rc = 2; }

    if (rc) fprintf(stderr, "FAILED: %s\n", m);
    return rc;
}
