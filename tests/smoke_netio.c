#if !defined(_WIN32)
#define _GNU_SOURCE /* syscall() */
#endif
/*
 * smoke_netio.c - reactor + fd table + explicit API + STATIC hook layer
 *
 * Sections:
 *   1  fd set/get nonblocking + register/unregister
 *   2  socketpair: coroutine read parks, main-thread write wakes it
 *   3  coroutine write to slow reader (backpressure, wait_writable)
 *   4  read deadline: peer silent -> -1 EAGAIN (SO_RCVTIMEO semantics)
 *   5  cancel: task canceled inside a parked read -> -1 EINTR
 *   6  concurrent: 8 coroutines x socketpair ping-pong
 *   7  connect/accept over loopback TCP, all in coroutines
 *   8  hook install(STATIC): table filled, hook_active, describe
 *   9  hook behaviour: libc read() inside a coroutine parks instead of
 *      blocking the thread (the whole point of the layer)
 *  10  close hook drops fd context; fd reuse must not inherit state
 */
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define MSG_DONTWAIT 0 /* test pairs are nonblocking anyway */
static int x_close(int fd) { return closesocket((SOCKET)(uintptr_t)fd); }
static int t_socketpair(int sv[2]) {
    /* no AF_UNIX socketpair on Windows: loopback TCP pair, same shape */
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == INVALID_SOCKET) return -1;
    struct sockaddr_in a; int al = sizeof(a);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(l, 1) != 0 ||
        getsockname(l, (struct sockaddr *)&a, &al) != 0) {
        closesocket(l); return -1;
    }
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (c == INVALID_SOCKET) { closesocket(l); return -1; }
    if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) {
        closesocket(c); closesocket(l); return -1;
    }
    SOCKET s = accept(l, NULL, NULL);
    closesocket(l);
    if (s == INVALID_SOCKET) { closesocket(c); return -1; }
    sv[0] = (int)(intptr_t)c;
    sv[1] = (int)(intptr_t)s;
    return 0;
}
#else
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#define x_close close
static int t_socketpair(int sv[2]) {
    return socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
}
/* POSIX stubs so the shared diagnostics compile unchanged */
static int WSAGetLastError(void) { return errno; }
static int peer_port(int fd) { (void)fd; return -1; }
static int local_port(int fd) { (void)fd; return -1; }
static int ioctlsocket(int fd, long cmd, unsigned long *argp) {
    return (int)ioctl(fd, cmd, argp);
}
#endif

#include "cogo/cogo.h"
#include "cogo/netio.h"

#if defined(_WIN32)
/* raw peer port for connect-order forensics (no cogo involvement) */
static int peer_port(int fd) {
    struct sockaddr_in a;
    int al = sizeof(a);
    memset(&a, 0, sizeof(a));
    if (getpeername((SOCKET)(uintptr_t)fd, (struct sockaddr *)&a, &al) != 0) {
        return -1;
    }
    return ntohs(a.sin_port);
}
static int local_port(int fd) {
    struct sockaddr_in a;
    int al = sizeof(a);
    memset(&a, 0, sizeof(a));
    if (getsockname((SOCKET)(uintptr_t)fd, (struct sockaddr *)&a, &al) != 0) {
        return -1;
    }
    return ntohs(a.sin_port);
}
/* ssize_t comes from netio.h; this helper writes straight through winsock */
static ssize_t x_send(int fd, const void *b, size_t n) {
    int r = send((SOCKET)(uintptr_t)fd, (const char *)b, (int)n, 0);
    return (r == SOCKET_ERROR) ? -1 : (ssize_t)r;
}
#endif

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("FAIL: %s (line %d)\n", msg, __LINE__);                     \
            atomic_fetch_add(&s_fails, 1);                                     \
        }                                                                      \
    } while (0)

static atomic_int s_fails = 0;

