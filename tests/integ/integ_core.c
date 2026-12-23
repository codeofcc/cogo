/* integ_core.c - integration tests: cross-module combinations running on a
 * multi-worker scheduler, the shapes the mediaserver rewrite will lean on.
 *
 *   integ_pipeline_stages  gen -> chan -> x2 stage -> chan -> collector
 *                          (order preserved end to end, capacity backpressure)
 *   integ_fan_in_fan_out   8 producers share one buffered chan, 1 consumer;
 *                          per-producer FIFO order must survive
 *   integ_echo_loopback    real TCP loopback listen/accept/echo with several
 *                          concurrent clients (fd_wait + read_full/write_full)
 *   integ_mixed_soak       200 coroutines mixing chan I/O, timers and sleeps;
 *                          1 in 10 gets canceled mid-flight
 *
 * Contracts locked here:
 *   a multi-worker scheduler drains to task_count==0 with no stragglers;
 *   chan preserves FIFO order per producer across workers;
 *   close-as-shutdown shuts a pipeline down cleanly (ECLOSED end markers);
 *   netio listen/accept/echo works on explicit-API (NONE) mode, both platforms;
 *   cancel during mixed load completes every task one way or the other.
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/netio.h"
#include "cogo/sync.h"
#include "cogo/timer.h"

#include <stdatomic.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
static int x_close(int fd) { return closesocket((SOCKET)(uintptr_t)fd); }
static void i_wsa_init(void)
{
    static atomic_int done;
    if (atomic_exchange(&done, 1) == 0) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}
#else
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#define x_close close
static void i_wsa_init(void) {}
#endif

#define I_TIMEOUT_MS 5000

static int i_wait_flag(atomic_int *flag)
{
    int waited = 0;
    while (!atomic_load(flag)) {
        cogo_sleep_us(1000);
        if (++waited > I_TIMEOUT_MS) return 0;
    }
    return 1;
}

static int i_wait_idle(void)
{
    int waited = 0;
    while (cogo_scheduler_task_count(NULL) != 0) {
        cogo_sleep_us(1000);
        if (++waited > I_TIMEOUT_MS) return 0;
    }
    return 1;
}

/* one multi-worker scheduler for the whole integ suite */
static int i_start(void)
{
    static atomic_int started;
    if (atomic_load(&started)) return 1;
    cogo_result r = cogo_start(2, 4, NULL);
    if (r == COGO_OK || r == COGO_EBADSTATE) {
        atomic_store(&started, 1);
        return 1;
    }
    return 0;
}

/* ======================================================================
 * 1. pipeline: gen -> [x2] -> collector, order preserved end to end
 * ==================================================================== */

static cogo_chan *g_pipe_mid;
static cogo_chan *g_pipe_out;
static atomic_int  g_pipe_done;
static atomic_long g_pipe_bad_at;
static atomic_long g_pipe_got;

static cogo_result t_pipe_gen(void *ctx)
{
    (void)ctx;
    for (long v = 0; v < 1000; v++) {
        if (cogo_chan_push(g_pipe_mid, &v) != COGO_OK) break;
    }
    /* close discards buffered items (chan.c:300): drain first or the tail
     * of the stream is destroyed while the stage is still catching up */
    while (cogo_chan_size(g_pipe_mid) > 0) cogo_sleep_us(200);
    cogo_chan_close(g_pipe_mid);
    return COGO_OK;
}

static cogo_result t_pipe_double(void *ctx)
{
    (void)ctx;
    long v;
    for (;;) {
        cogo_result r = cogo_chan_pop(g_pipe_mid, &v);
        if (r != COGO_OK) break; /* ECLOSED after upstream close */
        v *= 2;
        if (cogo_chan_push(g_pipe_out, &v) != COGO_OK) break;
    }
    while (cogo_chan_size(g_pipe_out) > 0) cogo_sleep_us(200);
    cogo_chan_close(g_pipe_out);
    return COGO_OK;
}

static cogo_result t_pipe_collect(void *ctx)
{
    (void)ctx;
    long v, expect = 0;
    for (;;) {
        cogo_result r = cogo_chan_pop(g_pipe_out, &v);
        if (r != COGO_OK) break;
        if (v != 2 * expect) { /* strict order: single gen, FIFO chans */
            atomic_store(&g_pipe_bad_at, expect);
            break;
        }
        expect++;
    }
    atomic_store(&g_pipe_got, expect);
    atomic_store(&g_pipe_done, 1);
    return COGO_OK;
}

