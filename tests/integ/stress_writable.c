/* Stress: same-fd alternating readable/writable waits over a live socketpair,
 * 4 pairs in parallel - replicates the echo-loopback shape that stalls.
 * A stalls (deadline instead of immediate fire) => lost wakeup. */
#include "test.h"
#include "cogo/cogo.h"
#include "cogo/netio.h"
#include <stdio.h>
#include <stdatomic.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <unistd.h>
static void x_close(int fd) { if (fd >= 0) close(fd); }
static int i_socketpair(int sv[2])
{
    return socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
}
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
static void x_close(int fd)
{
    if (fd >= 0) closesocket((SOCKET)(uintptr_t)fd);
}
static void i_wsa_init(void)
{
    static atomic_int done;
    if (atomic_exchange(&done, 1) == 0) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}
/* Windows has no AF_UNIX pairs; mirror netio_win.c raw_socketpair's
 * loopback TCP pair. Call i_wsa_init() before the first socket() call. */
static int i_socketpair(int sv[2])
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(l, 1) != 0) {
        closesocket(l);
        return -1;
    }
    int len = (int)sizeof(a);
    if (getsockname(l, (struct sockaddr *)&a, &len) != 0) {
        closesocket(l);
        return -1;
    }
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (c == INVALID_SOCKET) { closesocket(l); return -1; }
    if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) {
        closesocket(c);
        closesocket(l);
        return -1;
    }
    SOCKET s = accept(l, NULL, NULL);
    closesocket(l);
    if (s == INVALID_SOCKET) { closesocket(c); return -1; }
    sv[0] = (int)(uintptr_t)c;
    sv[1] = (int)(uintptr_t)s;
    return 0;
}
#endif

#define NPAIRS 4
static int g_sv[NPAIRS][2];
static atomic_int g_done;
static atomic_int g_stalls;
static atomic_int g_phase[2 * NPAIRS]; /* latest phase per coroutine */

static void i_mark(int idx, int ph) { atomic_store(&g_phase[idx], ph); }

static const char *i_phname(int ph)
{
    switch (ph) {
    case 1: return "ping:wait-W";
    case 2: return "ping:write";
    case 3: return "ping:wait-R";
    case 4: return "ping:read";
    case 5: return "pong:wait-R";
    case 6: return "pong:read";
    case 7: return "pong:wait-W";
    case 8: return "pong:write";
    default: return "?";
    }
}

static int i_wait_ev(int fd, int ev, cogo_us dl, int *out)
{
    cogo_us t0 = cogo_now_us();
    cogo_result r = cogo_fd_wait(fd, ev, dl, out);
    if (r != COGO_OK) return -1;
    if (cogo_now_us() - t0 > 100 * 1000) /* >100ms: lost the fast wakeup */
        atomic_fetch_add(&g_stalls, 1);
    return 0;
}

static cogo_result t_pinger(void *ctx)
{
    intptr_t p = (intptr_t)ctx;
    int idx = (int)(2 * p);
    int w = g_sv[p][0];
    char b[256] = { 1 };
    char r[256];
    for (int i = 0; i < 4000; i++) {
        int ev = 0;
        i_mark(idx, 1);
        if (i_wait_ev(w, COGO_EV_WRITE, cogo_now_us() + 500 * 1000, &ev))
            break;
        i_mark(idx, 2);
        if (cogo_net_write(w, b, sizeof(b)) != (ssize_t)sizeof(b)) break;
        i_mark(idx, 3);
        if (i_wait_ev(w, COGO_EV_READ, cogo_now_us() + 500 * 1000, &ev))
            break;
        i_mark(idx, 4);
        if (cogo_net_read(w, r, sizeof(r)) != (ssize_t)sizeof(r)) break;
    }
    atomic_fetch_add(&g_done, 1);
    return COGO_OK;
}

static cogo_result t_ponger(void *ctx)
{
    intptr_t p = (intptr_t)ctx;
    int idx = (int)(2 * p + 1);
    int r = g_sv[p][1];
    char b[256], o[256];
    long got = 0;
    for (;;) {
        int ev = 0;
        i_mark(idx, 5);
        if (i_wait_ev(r, COGO_EV_READ, cogo_now_us() + 500 * 1000, &ev))
            break;
        i_mark(idx, 6);
        ssize_t n = cogo_net_read(r, b, sizeof(b));
        if (n <= 0) break;
        got += n;
        i_mark(idx, 7);
        if (i_wait_ev(r, COGO_EV_WRITE, cogo_now_us() + 500 * 1000, &ev))
            break;
        i_mark(idx, 8);
        if (cogo_net_write(r, b, (size_t)n) != n) break;
        if (got >= 4000 * (long)sizeof(b)) break; /* all echoed */
    }
    atomic_fetch_add(&g_done, 1);
    return COGO_OK;
}

T_TEST(stress_echo_shape)
{
    T_REQUIRE_EQ(cogo_start(2, 4, NULL) == COGO_OK ||
                 cogo_start(2, 4, NULL) == COGO_EBADSTATE, 1);
#if defined(_WIN32)
    i_wsa_init(); /* winsock must be up before the first socket() call */
#endif
    atomic_store(&g_done, 0);
    atomic_store(&g_stalls, 0);
    for (intptr_t p = 0; p < NPAIRS; p++) {
        T_REQUIRE(i_socketpair(g_sv[p]) == 0);
        T_REQUIRE_EQ(cogo_fd_register(g_sv[p][0]), COGO_OK);
        T_REQUIRE_EQ(cogo_fd_register(g_sv[p][1]), COGO_OK);
        T_REQUIRE(cogo_go(t_pinger, (void *)p) != (cogo_id)0);
        T_REQUIRE(cogo_go(t_ponger, (void *)p) != (cogo_id)0);
    }
    int waited = 0;
    while (atomic_load(&g_done) < 2 * NPAIRS) {
        cogo_sleep_us(1000);
        if (++waited > 30000) {
            for (int k = 0; k < 2 * NPAIRS; k++)
                fprintf(stderr, "[stress2] coro%d phase=%s\n", k,
                        i_phname(atomic_load(&g_phase[k])));
            break;
        }
    }
    for (int p = 0; p < NPAIRS; p++) {
        cogo_fd_on_close(g_sv[p][0]);
        cogo_fd_on_close(g_sv[p][1]);
        x_close(g_sv[p][0]);
        x_close(g_sv[p][1]);
    }
    if (atomic_load(&g_stalls))
        fprintf(stderr, "[stress2] stalls=%d\n", (int)atomic_load(&g_stalls));
    T_CHECK_EQ(atomic_load(&g_done), 2 * NPAIRS);
    T_CHECK_EQ(atomic_load(&g_stalls), 0);
}

T_MAIN_BEGIN
T_CASE(stress_echo_shape)
T_MAIN_END
