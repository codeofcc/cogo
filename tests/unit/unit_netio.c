/* unit_netio.c - functional-level unit tests for the netio module (Linux):
 * fd state helpers, register/unregister/on_close discipline, fd_wait on a
 * socketpair (no-hook explicit API), net_read/write_full, install+describe.
 *
 * Contracts locked here:
 *   fd state helpers roundtrip (nonblocking/recv timeout);
 *   fd_wait_readable wakes when data arrives (coroutine parks, main writes);
 *   read_full/write_full complete the full byte count;
 *   fd_on_close before close() keeps per-fd state consistent for fd reuse;
 *   install(TARGET_NONE) is a valid no-hook mode and describe reports it.
 */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/netio.h"
#include "cogo/timer.h" /* fd_set_deadline / deadline_new (declared here) */

#include <stdatomic.h>
#include <string.h>
#include <fcntl.h>     /* open / O_RDONLY (hook passthrough probe) */
#include <errno.h>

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

/* Netio option knobs are pre-start only: set reactor_count=2 and a small
 * epoll_event_size for the whole suite (POSIX; Windows IOCP keeps one
 * reactor thread). Must run before t_ensure_started anywhere. */
T_TEST(options_netio_knobs)
{
    cogo_options opt;
    cogo_options_init(&opt);
#if !defined(_WIN32)
    opt.reactor_count = 2;
    opt.epoll_event_size = 8;
#endif
    T_REQUIRE_EQ(cogo_set_options(&opt), COGO_OK);
    cogo_options got;
    T_REQUIRE_EQ(cogo_get_options(&got), COGO_OK);
    T_CHECK_EQ(got.reactor_count, opt.reactor_count);
    T_CHECK_EQ(got.epoll_event_size, opt.epoll_event_size);
}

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
    /* target NONE = explicit-API mode: installs no hooks and leaves
     * is_installed()==0 on both platforms. */
    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_NONE), COGO_OK);
    T_CHECK_EQ(cogo_netio_is_installed(), 0);
    char report[512];
    T_CHECK_EQ(cogo_netio_describe(report, sizeof(report)), COGO_OK);
    T_CHECK(strlen(report) > 0); /* non-empty multi-line report */
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
    T_CHECK_EQ(cogo_netio_is_installed(), 0);
    /* target bitmask: invalid bits rejected; FILE backend is Windows IOCP
     * and Linux io_uring; other POSIX platforms still lack a file backend. */
    T_CHECK_EQ(cogo_hook_install((cogo_hook_target)1),
               COGO_EINVAL);
#if defined(__linux__)
    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_FILE),
               COGO_OK);
    T_CHECK_EQ(cogo_netio_is_installed(), 1);
    T_CHECK_EQ(cogo_netio_hook_active("pread"), 1);
    T_CHECK_EQ(cogo_netio_hook_active("open"), 1);
    T_CHECK_EQ(cogo_netio_describe(report, sizeof(report)), COGO_OK);
    T_CHECK(strstr(report, "io_uring") != NULL);
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
    T_CHECK_EQ(cogo_netio_hook_active("pread"), 0);
    T_CHECK_EQ(cogo_netio_is_installed(), 0);
    /* ALL installs both the NET epoll hooks and the FILE io_uring backend. */
    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_ALL), COGO_OK);
    T_CHECK_EQ(cogo_netio_hook_active("socket"), 1);
    T_CHECK_EQ(cogo_netio_hook_active("read"), 1);
    T_CHECK_EQ(cogo_netio_hook_active("pread"), 1);
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
    T_CHECK_EQ(cogo_netio_hook_active("socket"), 0);
    T_CHECK_EQ(cogo_netio_hook_active("pread"), 0);
#elif defined(_WIN32)
    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_FILE),
               COGO_OK);
    T_CHECK_EQ(cogo_netio_is_installed(), 1);
    T_CHECK_EQ(cogo_netio_hook_active("ReadFile"), 1);
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
    T_CHECK_EQ(cogo_netio_hook_active("ReadFile"), 0);