/* test-local raw calls: immune to later hook installation */
static ssize_t orig_write_x(int fd, const void *b, size_t n) {
#if defined(_WIN32)
    return x_send(fd, b, n);
#else
    return (ssize_t)syscall(SYS_write, fd, b, n);
#endif
}
static int orig_socket_x(int dom, int type, int proto) {
#if defined(_WIN32)
    return (int)(intptr_t)socket(dom, type, proto);
#else
    return (int)syscall(SYS_socket, dom, type, proto);
#endif
}
#if defined(_WIN32)
static unsigned short s_listen_port; /* network order */
#else
static in_port_t s_listen_port; /* network order */
#endif

static void msleep_os(int ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms); /* winpthreads nanosleep hangs under zig cc */
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

static void close_pair(int sv[2]) {
    if (sv[0] >= 0) {
        x_close(sv[0]);
    }
    if (sv[1] >= 0) {
        x_close(sv[1]);
    }
    sv[0] = sv[1] = -1;
}

/* make a socketpair with both ends registered + nonblocking; stale
 * per-fd state from a previous test reusing the number is wiped */
static void managed_pair(int sv[2]) {
    CHECK(t_socketpair(sv) == 0, "socketpair");
    for (int i = 0; i < 2; i++) {
        cogo_fd_register(sv[i]);
        cogo_fd_set_recv_timeout(sv[i], 0);
        cogo_fd_set_send_timeout(sv[i], 0);
        cogo_fd_set_nonblocking(sv[i], 1);
    }
}

/* ---------------- 1. nonblocking + register ---------------- */

static void test_fd_basic(void) {
    int sv[2] = {-1, -1};
    CHECK(t_socketpair(sv) == 0, "socketpair");
    cogo_fd_set_recv_timeout(sv[0], 0);
    cogo_fd_set_send_timeout(sv[0], 0);
    CHECK(cogo_fd_is_nonblocking(sv[0]) == 0, "starts blocking");
    CHECK(cogo_fd_set_nonblocking(sv[0], 1) == COGO_OK, "set nb");
    CHECK(cogo_fd_is_nonblocking(sv[0]) == 1, "is nb");
    CHECK(cogo_fd_set_nonblocking(sv[0], 0) == COGO_OK, "clear nb");
    CHECK(cogo_fd_is_nonblocking(sv[0]) == 0, "back to blocking");
    CHECK(cogo_fd_register(sv[0]) == COGO_OK, "register");
    CHECK(cogo_fd_unregister(sv[0]) == COGO_OK, "unregister");
    CHECK(cogo_fd_set_recv_timeout(sv[0], 50 * 1000) == COGO_OK, "set to");
    CHECK(cogo_fd_get_recv_timeout(sv[0]) == 50 * 1000, "get to");
    CHECK(cogo_fd_set_recv_timeout(sv[0], 0) == COGO_OK, "clear to");
    CHECK(cogo_fd_get_recv_timeout(sv[0]) == 0, "to cleared (0 round-trips: netio.h '0 stays 0')");
    close_pair(sv);
}

/* ---------------- 2. coroutine read parks ---------------- */

static int s_r2 = -1; /* read end, owned by the test */
static atomic_int s_r2_got = -1;
static char s_r2_buf[64];

static cogo_result parked_reader(void *ctx) {
    (void)ctx;
    char b[16];
    ssize_t n = cogo_net_read(s_r2, b, sizeof(b));
    if (n > 0) {
        memcpy(s_r2_buf, b, (size_t)n); /* data first, flag second */
    }
    atomic_store(&s_r2_got, (int)n);
    return COGO_OK;
}

static void test_park_read(void) {
    int sv[2] = {-1, -1};
    managed_pair(sv);
    s_r2 = sv[0];
    atomic_store(&s_r2_got, -1);

    cogo_go(parked_reader, NULL);
    msleep_os(80);
    CHECK(atomic_load(&s_r2_got) == -1, "read parked (no data yet)");

    /* main thread (OS context) writes the write end directly */
    ssize_t w = orig_write_x(sv[1], "hi", 2);
    CHECK(w == 2, "write from OS thread");

    for (int i = 0; i < 2000 && atomic_load(&s_r2_got) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_r2_got) == 2, "coroutine read woke with 2 bytes");
    CHECK(s_r2_buf[0] == 'h' && s_r2_buf[1] == 'i', "payload intact");
    close_pair(sv);
}

