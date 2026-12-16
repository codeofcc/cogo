/* unit_netio.c - functional-level unit tests for the netio module (Linux):
 * fd state helpers, register/unregister/on_close discipline, fd_wait on a
 * socketpair (no-hook explicit API), net_read/write_full, install+describe.
 *
 * Contracts locked here:
 *   fd state helpers roundtrip (nonblocking/recv timeout);
 *   fd_wait_readable wakes when data arrives (coroutine parks, main writes);
 *   read_full/write_full complete the full byte count;
 *   fd_on_close before close() keeps per-fd state consistent for fd reuse;
 *   install(NONE) is a valid no-hook mode and describe reports it.
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/netio.h"

#include <stdatomic.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
/* no AF_UNIX socketpair on Windows: loopback TCP pair (smoke_netio shape) */
static int x_close(int fd) { return closesocket((SOCKET)(uintptr_t)fd); }
static void t_wsa_init(void)
{
    static atomic_int done;
    if (atomic_exchange(&done, 1) == 0) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}
static int t_pair(int sv[2])
{
    t_wsa_init();
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET) return -1;
    struct sockaddr_in a;
    int al = (int)sizeof(a);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(l, 1) != 0 ||
        getsockname(l, (struct sockaddr *)&a, &al) != 0) {
        closesocket(l);
        return -1;
    }
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (c == INVALID_SOCKET) {
        closesocket(l);
        return -1;
    }
    if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) {
        closesocket(c);
        closesocket(l);
        return -1;
    }
    SOCKET s = accept(l, NULL, NULL);
    closesocket(l);
    if (s == INVALID_SOCKET) {
        closesocket(c);
        return -1;
    }
    sv[0] = (int)(intptr_t)c;
    sv[1] = (int)(intptr_t)s;
    return 0;
}
#else
#include <sys/socket.h>
#include <unistd.h>
#define x_close close
static int t_pair(int sv[2])
{
    return socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
}
#endif

#define IDLE_TIMEOUT_MS 2000

static atomic_int g_flag;
static atomic_long g_ret;
static int g_sv[2];

static int t_wait_flag(atomic_int *flag)
{
    int waited = 0;
    while (!atomic_load(flag)) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) return 0;
    }
    return 1;
}

static int t_wait_idle(void)
{
    int waited = 0;
    while (cogo_scheduler_task_count(NULL) != 0) {
        cogo_sleep_us(1000);
        if (++waited > IDLE_TIMEOUT_MS) return 0;
    }
    return 1;
}

static int t_ensure_started(void)
{
    static atomic_int started;
    if (atomic_load(&started)) return 1;
    cogo_result r = cogo_start(1, 0, NULL);
    if (r == COGO_OK || r == COGO_EBADSTATE) {
        atomic_store(&started, 1);
        return 1;
    }
    return 0;
}

/* pair with both ends registered + nonblocking (smoke_netio pattern) */
static int t_managed_pair(int sv[2])
{
    if (t_pair(sv) != 0) return 0;
    int i;
    for (i = 0; i < 2; i++) {
        if (cogo_fd_register(sv[i]) != COGO_OK) return 0;
        cogo_fd_set_recv_timeout(sv[i], 0);
        cogo_fd_set_send_timeout(sv[i], 0);
        cogo_fd_set_nonblocking(sv[i], 1);
    }
    return 1;
}

/* ---- fd state helpers ---------------------------------------------- */

T_TEST(netio_fd_state_helpers)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_pair(sv) == 0);
    T_CHECK_EQ(cogo_fd_is_nonblocking(sv[0]), 0); /* starts blocking */
    T_CHECK_EQ(cogo_fd_set_nonblocking(sv[0], 1), COGO_OK);
    T_CHECK_EQ(cogo_fd_is_nonblocking(sv[0]), 1);
    T_CHECK_EQ(cogo_fd_set_nonblocking(sv[0], 0), COGO_OK);
    T_CHECK_EQ(cogo_fd_is_nonblocking(sv[0]), 0);
    T_CHECK_EQ(cogo_fd_set_recv_timeout(sv[0], 50000), COGO_OK);
    T_CHECK_EQ(cogo_fd_get_recv_timeout(sv[0]), 50000);
    T_CHECK_EQ(cogo_fd_set_recv_timeout(sv[0], 0), COGO_OK);
    T_CHECK_EQ(cogo_fd_get_recv_timeout(sv[0]), 0);
    T_CHECK_EQ(cogo_fd_set_send_timeout(sv[0], 25000), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[1]), COGO_OK);
    x_close(sv[0]); x_close(sv[1]);
}