#else
    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_FILE),
               COGO_EUNSUPPORTED);
    T_CHECK_EQ(cogo_netio_is_installed(), 0);
#endif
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

/* ================= 白盒补充用例（WHITEBOX.md W-27: accept/connect/msg/epoll/introspection） ================= */

/* loopback TCP listener helper (blocking; raw libc calls - NONE mode has
 * no hooks installed, so these are the originals) */
static int wb_tcp_listen(int *out_fd, int *out_port)
{
#if defined(_WIN32)
    t_wsa_init();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
#if defined(_WIN32)
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 8) != 0) {
        closesocket(s);
        return -1;
    }
    int al = (int)sizeof(a);
    if (getsockname(s, (struct sockaddr *)&a, &al) != 0) { closesocket(s); return -1; }
    *out_fd = (int)(intptr_t)s;
#else
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 8) != 0) {
        close(s);
        return -1;
    }
    socklen_t al = sizeof(a);
    if (getsockname(s, (struct sockaddr *)&a, &al) != 0) { close(s); return -1; }
    *out_fd = s;
#endif
    *out_port = ntohs(a.sin_port);
    return 0;
}

/* net_accept contract (netio.h): parks on the listen fd; the accepted fd
 * is returned ALREADY registered and non-blocking. */
static int wb_lfd;            /* shared listener for the accept/connect cases */
static int wb_conn_port;      /* loopback port for the connect case */
static atomic_int wb_acc_cfd;
static atomic_int wb_acc_flag;
static atomic_long wb_n;      /* task -> main result slot (bytes/rc) */
static atomic_int  wb_flag;   /* task -> main done flag */

static cogo_result wb_accept_task(void *ctx)
{
    (void)ctx;
    struct sockaddr_in sa;
    socklen_t slen = sizeof(sa);
    int cfd = cogo_net_accept(wb_lfd, (struct sockaddr *)&sa, &slen);
    atomic_store(&wb_acc_cfd, cfd);
    atomic_store(&wb_acc_flag, 1);
    return COGO_OK;
}

/* recv/send helpers over the accepted fd (results in wb_n/wb_flag) */
static cogo_result wb_recv_task(void *ctx)
{
    (void)ctx;
    char buf[8];
    ssize_t n = cogo_net_recv((int)atomic_load(&wb_acc_cfd), buf, sizeof(buf), 0);
    atomic_store(&wb_n, (long)n);
    atomic_store(&wb_flag, 1);
    return COGO_OK;
}

static cogo_result wb_send_task(void *ctx)
{
    (void)ctx;
    ssize_t n = cogo_net_send((int)atomic_load(&wb_acc_cfd), "ok", 2, 0);
    atomic_store(&wb_n, (long)n);
    atomic_store(&wb_flag, 1);
    return COGO_OK;
}