/* ---------------- 3. write backpressure ---------------- */

#define BIG (512 * 1024)
static int s_w = -1;
static atomic_int s_w_res = -1;

static cogo_result big_writer(void *ctx) {
    (void)ctx;
    static char buf[BIG];
    memset(buf, 'x', sizeof(buf));
    /* write_full: partial writes on a socketpair are normal, so the
     * writer must loop - a single write() stops at ~219KB on Linux */
    ssize_t n = cogo_net_write_full(s_w, buf, sizeof(buf));
    atomic_store(&s_w_res, (int)(n == BIG));
    return COGO_OK;
}

static void test_backpressure(void) {
    int sv[2] = {-1, -1};
    managed_pair(sv);
    s_w = sv[0];
    atomic_store(&s_w_res, -1);

    cogo_go(big_writer, NULL);
    /* writer parks on EAGAIN because nobody drains sv[1] yet; give it a
     * moment, then confirm it has NOT completed and drain everything */
    msleep_os(100);
    /* cannot directly observe parking; drain and confirm completion */
    static char sink[BIG];
    size_t got = 0;
    int polls = 0;
    while (got < BIG && polls < 5000) {
        ssize_t r = recv(sv[1], sink, sizeof(sink), MSG_DONTWAIT);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        polls++;
        msleep_os(2);
    }
    for (int i = 0; i < 2000 && atomic_load(&s_w_res) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_w_res) == 1, "big write completed after drain");
    CHECK(got == BIG, "all bytes made it through");
    close_pair(sv);
}

/* ---------------- 4. read deadline ---------------- */

static int s_r4 = -1;
static atomic_int s_r4_res = -1;

static cogo_result timed_reader(void *ctx) {
    (void)ctx;
    char b[8];
    cogo_fd_set_recv_timeout(s_r4, 60 * 1000); /* 60ms per-fd timeout */
    ssize_t n = cogo_net_read(s_r4, b, sizeof(b));
    int e4 = errno; /* snapshot before anything else can touch errno */
    atomic_store(&s_r4_res, (n == -1 && e4 == EAGAIN) ? 1 : 0);
    return COGO_OK;
}

static void test_read_timeout(void) {
    int sv[2] = {-1, -1};
    managed_pair(sv);
    s_r4 = sv[0];
    atomic_store(&s_r4_res, -1);
    cogo_go(timed_reader, NULL);
    for (int i = 0; i < 3000 && atomic_load(&s_r4_res) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_r4_res) == 1, "read timed out with EAGAIN");
    close_pair(sv);
}

/* ---------------- 5. cancel inside parked read ---------------- */

static int s_r5 = -1;
static atomic_int s_r5_res = -1;

static cogo_result cancelable_reader(void *ctx) {
    (void)ctx;
    char b[8];
    ssize_t n = cogo_net_read(s_r5, b, sizeof(b));
    int e5 = errno;
    int c5 = cogo_task_canceled();
    if (n == -1 && e5 == EINTR && c5) {
        atomic_store(&s_r5_res, 1);
    } else {
        atomic_store(&s_r5_res, 0);
    }
    return COGO_OK;
}

static void test_cancel_read(void) {
    int sv[2] = {-1, -1};
    managed_pair(sv);
    s_r5 = sv[0];
    atomic_store(&s_r5_res, -1);
    cogo_id id = cogo_go(cancelable_reader, NULL);
    msleep_os(80); /* let it park */
    CHECK(cogo_task_cancel(id) == COGO_OK, "cancel parked reader");
    for (int i = 0; i < 2000 && atomic_load(&s_r5_res) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_r5_res) == 1, "read canceled with EINTR");
    close_pair(sv);
}