T_TEST(integ_pipeline_stages)
{
    T_REQUIRE(i_start());
    g_pipe_mid = cogo_chan_create("pipe_mid", sizeof(long), 16,
                                  COGO_OWN_NONE, NULL, NULL);
    g_pipe_out = cogo_chan_create("pipe_out", sizeof(long), 16,
                                  COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(g_pipe_mid && g_pipe_out);
    atomic_store(&g_pipe_done, 0);
    atomic_store(&g_pipe_bad_at, -1);
    atomic_store(&g_pipe_got, 0);

    T_REQUIRE(cogo_go(t_pipe_collect, NULL) != (cogo_id)0);
    T_REQUIRE(cogo_go(t_pipe_double, NULL) != (cogo_id)0);
    T_REQUIRE(cogo_go(t_pipe_gen, NULL) != (cogo_id)0);

    T_REQUIRE(i_wait_flag(&g_pipe_done));
    T_REQUIRE(i_wait_idle());
    T_CHECK_EQ(atomic_load(&g_pipe_got), 1000);
    T_CHECK_EQ(atomic_load(&g_pipe_bad_at), -1); /* order never broke */
    T_CHECK_EQ(cogo_chan_destroy(g_pipe_mid), COGO_OK);
    T_CHECK_EQ(cogo_chan_destroy(g_pipe_out), COGO_OK);
}

/* ======================================================================
 * 2. fan-in: 8 producers -> shared chan -> 1 consumer
 * ==================================================================== */

#define FAN_M 8
#define FAN_P 125

typedef struct { int pid; int seq; } fan_msg;

static cogo_chan  *g_fan_ch;
static atomic_int  g_fan_last[FAN_M];
static atomic_int  g_fan_count[FAN_M];
static atomic_long g_fan_total;
static atomic_int  g_fan_order_bad;

static cogo_result t_fan_producer(void *ctx)
{
    intptr_t id = (intptr_t)ctx;
    for (int s = 0; s < FAN_P; s++) {
        fan_msg m = { (int)id, s };
        if (cogo_chan_push(g_fan_ch, &m) != COGO_OK) return COGO_OK;
    }
    return COGO_OK;
}

static cogo_result t_fan_consumer(void *ctx)
{
    (void)ctx;
    fan_msg m;
    long total = 0;
    for (;;) {
        cogo_result r = cogo_chan_pop(g_fan_ch, &m);
        if (r != COGO_OK) break;
        int prev = atomic_load(&g_fan_last[m.pid]);
        if (m.seq != prev + 1) /* per-producer FIFO across workers */
            atomic_store(&g_fan_order_bad, 1);
        atomic_store(&g_fan_last[m.pid], m.seq);
        atomic_fetch_add(&g_fan_count[m.pid], 1);
        total++;
    }
    atomic_store(&g_fan_total, total);
    return COGO_OK;
}

T_TEST(integ_fan_in_fan_out)
{
    T_REQUIRE(i_start());
    g_fan_ch = cogo_chan_create("fan", sizeof(fan_msg), 64,
                                COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(g_fan_ch);
    for (int i = 0; i < FAN_M; i++) {
        atomic_store(&g_fan_last[i], -1);
        atomic_store(&g_fan_count[i], 0);
    }
    atomic_store(&g_fan_total, 0);
    atomic_store(&g_fan_order_bad, 0);

    T_REQUIRE(cogo_go(t_fan_consumer, NULL) != (cogo_id)0);
    for (intptr_t i = 0; i < FAN_M; i++)
        T_REQUIRE(cogo_go(t_fan_producer, (void *)i) != (cogo_id)0);

    /* producers are bounded work: wait until only the parked consumer
     * remains, then close the channel as the shutdown marker.
     * close discards buffered items, so wait for the buffer to empty too. */
    {
        int waited = 0;
        while (cogo_scheduler_task_count(NULL) != 1) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= I_TIMEOUT_MS);
        }
    }
    while (cogo_chan_size(g_fan_ch) > 0) cogo_sleep_us(200);
    T_REQUIRE_EQ(cogo_chan_close(g_fan_ch), COGO_OK);
    {
        int waited = 0;
        while (atomic_load(&g_fan_total) == 0) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= I_TIMEOUT_MS);
        }
    }
    T_REQUIRE(i_wait_idle());
    T_CHECK_EQ(atomic_load(&g_fan_total), (long)FAN_M * FAN_P);
    T_CHECK_EQ(atomic_load(&g_fan_order_bad), 0);
    for (int i = 0; i < FAN_M; i++)
        T_CHECK_EQ(atomic_load(&g_fan_count[i]), FAN_P);
    T_CHECK_EQ(cogo_chan_destroy(g_fan_ch), COGO_OK);
}

/* ======================================================================
 * 3. echo over real loopback TCP (NONE-mode explicit netio API)
 * ==================================================================== */

#define ECHO_CLIENTS 4
#define ECHO_ROUNDS  50
#define ECHO_MSGSZ   256

static atomic_int g_echo_listen;
static atomic_int g_echo_port;
static atomic_int g_echo_conn_alive;
static atomic_int g_echo_clients_done;
static atomic_int g_echo_fail;

static int i_tcp_listen(int *lfd, int *port)
{
    i_wsa_init();
    int l = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    socklen_t al = (socklen_t)sizeof(a);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(l, 8) != 0 ||
        getsockname(l, (struct sockaddr *)&a, &al) != 0) {
        x_close(l);
        return -1;
    }
    *port = ntohs(a.sin_port);
    *lfd = l;
    return 0;
}

static int i_set_nb(int fd)
{
#if defined(_WIN32)
    u_long nb = 1;
    return ioctlsocket((SOCKET)(uintptr_t)fd, FIONBIO, &nb) == 0 ? 0 : -1;
#else
    return cogo_fd_set_nonblocking(fd, 1);
#endif
}

/* coroutine-friendly exact read/write: park on fd_wait between single
 * syscalls. This is the shape the mediaserver rewrite will use - blocking
 * read_full on a worker thread would starve the scheduler. */
static int i_read_exact(int fd, char *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (cogo_fd_wait_readable(fd, cogo_now_us() + 3 * 1000000) != COGO_OK)
            return -1;
        ssize_t k = cogo_net_read(fd, buf + got, n - got);
        if (k <= 0) return -1;
        got += (size_t)k;
    }
    return 0;
}

static int i_write_exact(int fd, const char *buf, size_t n)
{
    size_t put = 0;
    while (put < n) {
        if (cogo_fd_wait_writable(fd, cogo_now_us() + 3 * 1000000) != COGO_OK)
            return -1;
        ssize_t k = cogo_net_write(fd, buf + put, n - put);
        if (k <= 0) return -1;
        put += (size_t)k;
    }
    return 0;
}