T_TEST(wb_net_accept_registered_nonblocking)
{
    T_REQUIRE(t_ensure_started());
    int lport = 0;
    T_REQUIRE(wb_tcp_listen(&wb_lfd, &lport) == 0);
    T_REQUIRE_EQ(cogo_fd_register(wb_lfd), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_set_nonblocking(wb_lfd, 1), COGO_OK);

    atomic_store(&wb_acc_cfd, -1);
    atomic_store(&wb_acc_flag, 0);
    T_REQUIRE(cogo_go(wb_accept_task, NULL) != (cogo_id)0);
    cogo_sleep_us(50000); /* accept parked on the listener */

    /* raw blocking connect from main - loopback completes immediately */
#if defined(_WIN32)
    t_wsa_init();
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int c_is_socket = 1;
#else
    int c = socket(AF_INET, SOCK_STREAM, 0);
    int c_is_socket = (c >= 0);
#endif
    T_REQUIRE(c_is_socket);
    struct sockaddr_in da;
    memset(&da, 0, sizeof(da));
    da.sin_family = AF_INET;
    da.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    da.sin_port = htons((uint16_t)lport);
#if defined(_WIN32)
    T_REQUIRE(connect(c, (struct sockaddr *)&da, sizeof(da)) == 0);
#else
    T_REQUIRE(connect(c, (struct sockaddr *)&da, sizeof(da)) == 0);
#endif

    T_REQUIRE(t_wait_flag(&wb_acc_flag));
    T_REQUIRE(t_wait_idle());
    int cfd = (int)atomic_load(&wb_acc_cfd);
    T_CHECK(cfd >= 0);
    if (cfd >= 0) {
        /* contract: accepted fd arrives registered + non-blocking */
        T_CHECK_EQ(cogo_fd_is_nonblocking(cfd), 1);

        /* data path over the accepted fd via the coroutine API */
        const char *msg = "hi";
#if defined(_WIN32)
        T_CHECK(send(c, msg, 2, 0) == 2);
#else
        T_CHECK(send(c, msg, 2, 0) == 2);
#endif
        atomic_store(&wb_n, 0);
        atomic_store(&wb_flag, 0);
        T_REQUIRE(cogo_go(wb_recv_task, NULL) != (cogo_id)0);
        T_REQUIRE(t_wait_flag(&wb_flag));
        T_CHECK_EQ(atomic_load(&wb_n), 2); /* recv got "hi" */

        atomic_store(&wb_flag, 0);
        T_REQUIRE(cogo_go(wb_send_task, NULL) != (cogo_id)0);
        char rb[2];
        int rr = 0;
#if defined(_WIN32)
        while ((rr = recv(c, rb, 2, 0)) < 0) {}
#else
        while ((rr = (int)recv(c, rb, 2, 0)) < 0) {}
#endif
        T_CHECK_EQ(rr, 2);
        T_CHECK(rb[0] == 'o' && rb[1] == 'k'); /* send pushed "ok" */
        T_REQUIRE(t_wait_flag(&wb_flag));
        T_REQUIRE(t_wait_idle());

        T_CHECK_EQ(cogo_fd_unregister(cfd), COGO_OK);
        T_CHECK_EQ(cogo_fd_on_close(cfd), COGO_OK);
        x_close(cfd);
    }
#if defined(_WIN32)
    closesocket(c);
#else
    close(c);
#endif
    T_CHECK_EQ(cogo_fd_unregister(wb_lfd), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(wb_lfd), COGO_OK);
    x_close(wb_lfd);
}

/* net_connect contract (netio.h): forces non-blocking, parks during
 * EINPROGRESS, checks SO_ERROR; on success the peer can accept. */
static atomic_int wb_conn_rc, wb_conn_flag;
static atomic_int wb_conn_sfd;

static cogo_result wb_connect_task(void *ctx)
{
    (void)ctx;
    int s = (int)(intptr_t)socket(AF_INET, SOCK_STREAM, 0);
    atomic_store(&wb_conn_sfd, s);
    if (s < 0) {
        atomic_store(&wb_conn_rc, -1000);
        atomic_store(&wb_conn_flag, 1);
        return COGO_OK;
    }
    cogo_fd_register(s);
    cogo_fd_set_nonblocking(s, 1);
    struct sockaddr_in da;
    memset(&da, 0, sizeof(da));
    da.sin_family = AF_INET;
    da.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    da.sin_port = htons((uint16_t)wb_conn_port);
    int rc = cogo_net_connect(s, (struct sockaddr *)&da, sizeof(da));
    atomic_store(&wb_conn_rc, rc);
    if (rc == 0) {
        atomic_store(&wb_n, (long)cogo_net_send(s, "ab", 2, 0));
    }
    atomic_store(&wb_conn_flag, 1);
    return COGO_OK;
}