T_TEST(netio_register_unregister_roundtrip)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_pair(sv) == 0);
    T_CHECK_EQ(cogo_fd_register(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_register(sv[0]), COGO_OK); /* idempotent re-register */
    T_CHECK_EQ(cogo_fd_unregister(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_unregister(sv[0]), COGO_OK); /* idempotent */
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[1]), COGO_OK);
    x_close(sv[0]); x_close(sv[1]);
}

/* ---- fd_wait: coroutine parks, main writes -------------------------- */

static cogo_result t_wait_readable_task(void *ctx)
{
    (void)ctx;
    /* fd_wait takes an ABSOLUTE deadline (netio.h) */
    cogo_result r = cogo_fd_wait_readable(g_sv[0], cogo_now_us() + 1500 * 1000);
    atomic_store(&g_ret, (long)r);
    if (r == COGO_OK) {
        char buf[8];
        ssize_t n = cogo_net_read(g_sv[0], buf, sizeof(buf));
        atomic_store(&g_ret, (long)n);
    }
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(netio_fd_wait_readable_wakes)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE(t_managed_pair(g_sv));
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    T_REQUIRE_EQ(cogo_go(t_wait_readable_task, NULL) != (cogo_id)0, 1);
    cogo_sleep_us(50000); /* let the task park on the fd */
    const char *msg = "ping";
    T_CHECK_EQ(cogo_net_write(g_sv[1], msg, 4), 4);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&g_ret), 4); /* woke and read the 4 bytes */
    T_CHECK_EQ(cogo_fd_on_close(g_sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(g_sv[1]), COGO_OK);
    x_close(g_sv[0]); x_close(g_sv[1]);
}

/* ---- read_full / write_full ---------------------------------------- */

T_TEST(netio_read_write_full)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_pair(sv) == 0);
    char snd[256], rcv[256];
    memset(snd, 0xAB, sizeof(snd));
    T_CHECK_EQ(cogo_net_write_full(sv[1], snd, sizeof(snd)), (ssize_t)sizeof(snd));
    T_CHECK_EQ(cogo_net_read_full(sv[0], rcv, sizeof(rcv)), (ssize_t)sizeof(rcv));
    T_CHECK(memcmp(snd, rcv, sizeof(snd)) == 0);
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[1]), COGO_OK);
    x_close(sv[0]); x_close(sv[1]);
}

/* ---- whitebox: fd_wait paths driven by coverage gaps ----------------- */

/* deadline branch: no data ever arrives -> COGO_ETIMEDOUT (netio.c:565-575) */
T_TEST(netio_fd_wait_deadline_times_out)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_managed_pair(sv));
    int ev_out = 12345;
    cogo_result r = cogo_fd_wait(sv[0], COGO_EV_READ,
                                 cogo_now_us() + 80 * 1000, &ev_out);
    T_CHECK_EQ(r, COGO_ETIMEDOUT);
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[1]), COGO_OK);
    x_close(sv[0]); x_close(sv[1]);
}

/* cancel branch: parked waiter is woken with COGO_ECANCELED and its
 * events_out slot is filled (netio.c:659-662, cogo.h "wakes with
 * COGO_ECANCELED from that wait"). */