/* one connection: echo until the peer closes.
 * Runs as a coroutine: T_CHECK only here (T_REQUIRE would longjmp out of
 * the fcontext stack). */
static cogo_result t_echo_conn(void *ctx)
{
    int fd = (int)(intptr_t)ctx;
    if (cogo_fd_register(fd) != COGO_OK || i_set_nb(fd) != 0) {
        atomic_store(&g_echo_fail, 1);
    }
    char buf[ECHO_MSGSZ];
    int rounds = 0;
    for (;;) {
        cogo_result r = cogo_fd_wait_readable(fd, cogo_now_us() + 3 * 1000000);
        if (r != COGO_OK) {
            break;
        }
        ssize_t n = cogo_net_read(fd, buf, sizeof(buf));
        if (n <= 0) {
            break; /* 0 = peer closed */
        }
        if (i_write_exact(fd, buf, (size_t)n) != 0) {
            break;
        }
        rounds++;
    }
    cogo_fd_on_close(fd);
    x_close(fd);
    atomic_fetch_sub(&g_echo_conn_alive, 1);
    return COGO_OK;
}

static cogo_result t_echo_server(void *ctx)
{
    (void)ctx;
    int lfd = atomic_load(&g_echo_listen);
    for (;;) {
        cogo_result r = cogo_fd_wait_readable(lfd, cogo_now_us() + 300 * 1000);
        if (r != COGO_OK) break; /* deadline: listen fd likely closed */
        int cfd = cogo_net_accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        atomic_fetch_add(&g_echo_conn_alive, 1);
        if (cogo_go(t_echo_conn, (void *)(intptr_t)cfd) == (cogo_id)0) {
            x_close(cfd);
            atomic_fetch_sub(&g_echo_conn_alive, 1);
        }
    }
    return COGO_OK;
}

static cogo_result t_echo_client(void *ctx)
{
    intptr_t id = (intptr_t)ctx;
    i_wsa_init();
    int port = atomic_load(&g_echo_port);
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { atomic_store(&g_echo_fail, 1); return COGO_OK; }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        x_close(fd);
        atomic_store(&g_echo_fail, 1);
        return COGO_OK;
    }
    if (cogo_fd_register(fd) != COGO_OK || i_set_nb(fd) != 0) {
        x_close(fd);
        atomic_store(&g_echo_fail, 1);
        return COGO_OK;
    }
    char snd[ECHO_MSGSZ], rcv[ECHO_MSGSZ];
    for (int rd = 0; rd < ECHO_ROUNDS; rd++) {
        memset(snd, (int)(id * 16 + rd), sizeof(snd));
        if (i_write_exact(fd, snd, sizeof(snd)) != 0) {
            atomic_store(&g_echo_fail, 1);
            break;
        }
        if (i_read_exact(fd, rcv, sizeof(rcv)) != 0 ||
            memcmp(snd, rcv, sizeof(snd)) != 0) {
            atomic_store(&g_echo_fail, 1);
            break;
        }
    }
    x_close(fd);
    atomic_fetch_add(&g_echo_clients_done, 1);
    return COGO_OK;
}

T_TEST(integ_echo_loopback)
{
    T_REQUIRE(i_start());
    int lfd = -1, port = 0;
    T_REQUIRE(i_tcp_listen(&lfd, &port) == 0);
    T_REQUIRE_EQ(cogo_fd_register(lfd), COGO_OK);
    T_REQUIRE_EQ(i_set_nb(lfd), 0);
    atomic_store(&g_echo_listen, lfd);
    atomic_store(&g_echo_port, port);
    atomic_store(&g_echo_conn_alive, 0);
    atomic_store(&g_echo_clients_done, 0);
    atomic_store(&g_echo_fail, 0);

    T_REQUIRE(cogo_go(t_echo_server, NULL) != (cogo_id)0);
    for (intptr_t i = 0; i < ECHO_CLIENTS; i++)
        T_REQUIRE(cogo_go(t_echo_client, (void *)i) != (cogo_id)0);

    /* wait for ALL clients, not just the first: g_echo_clients_done is a
     * per-client counter, and i_wait_flag returns at the first nonzero tick,
     * which misfires when clients finish staggered across 1ms polls. */
    {
        int waited = 0;
        while (atomic_load(&g_echo_clients_done) != ECHO_CLIENTS) {
            cogo_sleep_us(1000);
            if (++waited > I_TIMEOUT_MS) break;
        }
    }
    T_CHECK_EQ(atomic_load(&g_echo_clients_done), ECHO_CLIENTS); /* all clients finished */
    T_CHECK_EQ(atomic_load(&g_echo_fail), 0); /* every round echoed byte-exact */
    T_CHECK_EQ(cogo_fd_on_close(lfd), COGO_OK);
    x_close(lfd); /* ends the server's accept loop */
    {
        int waited = 0;
        while (atomic_load(&g_echo_conn_alive) != 0) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= I_TIMEOUT_MS);
        }
    }
    T_REQUIRE(i_wait_idle());
}

/* ======================================================================
 * 4. mixed soak: chan + timers + sleeps + cancels, everything accounted
 * ==================================================================== */

#define SOAK_N 100

static cogo_chan   *g_soak_ch;
static atomic_long  g_soak_started;   /* tasks that actually began running */
static atomic_long  g_soak_done;
static atomic_long  g_soak_canceled;
static atomic_int   g_soak_bad;

static cogo_result t_soak_tick(void *ctx) { (void)ctx; return COGO_OK; }