T_TEST(wb_net_connect_establishes)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE(wb_tcp_listen(&wb_lfd, &wb_conn_port) == 0);
    atomic_store(&wb_conn_rc, 0);
    atomic_store(&wb_conn_flag, 0);
    atomic_store(&wb_conn_sfd, -1);
    atomic_store(&wb_n, 0);
    T_REQUIRE(cogo_go(wb_connect_task, NULL) != (cogo_id)0);
    cogo_sleep_us(50000); /* connect in EINPROGRESS / parked */

#if defined(_WIN32)
    SOCKET peer = accept((SOCKET)(intptr_t)wb_lfd, NULL, NULL);
    T_CHECK(peer != INVALID_SOCKET);
#else
    int peer = (int)accept(wb_lfd, NULL, NULL);
    T_CHECK(peer >= 0);
#endif
    T_REQUIRE(t_wait_flag(&wb_conn_flag));
    T_CHECK_EQ(atomic_load(&wb_conn_rc), 0);      /* SO_ERROR clean */
    T_CHECK_EQ(atomic_load(&wb_n), 2);            /* send wrote 2 */
    char rb[2];
    memset(rb, 0, sizeof(rb));
#if defined(_WIN32)
    int rn = (int)recv(peer, rb, 2, 0);
    closesocket(peer);
    closesocket((SOCKET)(intptr_t)wb_lfd);
#else
    int rn = (int)recv(peer, rb, 2, 0);
    close(peer);
    close(wb_lfd);
#endif
    T_CHECK_EQ(rn, 2);
    T_CHECK(rb[0] == 'a' && rb[1] == 'b');
    int s = (int)atomic_load(&wb_conn_sfd);
    if (s >= 0) {
        cogo_fd_unregister(s);
        cogo_fd_on_close(s);
        x_close(s);
    }
    cogo_fd_unregister(wb_lfd);
    cogo_fd_on_close(wb_lfd);
    T_REQUIRE(t_wait_idle());
}

/* recvmsg/sendmsg: scatter/gather over the same reactor loop (POSIX:
 * msghdr shape; covered per-family on POSIX only). */
#if !defined(_WIN32)
static atomic_long wb_msg_n1, wb_msg_n2;
static atomic_int  wb_msg_flag;

static cogo_result wb_msg_task(void *ctx)
{
    (void)ctx;
    struct msghdr mh;
    struct iovec iov[2];
    char b1[2], b2[3];
    memset(&mh, 0, sizeof(mh));
    iov[0].iov_base = b1;
    iov[0].iov_len = 2;
    iov[1].iov_base = b2;
    iov[1].iov_len = 3;
    mh.msg_iov = iov;
    mh.msg_iovlen = 2;
    ssize_t n = cogo_net_recvmsg(g_sv[0], &mh, 0);
    atomic_store(&wb_msg_n1, (long)n);
    atomic_store(&wb_msg_flag, (n == 5 && b1[0] == 'h' && b2[2] == 'o') ? 2 : 1);

    char s1[] = "ab", s2[] = "cd";
    iov[0].iov_base = s1;
    iov[0].iov_len = 2;
    iov[1].iov_base = s2;
    iov[1].iov_len = 2;
    mh.msg_iov = iov;
    mh.msg_iovlen = 2;
    n = cogo_net_sendmsg(g_sv[0], &mh, 0);
    atomic_store(&wb_msg_n2, (long)n);
    atomic_store(&wb_msg_flag, 3);
    return COGO_OK;
}