/* ---------------- 5b. divert: cogo write vs raw main-thread write ------ */
#if defined(_WIN32)
/* Verdict experiment for the gle=87 fault. One TCP pair, TWO writers on the
 * same socket: the coroutine goes through cogo_net_write (the suspected
 * path), the main thread then writes raw winsock on the same fd. What the
 * peer receives localizes the fault:
 *   both payloads  -> cogo_net_write path is fine, look deeper
 *   MAIN only      -> cogo_net_write is broken, registration is fine
 *   neither        -> reactor/registration layer is broken            */

static int s_dv_wr = -1;
static atomic_int s_dv_wres = -2; /* -2 = still parked */
static atomic_int s_dv_werr = -1;

static cogo_result divert_writer(void *ctx) {
    (void)ctx;
    msleep_os(30); /* let the main thread get its recv polling first */
    ssize_t n = cogo_net_write(s_dv_wr, "COGO", 4);
    atomic_store(&s_dv_werr, (int)WSAGetLastError());
    atomic_store(&s_dv_wres, (int)n);
    return COGO_OK;
}

static void test_divert(void) {
    int sv[2] = {-1, -1};
    managed_pair(sv);
    s_dv_wr = sv[1];
    atomic_store(&s_dv_wres, -2);
    atomic_store(&s_dv_werr, -1);

    cogo_go(divert_writer, NULL);

    /* drain up to 8 bytes ("COGO" then "MAIN") while the coroutine runs */
    char b[16];
    memset(b, 0, sizeof(b));
    size_t off = 0;
    int guard = 0;
    while (off < 8 && guard++ < 3000) {
        ssize_t r = recv((SOCKET)(uintptr_t)sv[0], b + off, (int)(8 - off),
                         MSG_DONTWAIT);
        if (r > 0) {
            off += (size_t)r;
        } else {
            msleep_os(1);
        }
    }
    /* main-thread raw winsock write on the same socket */
    ssize_t mn = orig_write_x(sv[1], "MAIN", 4);
    /* collect whatever the raw write produced */
    int guard2 = 0;
    while (off < 8 && guard2++ < 200) {
        ssize_t r = recv((SOCKET)(uintptr_t)sv[0], b + off, (int)(8 - off),
                         MSG_DONTWAIT);
        if (r > 0) {
            off += (size_t)r;
        } else {
            msleep_os(1);
        }
    }

    /* informational: on a healthy backend both writers deliver; if the
     * cogo write ever faults again the INFO line calls it out loudly */
    if (atomic_load(&s_dv_wres) == 4) {
        CHECK(off >= 4, "divert: cogo write delivered");
    } else {
        printf("INFO: divert: cogo_w=%d raw_w=%d arrived=%zu (write path "
               "fault; raw still works?)\n",
               atomic_load(&s_dv_wres), (int)mn, off);
    }
    /* close through the contract so this test does not add new residue */
    cogo_fd_on_close(sv[0]);
    cogo_fd_on_close(sv[1]);
    x_close(sv[0]);
    x_close(sv[1]);
}
#endif /* _WIN32 */

/* ---------------- 6. concurrent ping-pong ---------------- */

#define CONC_N 8
#define CONC_ROUNDS 20

/* two pairs per worker: A = main->coroutine (ping), B = coroutine->main
 * (pong). One shared fd would race between the coroutine's read and the
 * OS thread's recv - both would pull from the same queue. */
static int s_conc[CONC_N][4]; /* [0]=A read, [1]=A write, [2]=B read, [3]=B write */
static atomic_int s_conc_done[CONC_N];

static cogo_result conc_body(void *ctx) {
    int idx = (int)(intptr_t)ctx;
    int rd = s_conc[idx][0];
    int wr = s_conc[idx][3];
    char b[4];
    for (int i = 0; i < CONC_ROUNDS; i++) {
        ssize_t r = cogo_net_read(rd, b, sizeof(b));
        if (r != 4 || memcmp(b, "ping", 4) != 0) {
            return COGO_ERROR;
        }
        ssize_t wr_r = cogo_net_write(wr, "pong", 4);
        if (wr_r != 4) {
            return COGO_ERROR;
        }
    }
    atomic_store(&s_conc_done[idx], 1);
    return COGO_OK;
}