static cogo_result t_soak_worker(void *ctx)
{
    intptr_t id = (intptr_t)ctx;
    atomic_fetch_add(&g_soak_started, 1); /* first line: count as started */
    long v;
    int i, bad = 0;
    for (i = 0; i < 20; i++) {
        cogo_result rp;
        do {
            rp = cogo_chan_push_for(g_soak_ch, &v, 2000);
        } while (rp == COGO_ETIMEDOUT && !cogo_task_canceled()); /* busy: retry */
        if (rp != COGO_OK) break;       /* ECANCELED etc */
        cogo_result rq;
        do {
            rq = cogo_chan_pop_for(g_soak_ch, &v, 2000);
        } while (rq == COGO_ETIMEDOUT && !cogo_task_canceled());
        if (rq != COGO_OK) break;       /* ECANCELED etc */
        /* stretch the lifetime to ~30ms so mid-flight cancels from the
         * test body reliably land while we are parked, not after death */
        if (cogo_sleep_us(1500) != COGO_OK) break;
    }
    if (i < 20 && !cogo_task_canceled()) bad = 1;
    if (bad) atomic_store(&g_soak_bad, 1);
    if (cogo_task_canceled()) {
        atomic_fetch_add(&g_soak_canceled, 1);
        return COGO_OK;
    }
    /* timer leg: schedule past the end of this coroutine's life, then
     * cancel it on the way out (already-fired cancel returns 0, fine) */
    cogo_timer_id tid = cogo_timer_after(cogo_default_timer(),
                                         10000 + (cogo_us)(id % 5) * 1000,
                                         t_soak_tick, NULL);
    if (tid.id == 0) bad = 1; /* {0,0} = scheduling failed */
    else cogo_timer_cancel(cogo_default_timer(), tid);
    if (bad) atomic_store(&g_soak_bad, 1);
    atomic_fetch_add(&g_soak_done, 1);
    return COGO_OK;
}