static cogo_result t_wait_long_task(void *ctx)
{
    (void)ctx;
    int ev_out = 0;
    cogo_result r = cogo_fd_wait(g_sv[0], COGO_EV_READ,
                                 cogo_now_us() + 5000 * 1000, &ev_out);
    atomic_store(&g_ret, (long)r);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(netio_fd_wait_cancel_wakes_waiter)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE(t_managed_pair(g_sv));
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    cogo_id tid = cogo_go(t_wait_long_task, NULL);
    T_REQUIRE(tid != (cogo_id)0);
    cogo_sleep_us(50000); /* let it park */
    T_REQUIRE_EQ(cogo_task_cancel(tid), COGO_OK);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ((cogo_result)atomic_load(&g_ret), COGO_ECANCELED);
    T_CHECK_EQ(cogo_fd_on_close(g_sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(g_sv[1]), COGO_OK);
    x_close(g_sv[0]); x_close(g_sv[1]);
}

/* busy branch: a second coroutine waiting on the same fd gets COGO_EBUSY
 * on purpose (netio.c:613; netio.h "one waiter per fd"). The contract is
 * enforced on the coroutine/reactor path, so the probe must run as a
 * coroutine — an OS-thread wait is a plain poll and does not take a slot. */
static atomic_long g_ret2;
static atomic_int  g_flag2;

static cogo_result t_wait_busy_probe(void *ctx)
{
    (void)ctx;
    cogo_result r = cogo_fd_wait_readable(g_sv[0], cogo_now_us() + 10 * 1000);
    atomic_store(&g_ret2, (long)r);
    atomic_store(&g_flag2, 1);
    return COGO_OK;
}

static cogo_result t_wait_busy_task(void *ctx)
{
    (void)ctx;
    cogo_result r = cogo_fd_wait_readable(g_sv[0], cogo_now_us() + 5000 * 1000);
    atomic_store(&g_ret, (long)r);
    atomic_store(&g_flag, 1);
    return COGO_OK;
}

T_TEST(netio_fd_wait_busy_rejects_second)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE(t_managed_pair(g_sv));
    atomic_store(&g_flag, 0);
    atomic_store(&g_ret, 0);
    atomic_store(&g_flag2, 0);
    atomic_store(&g_ret2, 0);
    T_REQUIRE(cogo_go(t_wait_busy_task, NULL) != (cogo_id)0);
    cogo_sleep_us(50000); /* first waiter parked */
    T_REQUIRE(cogo_go(t_wait_busy_probe, NULL) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&g_flag2));
    T_CHECK_EQ((cogo_result)atomic_load(&g_ret2), COGO_EBUSY);
    const char *msg = "go";
    T_CHECK_EQ(cogo_net_write(g_sv[1], msg, 2), 2);
    T_REQUIRE(t_wait_flag(&g_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ((cogo_result)atomic_load(&g_ret), COGO_OK); /* first waiter woke */
    T_CHECK_EQ(cogo_fd_on_close(g_sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(g_sv[1]), COGO_OK);
    x_close(g_sv[0]); x_close(g_sv[1]);
}

/* wrapper coverage: fd_wait_writable on a fresh pair is immediate OK,
 * fd_wait_for takes a duration (netio.c:674-698) */
T_TEST(netio_fd_wait_writable_and_for)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_managed_pair(sv));
    T_CHECK_EQ(cogo_fd_wait_writable(sv[0], cogo_now_us() + 500 * 1000),
               COGO_OK);
    int ev_out = 0;
    T_CHECK_EQ(cogo_fd_wait_for(sv[0], COGO_EV_WRITE, 500 * 1000, &ev_out),
               COGO_OK);
    T_CHECK((ev_out & COGO_EV_WRITE) != 0);
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[1]), COGO_OK);
    x_close(sv[0]); x_close(sv[1]);
}

/* invalid-arg + stub contracts: bad fd -> EINVAL (netio.c:586),
 * set_connect_timeout is a v0.1 stub (netio.c:414-417) */
T_TEST(netio_fd_wait_einval_and_stubs)
{
    T_REQUIRE(t_ensure_started());
    int ev_out = 0;
    T_CHECK_EQ(cogo_fd_wait(-1, COGO_EV_READ, cogo_now_us() + 1000, &ev_out),
               COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_wait_for(-1, COGO_EV_READ, 1000, &ev_out),
               COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_set_connect_timeout(-1, 1000), COGO_EUNSUPPORTED);
}

/* peer-close mapping: reader sees READ|HUP after the writer closes
 * (epoll_to_ev mapping, netio.c:540-554 + reactor dispatch). POSIX-only:
 * AF_UNIX socketpair HUP semantics are exact here; the Windows IOCP path
 * is covered by the loopback TCP cases above. */