T_TEST(wb_net_recvmsg_sendmsg_iovec)
{
    T_REQUIRE(t_ensure_started());
    T_REQUIRE(t_managed_pair(g_sv));
    atomic_store(&wb_msg_n1, -1);
    atomic_store(&wb_msg_n2, -1);
    atomic_store(&wb_msg_flag, 0);
    T_REQUIRE(write(g_sv[1], "hello", 5) == 5); /* data ready */
    T_REQUIRE(cogo_go(wb_msg_task, NULL) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&wb_msg_flag));
    T_CHECK_EQ(atomic_load(&wb_msg_n1), 5);   /* both iovs filled */
    char rb[4];
    T_CHECK_EQ((int)read(g_sv[1], rb, 4), 4);
    T_CHECK(rb[0] == 'a' && rb[3] == 'd');    /* sendmsg sent both iovs */
    T_CHECK_EQ(atomic_load(&wb_msg_n2), 4);
    T_CHECK_EQ(cogo_fd_on_close(g_sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(g_sv[1]), COGO_OK);
    x_close(g_sv[0]);
    x_close(g_sv[1]);
    T_REQUIRE(t_wait_idle());
}
#endif /* !_WIN32 */

/* epoll_wait (netio.h): coroutine path parks on the epfd itself
 * ("epoll-in-epoll is legal"); OS-thread path is a plain passthrough. */
#if !defined(_WIN32)
#include <sys/epoll.h>
#include <errno.h>
#include <stdio.h>

static atomic_int wb_ep_n, wb_ep_fd, wb_ep_ev, wb_ep_flag;
static int wb_epfd; /* the case sets this before going the task */

static cogo_result wb_epoll_task(void *ctx)
{
    (void)ctx;
    struct epoll_event evs[8];
    memset(evs, 0, sizeof(evs));
    int n = cogo_net_epoll_wait(wb_epfd, evs, 8, 2000);
    atomic_store(&wb_ep_n, n);
    if (n == 1) {
        atomic_store(&wb_ep_fd, evs[0].data.fd);
        atomic_store(&wb_ep_ev, (int)evs[0].events);
    }
    atomic_store(&wb_ep_flag, 1);
    return COGO_OK;
}

T_TEST(wb_net_epoll_wait_coroutine_and_os)
{
    T_REQUIRE(t_ensure_started());
    int epfd = epoll_create1(0);
    T_REQUIRE(epfd >= 0);
    T_REQUIRE(t_managed_pair(g_sv));
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = g_sv[0];
    T_REQUIRE(epoll_ctl(epfd, EPOLL_CTL_ADD, g_sv[0], &ev) == 0);
    /* the coroutine parks on the epfd via fd_wait -> must be registered */
    wb_epfd = epfd;
    T_REQUIRE_EQ(cogo_fd_register(epfd), COGO_OK);
    T_REQUIRE_EQ(cogo_fd_set_nonblocking(epfd, 1), COGO_OK);
    T_REQUIRE(write(g_sv[1], "x", 1) == 1); /* event already pending */

    atomic_store(&wb_ep_n, -1);
    atomic_store(&wb_ep_fd, -1);
    atomic_store(&wb_ep_ev, 0);
    atomic_store(&wb_ep_flag, 0);
    T_REQUIRE(cogo_go(wb_epoll_task, NULL) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&wb_ep_flag));
    T_REQUIRE(t_wait_idle());
    T_CHECK_EQ(atomic_load(&wb_ep_n), 1);
    T_CHECK_EQ(atomic_load(&wb_ep_fd), g_sv[0]);
    T_CHECK((atomic_load(&wb_ep_ev) & (int)EPOLLIN) != 0);

    /* OS-thread path: passthrough epoll_pwait (empty set, timeout 0) */
    int epfd2 = epoll_create1(0);
    T_REQUIRE(epfd2 >= 0);
    struct epoll_event evs2[2];
    T_CHECK_EQ(cogo_net_epoll_wait(epfd2, evs2, 2, 0), 0);
    close(epfd2);

    cogo_fd_unregister(epfd);
    cogo_fd_on_close(epfd);
    close(epfd);
    cogo_fd_on_close(g_sv[0]);
    cogo_fd_on_close(g_sv[1]);
    x_close(g_sv[0]);
    x_close(g_sv[1]);
    T_REQUIRE(t_wait_idle());
}
#endif /* !_WIN32 */