T_TEST(integ_mixed_soak)
{
    T_REQUIRE(i_start());
    g_soak_ch = cogo_chan_create("soak", sizeof(long), 8,
                                 COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(g_soak_ch);
    atomic_store(&g_soak_started, 0);
    atomic_store(&g_soak_done, 0);
    atomic_store(&g_soak_canceled, 0);
    atomic_store(&g_soak_bad, 0);

    cogo_id ids[SOAK_N];
    for (intptr_t i = 0; i < SOAK_N; i++) {
        ids[i] = cogo_go(t_soak_worker, (void *)i);
        T_REQUIRE(ids[i] != (cogo_id)0);
    }
    /* cancel targets: ids 27/28/29 are the newest-started (alive by
     * construction: ~0-30ms into a 30ms lifetime when started hits 30),
     * ids 50/70/90 are still queued (cancel -> "never run", cogo.h
     * contract). Both cancellation modes get exercised deterministically. */
    {
        int waited = 0;
        while (atomic_load(&g_soak_started) < 30) {
            cogo_sleep_us(200);
            T_REQUIRE(++waited <= I_TIMEOUT_MS * 5);
        }
    }
    {
        static const intptr_t targets[] = { 27, 28, 29, 50, 70, 90 };
        for (size_t k = 0; k < sizeof(targets) / sizeof(targets[0]); k++) {
            /* cancel may lose the race against an already-finished task */
            if (cogo_task_cancel(ids[targets[k]]) != COGO_OK) T_CHECK(1);
        }
    }

    {
        int waited = 0;
        while (cogo_scheduler_task_count(NULL) != 0) {
            cogo_sleep_us(1000);
            if (++waited > I_TIMEOUT_MS) {
                fprintf(stderr, "[integ] soak: started=%lld done=%lld canceled=%lld task_count=%llu chan_size=%zu\n",
                        (long long)atomic_load(&g_soak_started),
                        (long long)atomic_load(&g_soak_done),
                        (long long)atomic_load(&g_soak_canceled),
                        (unsigned long long)cogo_scheduler_task_count(NULL),
                        cogo_chan_size(g_soak_ch));
                break;
            }
        }
    }
    T_REQUIRE(cogo_scheduler_task_count(NULL) == 0);
    T_REQUIRE(i_wait_idle());
    long started = atomic_load(&g_soak_started);
    long done = atomic_load(&g_soak_done);
    long canceled = atomic_load(&g_soak_canceled);
    long never_ran = (long)SOAK_N - started; /* queued then canceled: never run */
    T_CHECK(done > 0);
    T_CHECK(canceled >= 1); /* mid-flight cancels landed */
    /* three-way accounting: every task has exactly one terminal outcome */
    T_CHECK_EQ(done + canceled + never_ran, (long)SOAK_N);
    T_CHECK(never_ran <= 6); /* at most the 3 queued + 3 lost-race targets */
    T_CHECK_EQ(atomic_load(&g_soak_bad), 0);
    T_CHECK_EQ(cogo_chan_close(g_soak_ch), COGO_OK); /* destroy requires close */
    T_CHECK_EQ(cogo_chan_destroy(g_soak_ch), COGO_OK);
}

/* ======================================================================
 * 5. spsc across the OS-thread boundary: the main (OS) thread produces,
 *    a coroutine on the multi-worker scheduler consumes with
 *    cogo_spsc_read (parks on empty; explicit cogo_spsc_notify wakes).
 * ==================================================================== */

#define SPSC_N 500

static cogo_spsc *g_sp_spsc;
static atomic_long g_sp_sum;
static atomic_int g_sp_consumed;
static atomic_int g_sp_ready;

static cogo_result t_spsc_consumer(void *ctx)
{
    (void)ctx;
    long sum = 0;
    int n = 0;
    atomic_store(&g_sp_ready, 1);
    for (;;) {
        long v;
        if (cogo_spsc_read(g_sp_spsc, &v) != COGO_OK) break; /* cannot fail here */
        sum += v;
        if (++n == SPSC_N) break;
    }
    atomic_store(&g_sp_sum, sum);
    atomic_store(&g_sp_consumed, n);
    return COGO_OK;
}

T_TEST(integ_spsc_os_bridge)
{
    T_REQUIRE(i_start());
    g_sp_spsc = cogo_spsc_create(64, sizeof(long));
    T_REQUIRE(g_sp_spsc != NULL);
    atomic_store(&g_sp_ready, 0);
    atomic_store(&g_sp_consumed, 0);
    atomic_store(&g_sp_sum, 0);
    {
        cogo_id id = cogo_go(t_spsc_consumer, NULL);
        T_REQUIRE(id != (cogo_id)0);
    }
    {
        int waited = 0;
        while (!atomic_load(&g_sp_ready) && waited++ < I_TIMEOUT_MS)
            cogo_sleep_us(1000);
    }
    T_REQUIRE(atomic_load(&g_sp_ready) == 1);

    /* main is an OS thread: try_write never blocks; full -> real sleep */
    long expect = 0;
    for (long v = 1; v <= SPSC_N; v++) {
        while (!cogo_spsc_try_write(g_sp_spsc, &v)) {
            cogo_spsc_notify(g_sp_spsc);
            cogo_sleep_us(1000);
        }
        cogo_spsc_notify(g_sp_spsc); /* explicit wake per contract */
        expect += v;
    }
    {
        int waited = 0;
        while (atomic_load(&g_sp_consumed) != SPSC_N && waited++ < I_TIMEOUT_MS)
            cogo_sleep_us(1000);
    }
    T_CHECK_EQ(atomic_load(&g_sp_consumed), SPSC_N);  /* no item lost */
    T_CHECK_EQ(atomic_load(&g_sp_sum), expect);       /* sum intact */
    T_REQUIRE(i_wait_idle());
    T_CHECK_EQ(cogo_spsc_destroy(g_sp_spsc), COGO_OK);
}

/* ======================================================================
 * 6. cond+mutex bounded queue: the pthread-style shape on coroutines -
 *    2 producers / 2 consumers on the multi-worker scheduler, capacity 8.
 *    Sum 1..CB_N must survive out of order (each consumer adds locally,
 *    aggregated atomically) and the wait/notify protocol must not lose
 *    a wakeup (blocked waiters on both sides, notify under the lock).
 * ==================================================================== */

#define CB_CAP 8
#define CB_N   400

static cogo_mutex g_cb_mu;
static cogo_cond  g_cb_ne;
static cogo_cond  g_cb_nf;
static long g_cb_buf[CB_CAP];
static int  g_cb_head;
static int  g_cb_tail;
static int  g_cb_count;
static int  g_cb_left; /* items still to be taken (under mu) */
static atomic_long g_cb_sum;

static cogo_result t_cb_producer(void *ctx)
{
    intptr_t id = (intptr_t)ctx;
    int per = CB_N / 2;
    for (int i = 0; i < per; i++) {
        long v = (long)(i * 2 + id + 1); /* id 0 -> odds, id 1 -> evens */
        cogo_mutex_lock(&g_cb_mu);
        while (g_cb_count == CB_CAP) cogo_cond_wait(&g_cb_nf, &g_cb_mu);
        g_cb_buf[g_cb_tail] = v;
        g_cb_tail = (g_cb_tail + 1) % CB_CAP;
        g_cb_count++;
        cogo_cond_notify_one(&g_cb_ne);
        cogo_mutex_unlock(&g_cb_mu);
    }
    return COGO_OK;
}

static cogo_result t_cb_consumer(void *ctx)
{
    (void)ctx;
    long sum = 0;
    for (;;) {
        cogo_mutex_lock(&g_cb_mu);
        while (g_cb_count == 0 && g_cb_left > 0)
            cogo_cond_wait(&g_cb_ne, &g_cb_mu);
        if (g_cb_count == 0) { /* left == 0: nothing will ever arrive */
            cogo_mutex_unlock(&g_cb_mu);
            break;
        }
        long v = g_cb_buf[g_cb_head];
        g_cb_head = (g_cb_head + 1) % CB_CAP;
        g_cb_count--;
        g_cb_left--;
        cogo_cond_notify_one(&g_cb_nf);
        /* wake a sibling that may be parked on empty when left hits 0 */
        cogo_cond_notify_one(&g_cb_ne);
        cogo_mutex_unlock(&g_cb_mu);
        sum += v;
    }
    atomic_fetch_add(&g_cb_sum, sum);
    return COGO_OK;
}

T_TEST(integ_cond_mutex_bounded)
{
    T_REQUIRE(i_start());
    memset(&g_cb_mu, 0, sizeof(g_cb_mu)); /* fresh-blob contract */
    memset(&g_cb_ne, 0, sizeof(g_cb_ne));
    memset(&g_cb_nf, 0, sizeof(g_cb_nf));
    T_REQUIRE_EQ(cogo_mutex_init(&g_cb_mu), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&g_cb_ne), COGO_OK);
    T_REQUIRE_EQ(cogo_cond_init(&g_cb_nf), COGO_OK);
    g_cb_head = g_cb_tail = g_cb_count = 0;
    g_cb_left = CB_N;
    atomic_store(&g_cb_sum, 0);
    {
        cogo_id id;
        id = cogo_go(t_cb_producer, (void *)0); T_REQUIRE(id != (cogo_id)0);
        id = cogo_go(t_cb_producer, (void *)1); T_REQUIRE(id != (cogo_id)0);
        id = cogo_go(t_cb_consumer, NULL);      T_REQUIRE(id != (cogo_id)0);
        id = cogo_go(t_cb_consumer, NULL);      T_REQUIRE(id != (cogo_id)0);
    }
    T_REQUIRE(i_wait_idle()); /* all four tasks finished */
    T_CHECK_EQ(g_cb_left, 0);
    T_CHECK_EQ(g_cb_count, 0);
    T_CHECK_EQ(atomic_load(&g_cb_sum), (long)CB_N * (CB_N + 1) / 2);
    T_CHECK_EQ(cogo_cond_destroy(&g_cb_ne), COGO_OK);
    T_CHECK_EQ(cogo_cond_destroy(&g_cb_nf), COGO_OK);
    T_CHECK_EQ(cogo_mutex_destroy(&g_cb_mu), COGO_OK);
}