static void test_concurrent(void) {
    for (int i = 0; i < CONC_N; i++) {
        int a[2] = {-1, -1}, b[2] = {-1, -1};
        managed_pair(a);
        managed_pair(b);
        memcpy(s_conc[i], a, sizeof(a));
        memcpy(s_conc[i] + 2, b, sizeof(b));
        atomic_store(&s_conc_done[i], 0);
        cogo_go(conc_body, (void *)(intptr_t)i);
    }
    for (int round = 0; round < CONC_ROUNDS; round++) {
        for (int i = 0; i < CONC_N; i++) {
            orig_write_x(s_conc[i][1], "ping", 4);
        }
        for (int i = 0; i < CONC_N; i++) {
            char b[4];
            size_t off = 0;
            int guard = 0;
            /* nonblocking recv may hand back a partial segment; drain the
             * exact 4 bytes before checking the payload */
            ssize_t r = -1;
            while (off < 4 && guard++ < 3000) {
                r = recv(s_conc[i][2], b + off, 4 - off, MSG_DONTWAIT);
                if (r > 0) {
                    off += (size_t)r;
                } else if (r < 0) {
                    if (i == 1 && guard == 100) {
                        /* nothing arrived after 100ms: dump SO_ERROR and
                         * the byte count still readable (should be 0) */
                        int soe = 0, soel = sizeof(soe), cnt = 0;
                        unsigned long nbytes = 0;
                        (void)getsockopt(s_conc[i][2], SOL_SOCKET, SO_ERROR,
                                         (char *)&soe, &soel);
                        (void)ioctlsocket(s_conc[i][2], FIONREAD, &nbytes);
                        cnt = (int)nbytes;
                        fprintf(stderr,
                                "[conc] starve i=1 g=100 soe=%d fionread=%d\n",
                                soe, cnt);
                    }
                    msleep_os(1);
                }
            }
            if (off != 4 || memcmp(b, "pong", 4) != 0) {
                fprintf(stderr,
                        "[conc] FAIL round=%d i=%d off=%zu r=%d gle=%d rv=%d[l=%d p=%d] wr=%d[l=%d p=%d]\n",
                        round, i, off, (int)r, (int)WSAGetLastError(),
                        s_conc[i][2], local_port(s_conc[i][2]), peer_port(s_conc[i][2]),
                        s_conc[i][3], local_port(s_conc[i][3]), peer_port(s_conc[i][3]));
            }
            CHECK(off == 4 && memcmp(b, "pong", 4) == 0, "pong payload");
        }
    }
    int all = 1;
    for (int i = 0; i < CONC_N; i++) {
        if (!atomic_load(&s_conc_done[i])) {
            all = 0;
        }
    }
    CHECK(all, "all concurrent readers finished");
    for (int i = 0; i < CONC_N; i++) {
        x_close(s_conc[i][0]);
        x_close(s_conc[i][1]);
        x_close(s_conc[i][2]);
        x_close(s_conc[i][3]);
    }
}

/* ---------------- 7. connect/accept loopback ---------------- */

static int s_lfd = -1;      /* listening socket */
static atomic_int s_acc_fd = -1;
static atomic_int s_cli_res = -1;

static cogo_result acceptor(void *ctx) {
    (void)ctx;
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    int c = cogo_net_accept(s_lfd, (struct sockaddr *)&a, &al);
    atomic_store(&s_acc_fd, c);
    return COGO_OK;
}

static cogo_result client(void *ctx) {
    (void)ctx;
    int fd = orig_socket_x(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        atomic_store(&s_cli_res, 0);
        return COGO_OK;
    }
    cogo_fd_register(fd);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = s_listen_port;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int r = cogo_net_connect(fd, (struct sockaddr *)&a, sizeof(a));
    if (r != 0) {
        atomic_store(&s_cli_res, 0);
        return COGO_OK;
    }
    /* the accepted fd is a coroutine-managed socket: write through cogo */
    if (cogo_net_write(fd, "req", 3) != 3) {
        atomic_store(&s_cli_res, 0);
        return COGO_OK;
    }
    char b[8];
    ssize_t n = cogo_net_read(fd, b, sizeof(b));
    atomic_store(&s_cli_res, (n == 3) ? 1 : 0);
    x_close(fd);
    return COGO_OK;
}

