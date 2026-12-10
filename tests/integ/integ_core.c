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

T_MAIN_BEGIN
T_CASE(integ_pipeline_stages)
T_CASE(integ_fan_in_fan_out)
T_CASE(integ_echo_loopback)
T_CASE(integ_mixed_soak)
T_MAIN_END