/* fd_set_deadline (timer.h): attach/detach by fd; bad fd -> EINVAL;
 * >= table max -> EINVAL. */
T_TEST(wb_fd_set_deadline_attach_detach)
{
    cogo_deadline *dl = cogo_deadline_new(cogo_now_us() + 1000 * 1000);
    T_REQUIRE(dl != NULL);
    T_CHECK_EQ(cogo_fd_set_deadline(1234, dl), COGO_OK);
    T_CHECK_EQ(cogo_fd_set_deadline(1234, NULL), COGO_OK); /* detach */
    T_CHECK_EQ(cogo_fd_set_deadline(-1, NULL), COGO_EINVAL);
    T_CHECK_EQ(cogo_fd_set_deadline(5000, dl), COGO_EINVAL); /* > table max */
    T_CHECK_EQ(cogo_deadline_free(dl), COGO_OK);
}

/* install_signal_shutdown (cogo.h): off unless called; safe to re-call.
 * POSIX: SIGINT/SIGTERM watcher, second call is a no-op OK. Windows v0.1:
 * no POSIX signals, the contract is EUNSUPPORTED (scheduler.c). */
T_TEST(wb_install_signal_shutdown_idempotent)
{
#if defined(_WIN32)
    T_CHECK_EQ(cogo_install_signal_shutdown(), COGO_EUNSUPPORTED);
    T_CHECK_EQ(cogo_install_signal_shutdown(), COGO_EUNSUPPORTED);
#else
    T_CHECK_EQ(cogo_install_signal_shutdown(), COGO_OK);
    T_CHECK_EQ(cogo_install_signal_shutdown(), COGO_OK);
#endif
}

/* default_scheduler (cogo.h): always non-NULL, stable, and submissions
 * run. */
static atomic_int wb_ds_flag;

static cogo_result wb_ds_task(void *ctx)
{
    (void)ctx;
    atomic_store(&wb_ds_flag, 1);
    return COGO_OK;
}

T_TEST(wb_default_scheduler_nonnull_runs)
{
    T_REQUIRE(t_ensure_started());
    cogo_scheduler *s = cogo_default_scheduler();
    T_CHECK(s != NULL);
    T_CHECK(s == cogo_default_scheduler()); /* stable pointer */
    atomic_store(&wb_ds_flag, 0);
    T_CHECK(cogo_go(wb_ds_task, NULL) != (cogo_id)0);
    T_REQUIRE(t_wait_flag(&wb_ds_flag));
    T_REQUIRE(t_wait_idle());
}

/* introspection (netio.h): get_hooks fills the struct (EINVAL on NULL);
 * hook_active is 0 for NULL/unknown/uninstalled; reactor_count reflects
 * the running reactor (forced up by an fd_wait first). */
/* wait for one managed fd from a coroutine (reactor path on both
 * POSIX epoll and Windows IOCP) */
static atomic_long wb_intro_r;

static cogo_result wb_intro_wait_task(void *ctx)
{
    int fd = (int)(intptr_t)ctx;
    cogo_result r = cogo_fd_wait_writable(fd, cogo_now_us() + 500 * 1000);
    atomic_store(&wb_intro_r, (long)r);
    return COGO_OK;
}

T_TEST(wb_netio_introspection)
{
    T_REQUIRE(t_ensure_started());
    /* force the reactor up so the count reflects the running state: a
     * coroutine fd_wait is what arms it on both backends */
    int sv[2];
    T_REQUIRE(t_managed_pair(sv));
    atomic_store(&wb_intro_r, -1);
    T_REQUIRE(cogo_go(wb_intro_wait_task, (void *)(intptr_t)sv[0]) != (cogo_id)0);
    int iw = 0;
    while (atomic_load(&wb_intro_r) == -1 && iw++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ((cogo_result)atomic_load(&wb_intro_r), COGO_OK);
    T_REQUIRE(t_wait_idle());
    int exp_reactor =
#if defined(_WIN32)
        1;
#else
        2; /* options_netio_knobs: reactor_count=2 on epoll */
#endif
    T_CHECK_EQ(cogo_netio_reactor_count(), exp_reactor);

    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_NONE), COGO_OK);
    cogo_libc_hooks h;
    memset(&h, 0, sizeof(h));
    T_CHECK_EQ(cogo_netio_get_hooks(&h), COGO_OK);
    T_CHECK_EQ(cogo_netio_get_hooks(NULL), COGO_EINVAL);