#if !defined(_WIN32)
T_TEST(netio_fd_wait_sees_hup)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_managed_pair(sv));
    x_close(sv[1]); /* peer hangup */
    int ev_out = 0;
    cogo_result r = cogo_fd_wait(sv[0], COGO_EV_READ,
                                 cogo_now_us() + 1000 * 1000, &ev_out);
    T_CHECK_EQ(r, COGO_OK);
    T_CHECK((ev_out & (COGO_EV_READ | COGO_EV_HUP)) != 0);
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    x_close(sv[0]);
}
#endif

/* ---- install + describe --------------------------------------------- */

T_TEST(netio_install_none_and_describe)
{
    /* NONE = explicit-API mode. POSIX returns OK without installing hooks
     * (is_installed stays 0); the Windows IOCP backend has no preload, so
     * NONE just records the mode and s_installed=1 (netio_win.c:1063). */
    T_CHECK_EQ(cogo_netio_install(COGO_HOOK_NONE), COGO_OK);
#if !defined(_WIN32)
    T_CHECK_EQ(cogo_netio_is_installed(), 0);
#else
    T_CHECK_EQ(cogo_netio_is_installed(), 1);
#endif
    char report[512];
    T_CHECK_EQ(cogo_netio_describe(report, sizeof(report)), COGO_OK);
    T_CHECK(strlen(report) > 0); /* non-empty multi-line report */
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
    T_CHECK_EQ(cogo_netio_is_installed(), 0);
}

/* ================= 白盒补充用例（WHITEBOX.md W-25: UDP/msg/poll family） ================= */

#if !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#endif

static int t_udp_bind(int *out_fd, int *out_port)
{
#if defined(_WIN32)
    t_wsa_init();
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1;
#else
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
#if defined(_WIN32)
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) { closesocket(s); return -1; }
    int al = (int)sizeof(a);
    if (getsockname(s, (struct sockaddr *)&a, &al) != 0) { closesocket(s); return -1; }
    *out_fd = (int)s;
#else
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) { close(s); return -1; }
    socklen_t al = sizeof(a);
    if (getsockname(s, (struct sockaddr *)&a, &al) != 0) { close(s); return -1; }
    *out_fd = s;
#endif
    *out_port = ntohs(a.sin_port);
    return 0;
}

#if !defined(_WIN32)
static int t_udp_close(int fd) { return close(fd); }
#else
static int t_udp_close(int fd) { return closesocket((SOCKET)fd); }
#endif

/* W-25a: recvfrom parks; sendto from a sibling coroutine delivers */
static atomic_long g_val;   /* local for these cases */
static int wb_udp_a, wb_udp_b;
static int wb_udp_b_port;
static atomic_long wb_udp_r;
static atomic_int wb_udp_done;

static cogo_result wb_udp_recv_task(void *ctx)
{
    (void)ctx;
    char buf[64];
    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    memset(buf, 0, sizeof buf);
    ssize_t n = cogo_net_recvfrom(wb_udp_a, buf, sizeof buf, 0,
                                  (struct sockaddr *)&src, &slen);
    atomic_store(&wb_udp_r, (long)n);
    if (n == 4 && memcmp(buf, "ping", 4) == 0) atomic_store(&wb_udp_r, 4);
    atomic_store(&wb_udp_done, 1);
    return COGO_OK;
}

static cogo_result wb_udp_send_task(void *ctx)
{
    (void)ctx;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons((uint16_t)wb_udp_b_port);
    ssize_t n = cogo_net_sendto(wb_udp_b, "ping", 4, 0,
                                (struct sockaddr *)&dst, sizeof(dst));
    atomic_store(&g_val, (long)n);
    return COGO_OK;
}