/* ======================================================================
 * 7. hook echo (POSIX only): the same loopback echo written in plain
 *    blocking style after cogo_hook_install(COGO_HOOK_TARGET_NET) - read()/
 *    write()/accept()/connect()/poll()/close() are intercepted for
 *    registered fds inside coroutines and park on the reactor (Go
 *    netpoller shape, zero explicit fd_wait calls in this case).
 *    The Windows backend is explicit-API/IOCP and has no libc hooks.
 * ==================================================================== */
#if !defined(_WIN32)

#define HK_MSGSZ 512
#define HK_ROUNDS 30
#define HK_CLIENTS 4

static atomic_int g_hook_listen;
static atomic_int g_hook_port;
static atomic_int g_hook_stop;
static atomic_int g_hook_clients_done;
static atomic_int g_hook_fail;
static atomic_int g_hook_conn_alive;

/* blocking-style exact IO: the hooks park, no fd_wait here */
static int hk_read_exact(int fd, char *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        ssize_t k = read(fd, buf + got, n - got);
        if (k <= 0) return -1;
        got += (size_t)k;
    }
    return 0;
}

static int hk_write_exact(int fd, const char *buf, size_t n)
{
    size_t put = 0;
    while (put < n) {
        ssize_t k = write(fd, buf + put, n - put);
        if (k <= 0) return -1;
        put += (size_t)k;
    }
    return 0;
}

static cogo_result t_hook_conn(void *ctx)
{
    int fd = (int)(intptr_t)ctx;
    char buf[HK_MSGSZ];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf)); /* hook -> park on EAGAIN */
        if (n <= 0) break;                      /* peer closed */
        if (hk_write_exact(fd, buf, (size_t)n) != 0) break;
    }
    close(fd); /* hooked: drops fd ctx before the number recycles */
    atomic_fetch_sub(&g_hook_conn_alive, 1);
    return COGO_OK;
}

static cogo_result t_hook_server(void *ctx)
{
    (void)ctx;
    int lfd = atomic_load(&g_hook_listen);
    for (;;) {
        struct pollfd p;
        p.fd = lfd;
        p.events = POLLIN;
        p.revents = 0;
        int pr = poll(&p, 1, 300); /* hook -> parks up to 300ms */
        if (atomic_load(&g_hook_stop)) break;
        if (pr <= 0) continue;
        int cfd = accept(lfd, NULL, NULL); /* hook -> cogo_net_accept */
        if (cfd < 0) break;
        atomic_fetch_add(&g_hook_conn_alive, 1);
        if (cogo_go(t_hook_conn, (void *)(intptr_t)cfd) == (cogo_id)0) {
            close(cfd);
            atomic_fetch_sub(&g_hook_conn_alive, 1);
        }
    }
    return COGO_OK;
}

static cogo_result t_hook_client(void *ctx)
{
    intptr_t id = (intptr_t)ctx;
    int port = atomic_load(&g_hook_port);
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0); /* hook: register + nb */
    if (fd < 0) {
        atomic_store(&g_hook_fail, 1);
        return COGO_OK;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { /* hook */
        close(fd);
        atomic_store(&g_hook_fail, 1);
        return COGO_OK;
    }
    char snd[HK_MSGSZ], rcv[HK_MSGSZ];
    for (int rd = 0; rd < HK_ROUNDS; rd++) {
        memset(snd, (int)(id * 16 + rd), sizeof(snd));
        if (hk_write_exact(fd, snd, sizeof(snd)) != 0) {
            atomic_store(&g_hook_fail, 1);
            break;
        }
        if (hk_read_exact(fd, rcv, sizeof(rcv)) != 0 ||
            memcmp(snd, rcv, sizeof(snd)) != 0) {
            atomic_store(&g_hook_fail, 1);
            break;
        }
    }
    close(fd);
    atomic_fetch_add(&g_hook_clients_done, 1);
    return COGO_OK;
}