#if !defined(_WIN32)
    T_CHECK(h.read == NULL && h.write == NULL); /* NONE hooks nothing */
#endif
    T_CHECK_EQ(cogo_netio_hook_active("recv"), 0); /* nothing hooked */
    T_CHECK_EQ(cogo_netio_hook_active(NULL), 0);
    T_CHECK_EQ(cogo_netio_hook_active("bogus"), 0);
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[1]), COGO_OK);
    x_close(sv[0]);
    x_close(sv[1]);
}

/* ---- 全面白盒：netio reactor 清理 / EOF / hook 生命周期（W-34） ------ */

/* fd_wait timing out on a reactor-parked fd must clean the slot and
 * disarm (the !fired && !canceled branch), and the fd stays usable.
 * The wait runs inside a coroutine so the reactor path is really taken
 * (POSIX epoll / Windows IOCP); the second wait proves the slot is free. */
static atomic_long wb_rt_r;

static cogo_result wb_rt_timeout_task(void *ctx)
{
    int fd = (int)(intptr_t)ctx;
    cogo_result r = cogo_fd_wait(fd, COGO_EV_READ,
                                 cogo_now_us() + 50 * 1000, NULL);
    atomic_store(&wb_rt_r, (long)r);
    return COGO_OK;
}

T_TEST(wb_netio_reactor_timeout_cleans_slot)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_managed_pair(sv));
    atomic_store(&wb_rt_r, -1);
    T_REQUIRE(cogo_go(wb_rt_timeout_task, (void *)(intptr_t)sv[0]) != (cogo_id)0);
    int w = 0;
    while (atomic_load(&wb_rt_r) == -1 && w++ < 5000) cogo_sleep_us(1000);
    T_CHECK_EQ((cogo_result)atomic_load(&wb_rt_r), COGO_ETIMEDOUT);
    T_REQUIRE(t_wait_idle());
    /* slot must be clean: the same fd can wait again and succeed */
    T_REQUIRE(cogo_net_write(sv[1], "x", 1) == 1);
    T_CHECK_EQ(cogo_fd_wait(sv[0], COGO_EV_READ,
                            cogo_now_us() + 500 * 1000, NULL),
               COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[0]), COGO_OK);
    T_CHECK_EQ(cogo_fd_on_close(sv[1]), COGO_OK);
    x_close(sv[0]);
    x_close(sv[1]);
}

/* read_full on a peer-closed socket: 0 bytes read, errno=ECONNRESET */
T_TEST(wb_netio_read_full_eof)
{
    T_REQUIRE(t_ensure_started());
    int sv[2];
    T_REQUIRE(t_pair(sv) == 0);            /* loopback TCP on Windows */
    T_REQUIRE_EQ(cogo_fd_register(sv[0]), COGO_OK);
    x_close(sv[1]);                        /* peer gone */
    cogo_sleep_us(20 * 1000);
    char buf[8];
    errno = 0;
    T_CHECK_EQ(cogo_net_read_full(sv[0], buf, sizeof(buf)), 0);
    T_CHECK_EQ(errno, ECONNRESET);
    cogo_fd_on_close(sv[0]);
    x_close(sv[0]);
}