T_TEST(wb_udp_sendto_recvfrom)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE(t_udp_bind(&wb_udp_a, &wb_udp_b_port) == 0);
    T_REQUIRE(t_udp_bind(&wb_udp_b, &(int){0}) == 0);
    T_REQUIRE_EQ(cogo_fd_register(wb_udp_a), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_register(wb_udp_b), COGO_OK);
    /* fd_wait contract: registered fds must be non-blocking */
    T_REQUIRE_EQ(cogo_fd_set_nonblocking(wb_udp_a, 1), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_set_nonblocking(wb_udp_b, 1), COGO_OK);
    atomic_store(&wb_udp_r, -1);
    atomic_store(&wb_udp_done, 0);
    atomic_store(&g_val, -1);
    T_REQUIRE(cogo_go(wb_udp_recv_task, NULL) != (cogo_id)0);
    cogo_sleep_us(20000);                    /* receiver parked on the fd */
    T_REQUIRE(cogo_go(wb_udp_send_task, NULL) != (cogo_id)0);
    int w = 0;
    while (!atomic_load(&wb_udp_done) && w++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_udp_r), 4);           /* "ping" delivered */
    T_CHECK_EQ(atomic_load(&g_val), 4);              /* sendto sent 4 */
    T_REQUIRE_EQ(cogo_fd_unregister(wb_udp_a), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_unregister(wb_udp_b), COGO_OK);
    T_CHECK_EQ(t_udp_close(wb_udp_a), 0);
    T_CHECK_EQ(t_udp_close(wb_udp_b), 0);
    T_REQUIRE(t_wait_idle());
}

/* W-25c: cogo_net_poll reports readable after data arrives */
static atomic_int wb_poll_r;

static cogo_result wb_poll_task(void *ctx)
{
    (void)ctx;
    struct pollfd p;
    memset(&p, 0, sizeof(p));
    p.fd = wb_udp_a;
    p.events = 0x0001;                       /* POLLIN (cogo EV_READ value) */
    cogo_sleep_us(20000);                    /* let the datagram land */
    int r = cogo_net_poll(&p, 1, 1000);
    atomic_store(&wb_poll_r, (r > 0 && (p.revents & 0x0001)) ? 1 : 0);
    return COGO_OK;
}

T_TEST(wb_udp_poll_readable)
{
    T_REQUIRE(t_ensure_started());
    int portA = 0, portB = 0;
    T_REQUIRE(t_udp_bind(&wb_udp_a, &portA) == 0);
    T_REQUIRE(t_udp_bind(&wb_udp_b, &portB) == 0);
    T_REQUIRE_EQ(cogo_fd_register(wb_udp_a), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_register(wb_udp_b), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_set_nonblocking(wb_udp_a, 1), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_set_nonblocking(wb_udp_b, 1), COGO_OK);
    /* datagram lands at A before the poller even starts */
    struct sockaddr_in da;
    memset(&da, 0, sizeof(da));
    da.sin_family = AF_INET;
    da.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    da.sin_port = htons((uint16_t)portA);
#if defined(_WIN32)
    T_CHECK(sendto((SOCKET)wb_udp_b, "hb", 2, 0, (struct sockaddr *)&da, sizeof(da)) == 2);
#else
    T_CHECK(sendto(wb_udp_b, "hb", 2, 0, (struct sockaddr *)&da, sizeof(da)) == 2);
#endif
    atomic_store(&wb_poll_r, -1);
    T_REQUIRE(cogo_go(wb_poll_task, NULL) != (cogo_id)0);
    int w = 0;
    while (atomic_load(&wb_poll_r) == -1 && w++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ(atomic_load(&wb_poll_r), 1);          /* POLLIN seen */
    T_REQUIRE_EQ(cogo_fd_unregister(wb_udp_a), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_unregister(wb_udp_b), COGO_OK);
    t_udp_close(wb_udp_a);
    t_udp_close(wb_udp_b);
    T_REQUIRE(t_wait_idle());
}

T_MAIN_BEGIN
T_CASE(netio_fd_state_helpers)
T_CASE(netio_register_unregister_roundtrip)
T_CASE(netio_fd_wait_readable_wakes)
T_CASE(netio_fd_wait_deadline_times_out)
T_CASE(netio_fd_wait_cancel_wakes_waiter)
T_CASE(netio_fd_wait_busy_rejects_second)
T_CASE(netio_fd_wait_writable_and_for)
T_CASE(netio_fd_wait_einval_and_stubs)
#if !defined(_WIN32)
T_CASE(netio_fd_wait_sees_hup)
#endif
T_CASE(netio_read_write_full)
T_CASE(netio_install_none_and_describe)
    T_CASE(wb_udp_sendto_recvfrom)
    T_CASE(wb_udp_poll_readable)
T_MAIN_END