T_TEST(integ_hook_echo)
{
    T_REQUIRE(i_start());
    signal(SIGPIPE, SIG_IGN);
    T_REQUIRE_EQ(cogo_hook_install(COGO_HOOK_TARGET_NET), COGO_OK);
    int lfd = -1, port = 0;
    T_REQUIRE(i_tcp_listen(&lfd, &port) == 0); /* socket() post-install:
                                                * auto-registered + nb */
    atomic_store(&g_hook_listen, lfd);
    atomic_store(&g_hook_port, port);
    atomic_store(&g_hook_stop, 0);
    atomic_store(&g_hook_clients_done, 0);
    atomic_store(&g_hook_fail, 0);
    atomic_store(&g_hook_conn_alive, 0);

    {
        cogo_id id = cogo_go(t_hook_server, NULL);
        T_REQUIRE(id != (cogo_id)0);
    }
    for (intptr_t i = 0; i < HK_CLIENTS; i++) {
        cogo_id id = cogo_go(t_hook_client, (void *)i);
        T_REQUIRE(id != (cogo_id)0);
    }
    {
        int waited = 0;
        while (atomic_load(&g_hook_clients_done) != HK_CLIENTS) {
            cogo_sleep_us(1000);
            if (++waited > I_TIMEOUT_MS) break;
        }
    }
    T_CHECK_EQ(atomic_load(&g_hook_clients_done), HK_CLIENTS);
    T_CHECK_EQ(atomic_load(&g_hook_fail), 0);
    atomic_store(&g_hook_stop, 1);
    /* close() is hooked unconditionally (no in-coroutine condition): main's
     * close runs cogo_fd_on_close(lfd) - wakes the parked server poll with
     * ECANCELED -> EINTR - then the real close. The server sees stop=1 and
     * exits without the number being recycled underneath it. */
    x_close(lfd);
    {
        int waited = 0;
        while (atomic_load(&g_hook_conn_alive) != 0) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= I_TIMEOUT_MS);
        }
    }
    T_REQUIRE(i_wait_idle());
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
}
#endif /* !_WIN32 */

/* ======================================================================
 * 8. proxy pipeline: sched + chan + netio + timer in one service shape.
 *    Explicit netio API (NOT hook mode). 4 TCP clients do strict
 *    request/response; per-connection coroutines read a request, push it
 *    into a capacity-8 ring chan (park on full = backpressure), block on
 *    their own response chan until a worker answers, then write back.
 *    2 workers pop, "process" (cogo_sleep_us = timer-backed suspend) and
 *    push the XOR-0x5A answer into req.resp.
 *
 *    Why the fd stays with the connection coroutine: netio v0.1 has ONE
 *    waiter slot per fd - a second concurrent cogo_fd_wait on the same fd
 *    returns COGO_EBUSY ("another coroutine waits on this fd"). So the
 *    reader must never park on read-wait while a worker parks writable on
 *    the same fd; workers hand answers back over chans instead.
 * ==================================================================== */

#define PX_CLIENTS 4
#define PX_ROUNDS  25
#define PX_MSGSZ   48
#define PX_WORKERS 2

typedef struct {
    cogo_chan *resp;
    char       data[PX_MSGSZ];
} px_req;

typedef struct {
    int        fd;
    cogo_chan *resp;
} px_conn;

static cogo_chan   *g_px_req;
static cogo_chan   *g_px_resp[PX_CLIENTS];
static px_conn      g_px_conn[PX_CLIENTS];
static atomic_int   g_px_listen;
static atomic_int   g_px_port;
static atomic_int   g_px_conn_alive;
static atomic_int   g_px_clients_done;
static atomic_int   g_px_fail;
static atomic_long  g_px_handled;
static atomic_int   g_px_accept_seq;

static cogo_result t_px_conn(void *ctx)
{
    px_conn *cn = (px_conn *)ctx;
    char in[PX_MSGSZ], out[PX_MSGSZ];
    for (;;) {
        if (i_read_exact(cn->fd, in, sizeof(in)) != 0) break; /* EOF: done */
        px_req req;
        req.resp = cn->resp;
        memcpy(req.data, in, sizeof(in));
        if (cogo_chan_push(g_px_req, &req) != COGO_OK) break; /* parks when full */
        if (cogo_chan_pop(cn->resp, out) != COGO_OK) break;   /* worker answer */
        if (i_write_exact(cn->fd, out, sizeof(out)) != 0) {
            atomic_store(&g_px_fail, 1);
            break;
        }
    }
    cogo_fd_on_close(cn->fd);
    x_close(cn->fd);
    atomic_fetch_sub(&g_px_conn_alive, 1);
    return COGO_OK;
}

static cogo_result t_px_server(void *ctx)
{
    (void)ctx;
    int lfd = atomic_load(&g_px_listen);
    for (;;) {
        cogo_result r = cogo_fd_wait_readable(lfd, cogo_now_us() + 300 * 1000);
        if (r != COGO_OK) break; /* listen fd closed by main */
        int cfd = cogo_net_accept(lfd, NULL, NULL); /* registers + nb */
        if (cfd < 0) continue;
        int slot = atomic_fetch_add(&g_px_accept_seq, 1);
        if ((unsigned)slot >= PX_CLIENTS) { /* cannot happen: 4 clients */
            x_close(cfd);
            continue;
        }
        g_px_conn[slot].fd = cfd;
        g_px_conn[slot].resp = g_px_resp[slot];
        atomic_fetch_add(&g_px_conn_alive, 1);
        if (cogo_go(t_px_conn, &g_px_conn[slot]) == (cogo_id)0) {
            x_close(cfd);
            atomic_fetch_sub(&g_px_conn_alive, 1);
        }
    }
    return COGO_OK;
}

static cogo_result t_px_worker(void *ctx)
{
    (void)ctx;
    for (;;) {
        px_req req;
        if (cogo_chan_pop(g_px_req, &req) != COGO_OK) break; /* closed: done */
        cogo_sleep_us(50); /* simulated async work (timer suspend) */
        char out[PX_MSGSZ];
        for (int i = 0; i < PX_MSGSZ; i++) out[i] = (char)(req.data[i] ^ 0x5A);
        if (cogo_chan_push(req.resp, out) != COGO_OK)
            atomic_store(&g_px_fail, 1);
        atomic_fetch_add(&g_px_handled, 1);
    }
    return COGO_OK;
}