#if !defined(_WIN32)
/* STATIC hook lifecycle (POSIX-only: Windows has no preload; install
 * returns EUNSUPPORTED there): install (idempotent), hook_active truth
 * table, socketpair auto-registers, describe truncation, coroutine read
 * takes the managed path while unregistered fds pass straight through */
static int wbn_pair[2];
static char wbn_report[512];

static atomic_int wbn_read_r;

static cogo_result wbn_hook_reader(void *ctx)
{
    (void)ctx;
    char b[4];
    /* unregistered fd while installed: straight passthrough, no park */
    int dn = open("/dev/null", O_RDONLY);
    if (dn < 0) {
        atomic_store(&wbn_read_r, -100);
        return COGO_OK;
    }
    ssize_t r1 = read(dn, b, sizeof(b)); /* 0 = EOF, delivered directly */
    close(dn);
    /* registered socketpair with data: the hook takes the managed path */
    ssize_t r2 = read(wbn_pair[0], b, sizeof(b));
    atomic_store(&wbn_read_r, (r1 == 0 && r2 == 2) ? 0 : -200);
    return COGO_OK;
}

T_TEST(wb_netio_hook_static_lifecycle)
{
    T_REQUIRE(t_ensure_started());
    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_NET), COGO_OK);
    T_CHECK_EQ(cogo_hook_install(COGO_HOOK_TARGET_NET), COGO_OK); /* idempotent */
    T_CHECK_EQ(cogo_netio_hook_active("read"), 1);
    T_CHECK_EQ(cogo_netio_hook_active("sendmsg"), 1);
    T_CHECK_EQ(cogo_netio_hook_active("bogus_name"), 0);

    T_REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, wbn_pair) == 0);
    /* installed: socketpair auto-registers both ends nonblocking */
    T_CHECK_EQ(cogo_fd_is_nonblocking(wbn_pair[0]), 1);
    T_CHECK_EQ(cogo_fd_is_nonblocking(wbn_pair[1]), 1);

    T_CHECK_EQ(cogo_netio_describe(wbn_report, sizeof(wbn_report)), COGO_OK);
    T_CHECK_EQ(cogo_netio_describe(wbn_report, 8), COGO_ERROR); /* truncated */

    T_REQUIRE(write(wbn_pair[1], "ok", 2) == 2);
    atomic_store(&wbn_read_r, -1);
    cogo_id id = cogo_go(wbn_hook_reader, NULL);
    T_REQUIRE(id != (cogo_id)0);
    int waited = 0;
    while (atomic_load(&wbn_read_r) == -1) {
        cogo_sleep_us(1000);
        if (++waited > 4000) break;
    }
    T_CHECK_EQ(atomic_load(&wbn_read_r), 0);
    t_wait_idle();

    cogo_fd_on_close(wbn_pair[0]);
    cogo_fd_on_close(wbn_pair[1]);
    close(wbn_pair[0]); close(wbn_pair[1]);

    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK);
    T_CHECK_EQ(cogo_netio_uninstall(), COGO_OK); /* idempotent */
    T_CHECK_EQ(cogo_netio_hook_active("read"), 0);
}
#endif /* !_WIN32 */

T_MAIN_BEGIN
T_CASE(options_netio_knobs)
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
    T_CASE(wb_net_accept_registered_nonblocking)
    T_CASE(wb_net_connect_establishes)
#if !defined(_WIN32)
    T_CASE(wb_net_recvmsg_sendmsg_iovec)
    T_CASE(wb_net_epoll_wait_coroutine_and_os)
#endif
    T_CASE(wb_fd_set_deadline_attach_detach)
    T_CASE(wb_install_signal_shutdown_idempotent)
    T_CASE(wb_default_scheduler_nonnull_runs)
    T_CASE(wb_netio_introspection)
    T_CASE(wb_netio_reactor_timeout_cleans_slot)
    T_CASE(wb_netio_read_full_eof)
#if !defined(_WIN32)
    T_CASE(wb_netio_hook_static_lifecycle)
#endif
T_MAIN_END