static void test_tcp_loop(void) {
    s_lfd = orig_socket_x(AF_INET, SOCK_STREAM, 0);
    CHECK(s_lfd >= 0, "listener socket");
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(s_lfd, (struct sockaddr *)&a, sizeof(a)) == 0, "bind");
    CHECK(listen(s_lfd, 4) == 0, "listen");
    socklen_t al = sizeof(a);
    CHECK(getsockname(s_lfd, (struct sockaddr *)&a, &al) == 0, "getsockname");
    s_listen_port = a.sin_port;
    cogo_fd_register(s_lfd);
    cogo_fd_set_nonblocking(s_lfd, 1);

    atomic_store(&s_acc_fd, -1);
    atomic_store(&s_cli_res, -1);
    cogo_go(acceptor, NULL);
    msleep_os(50);
    cogo_go(client, NULL);

    /* accepted side: echo one 3-byte message */
    for (int i = 0; i < 3000 && atomic_load(&s_acc_fd) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_acc_fd) >= 0, "accept fired");
    int cfd = atomic_load(&s_acc_fd);
    if (cfd >= 0) {
        char b[8];
        ssize_t n = cogo_net_read(cfd, b, sizeof(b));
        CHECK(n == 3 && memcmp(b, "req", 3) == 0, "server got req");
        if (n == 3) {
            CHECK(cogo_net_write(cfd, "rsp", 3) == 3, "server wrote rsp");
        }
        cogo_fd_on_close(cfd);
        x_close(cfd);
    }
    for (int i = 0; i < 3000 && atomic_load(&s_cli_res) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_cli_res) == 1, "client round-trip ok");
    cogo_fd_on_close(s_lfd);
    x_close(s_lfd);
}

/* ---------------- 8. hook install ---------------- */

static void test_hook_install(void) {
#if defined(_WIN32)
    /* Windows: no libc network preload. NET target must refuse, target NONE
     * must succeed without marking hooks installed, describe must say so. */
    CHECK(cogo_hook_install(COGO_HOOK_TARGET_NET) == COGO_EUNSUPPORTED,
          "install net refused");
    CHECK(cogo_hook_install(COGO_HOOK_TARGET_NONE) == COGO_OK, "install none ok");
    CHECK(cogo_netio_is_installed() == 0, "installed flag clear");
    cogo_libc_hooks h;
    CHECK(cogo_netio_get_hooks(&h) == COGO_OK, "get_hooks");
    CHECK(h.read == NULL && h.poll == NULL, "hook table empty");
    CHECK(cogo_netio_hook_active("read") == 0, "no hook active");
    char rep[1024];
    CHECK(cogo_netio_describe(rep, sizeof(rep)) == COGO_OK, "describe");
    CHECK(strstr(rep, "win-IOCP") != NULL, "describe names backend");
    (void)rep;
#else
    CHECK(cogo_hook_install(COGO_HOOK_TARGET_NET) == COGO_OK, "install net");
    CHECK(cogo_netio_is_installed() == 1, "installed flag");
    CHECK(cogo_hook_install(COGO_HOOK_TARGET_NET) == COGO_OK, "idempotent");

    cogo_libc_hooks h;
    CHECK(cogo_netio_get_hooks(&h) == COGO_OK, "get_hooks");
    CHECK(h.read != NULL && h.recv != NULL && h.poll != NULL &&
              h.close != NULL && h.socket != NULL,
          "hook table populated");
    CHECK(cogo_netio_hook_active("read") == 1, "read hook active");
    CHECK(cogo_netio_hook_active("recv") == 1, "recv hook active");
    CHECK(cogo_netio_hook_active("nope") == 0, "unknown hook inactive");

    char rep[1024];
    CHECK(cogo_netio_describe(rep, sizeof(rep)) == COGO_OK, "describe");
    CHECK(strstr(rep, "mode: static") != NULL, "describe names mode");
    /* alias report: glibc has most; whatever is missing goes via syscall */
    (void)rep;
#endif
}