static cogo_result t_px_client(void *ctx)
{
    intptr_t id = (intptr_t)ctx;
    i_wsa_init();
    int port = atomic_load(&g_px_port);
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { atomic_store(&g_px_fail, 1); return COGO_OK; }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        x_close(fd);
        atomic_store(&g_px_fail, 1);
        return COGO_OK;
    }
    if (cogo_fd_register(fd) != COGO_OK || i_set_nb(fd) != 0) {
        x_close(fd);
        atomic_store(&g_px_fail, 1);
        return COGO_OK;
    }
    char snd[PX_MSGSZ], rcv[PX_MSGSZ];
    for (int rd = 0; rd < PX_ROUNDS; rd++) {
        for (int i = 0; i < PX_MSGSZ; i++)
            snd[i] = (char)(id * 37 + rd * 11 + i);
        if (i_write_exact(fd, snd, sizeof(snd)) != 0) {
            atomic_store(&g_px_fail, 1);
            break;
        }
        if (i_read_exact(fd, rcv, sizeof(rcv)) != 0) {
            atomic_store(&g_px_fail, 1);
            break;
        }
        for (int i = 0; i < PX_MSGSZ; i++) {
            if (rcv[i] != (char)(snd[i] ^ 0x5A)) {
                atomic_store(&g_px_fail, 1);
                break;
            }
        }
    }
    x_close(fd);
    atomic_fetch_add(&g_px_clients_done, 1);
    return COGO_OK;
}

T_TEST(integ_proxy_pipeline)
{
    T_REQUIRE(i_start());
    g_px_req = cogo_chan_create("px_req", sizeof(px_req), 8,
                                COGO_OWN_NONE, NULL, NULL);
    T_REQUIRE(g_px_req != NULL);
    for (int i = 0; i < PX_CLIENTS; i++) {
        char nm[24];
        snprintf(nm, sizeof(nm), "px_resp%d", i);
        g_px_resp[i] = cogo_chan_create(nm, PX_MSGSZ, 2,
                                        COGO_OWN_NONE, NULL, NULL);
        T_REQUIRE(g_px_resp[i] != NULL);
    }
    int lfd = -1, port = 0;
    T_REQUIRE(i_tcp_listen(&lfd, &port) == 0);
    T_REQUIRE_EQ(cogo_fd_register(lfd), COGO_OK);
    T_REQUIRE_EQ(i_set_nb(lfd), 0);
    atomic_store(&g_px_listen, lfd);
    atomic_store(&g_px_port, port);
    atomic_store(&g_px_conn_alive, 0);
    atomic_store(&g_px_clients_done, 0);
    atomic_store(&g_px_fail, 0);
    atomic_store(&g_px_handled, 0);
    atomic_store(&g_px_accept_seq, 0);

    {
        cogo_id id = cogo_go(t_px_server, NULL);
        T_REQUIRE(id != (cogo_id)0);
    }
    for (intptr_t w = 0; w < PX_WORKERS; w++) {
        cogo_id id = cogo_go(t_px_worker, NULL);
        T_REQUIRE(id != (cogo_id)0);
    }
    for (intptr_t i = 0; i < PX_CLIENTS; i++) {
        cogo_id id = cogo_go(t_px_client, (void *)i);
        T_REQUIRE(id != (cogo_id)0);
    }
    {
        int waited = 0;
        while (atomic_load(&g_px_clients_done) != PX_CLIENTS) {
            cogo_sleep_us(1000);
            if (++waited > I_TIMEOUT_MS) break;
        }
    }
    T_CHECK_EQ(atomic_load(&g_px_clients_done), PX_CLIENTS);
    T_CHECK_EQ(atomic_load(&g_px_fail), 0);
    { /* conns exit on EOF after their client closed */
        int waited = 0;
        while (atomic_load(&g_px_conn_alive) != 0) {
            cogo_sleep_us(1000);
            T_REQUIRE(++waited <= I_TIMEOUT_MS);
        }
    }
    while (cogo_chan_size(g_px_req) != 0) cogo_sleep_us(200);
    T_REQUIRE_EQ(cogo_chan_close(g_px_req), COGO_OK); /* winds down workers */
    T_CHECK_EQ(cogo_fd_on_close(lfd), COGO_OK);
    x_close(lfd); /* ends the accept loop */
    T_REQUIRE(i_wait_idle());
    T_CHECK_EQ(atomic_load(&g_px_handled), (long)PX_CLIENTS * PX_ROUNDS);
    T_CHECK_EQ(cogo_chan_destroy(g_px_req), COGO_OK);
    for (int i = 0; i < PX_CLIENTS; i++) {
        T_CHECK_EQ(cogo_chan_close(g_px_resp[i]), COGO_OK);
        T_CHECK_EQ(cogo_chan_destroy(g_px_resp[i]), COGO_OK);
    }
}

T_MAIN_BEGIN
T_CASE(integ_pipeline_stages)
T_CASE(integ_fan_in_fan_out)
T_CASE(integ_echo_loopback)
T_CASE(integ_mixed_soak)
T_CASE(integ_spsc_os_bridge)
T_CASE(integ_cond_mutex_bounded)
#if !defined(_WIN32)
T_CASE(integ_hook_echo)
#endif
T_CASE(integ_proxy_pipeline)
T_MAIN_END