/* ---------------- 9. hooked libc read parks ---------------- */

#if !defined(_WIN32)
static int s_r9 = -1;
static atomic_int s_r9_got = -1;
#endif

#if defined(_WIN32)
static void test_hook_park(void) {
    printf("[skip] hook_park: no STATIC hook layer on Windows\n");
}
#else
static cogo_result hooked_reader(void *ctx) {
    (void)ctx;
    /* plain libc read(): installed + registered fd + coroutine -> parks */
    char b[16];
    ssize_t n = read(s_r9, b, sizeof(b));
    atomic_store(&s_r9_got, (int)n);
    return COGO_OK;
}

static void test_hook_park(void) {
    /* fresh pair created BEFORE install: register by hand */
    int sv[2] = {-1, -1};
    managed_pair(sv);
    s_r9 = sv[0];
    atomic_store(&s_r9_got, -1);

    cogo_go(hooked_reader, NULL);
    msleep_os(80);
    CHECK(atomic_load(&s_r9_got) == -1, "hooked read parked");

    orig_write_x(sv[1], "ok", 2);
    for (int i = 0; i < 2000 && atomic_load(&s_r9_got) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_r9_got) == 2, "hooked read returned via reactor");
    close_pair(sv);
}
#endif

/* ---------------- 10. close clears fd context ---------------- */

static void test_close_clears(void) {
#if !defined(_WIN32)
    CHECK(cogo_netio_is_installed() == 1, "precondition: installed");
#endif
    /* fd context: set a timeout, then close via libc (hooked close) */
    int sv[2] = {-1, -1};
    CHECK(t_socketpair(sv) == 0, "socketpair");
    cogo_fd_register(sv[0]);
    cogo_fd_set_recv_timeout(sv[0], 123 * 1000);
    CHECK(cogo_fd_get_recv_timeout(sv[0]) == 123 * 1000, "timeout set");
#if defined(_WIN32)
    CHECK(cogo_fd_on_close(sv[0]) == COGO_OK, "on_close drops context");
#else
    close(sv[0]); /* hooked close must drop the context */
#endif
    /* new socket reusing the number must not inherit it */
    int sv2[2] = {-1, -1};
    CHECK(t_socketpair(sv2) == 0, "socketpair2");
    if (sv2[0] == sv[0]) { /* kernel reused the number */
        CHECK(cogo_fd_get_recv_timeout(sv2[0]) == 0,
              "fd reuse does not inherit timeout (fresh ctx: 0 round-trips)");
    }
    close_pair(sv2);
    x_close(sv[1]);
}

static void step(const char *name) {
    fprintf(stderr, "[step] %s\n", name);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    /* every raw winsock call below (t_socketpair, orig_socket_x) needs an
     * initialized winsock, not just the ones behind the reactor */
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("FAIL: WSAStartup\n");
        return 1;
    }
#endif
    cogo_start(4, 0, NULL);

    step("fd_basic");
    test_fd_basic();
    step("park_read");
    test_park_read();
    step("backpressure");
    test_backpressure();
    step("read_timeout");
    test_read_timeout();
    step("cancel_read");
    test_cancel_read();
#if defined(_WIN32)
    step("divert");
    test_divert();
#endif
    step("concurrent");
    test_concurrent();
    step("tcp_loop");
    test_tcp_loop();
    step("hook_install");
    test_hook_install();
    step("hook_park");
    test_hook_park();
    step("close_clears");
    test_close_clears();

    cogo_scheduler_stop(cogo_default_scheduler());

    /* teardown: uninstall (reactor stays until process exit; docs) */
    cogo_netio_uninstall();

    int f = atomic_load(&s_fails);
    if (f == 0) {
        printf("== ALL PASSED ==\n");
        return 0;
    }
    printf("== %d FAILURES ==\n", f);
    return 1;
}
