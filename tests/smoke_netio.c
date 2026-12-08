#define _GNU_SOURCE /* syscall() */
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
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include <unistd.h>

#include "cogo/cogo.h"
#include "cogo/netio.h"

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
    return (ssize_t)syscall(SYS_write, fd, b, n);
}
static int orig_socket_x(int dom, int type, int proto) {
    return (int)syscall(SYS_socket, dom, type, proto);
}
static in_port_t s_listen_port; /* network order */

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
        close(sv[0]);
    }
    if (sv[1] >= 0) {
        close(sv[1]);
    }
    sv[0] = sv[1] = -1;
}

/* make a socketpair with both ends registered + nonblocking; stale
 * per-fd state from a previous test reusing the number is wiped */
static void managed_pair(int sv[2]) {
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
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
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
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
    CHECK(cogo_fd_get_recv_timeout(sv[0]) == COGO_NO_DEADLINE, "to cleared");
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
    fprintf(stderr, "[writer] start\n");
    ssize_t n = cogo_net_write_full(s_w, buf, sizeof(buf));
    fprintf(stderr, "[writer] done n=%zd errno=%d\n", n, errno);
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
    fprintf(stderr, "[sink] got=%zu polls=%d writer_res=%d\n", got, polls,
            atomic_load(&s_w_res));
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
    fprintf(stderr, "[reader4] n=%zd errno=%d\n", n, e4);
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
    fprintf(stderr, "[reader5] n=%zd errno=%d canceled=%d\n", n, e5, c5);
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
        if (cogo_net_write(wr, "pong", 4) != 4) {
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
            int guard = 0;
            ssize_t r;
            do {
                r = recv(s_conc[i][2], b, 4, MSG_DONTWAIT);
                if (r < 0) {
                    msleep_os(1);
                }
            } while (r < 0 && guard++ < 3000);
            CHECK(r == 4 && memcmp(b, "pong", 4) == 0, "pong payload");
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
        close(s_conc[i][0]);
        close(s_conc[i][1]);
        close(s_conc[i][2]);
        close(s_conc[i][3]);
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
    close(fd);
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
        close(cfd);
    }
    for (int i = 0; i < 3000 && atomic_load(&s_cli_res) == -1; i++) {
        msleep_os(1);
    }
    CHECK(atomic_load(&s_cli_res) == 1, "client round-trip ok");
    cogo_fd_on_close(s_lfd);
    close(s_lfd);
}

/* ---------------- 8. hook install ---------------- */

static void test_hook_install(void) {
    CHECK(cogo_netio_install(COGO_HOOK_STATIC) == COGO_OK, "install static");
    CHECK(cogo_netio_is_installed() == 1, "installed flag");
    CHECK(cogo_netio_install(COGO_HOOK_STATIC) == COGO_OK, "idempotent");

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
}

/* ---------------- 9. hooked libc read parks ---------------- */

static int s_r9 = -1;
static atomic_int s_r9_got = -1;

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

/* ---------------- 10. close clears fd context ---------------- */

static void test_close_clears(void) {
    CHECK(cogo_netio_is_installed() == 1, "precondition: installed");
    /* fd context: set a timeout, then close via libc (hooked close) */
    int sv[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    cogo_fd_register(sv[0]);
    cogo_fd_set_recv_timeout(sv[0], 123 * 1000);
    CHECK(cogo_fd_get_recv_timeout(sv[0]) == 123 * 1000, "timeout set");
    close(sv[0]); /* hooked close must drop the context */
    /* new socket reusing the number must not inherit it */
    int sv2[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0, "socketpair2");
    if (sv2[0] == sv[0]) { /* kernel reused the number */
        CHECK(cogo_fd_get_recv_timeout(sv2[0]) == COGO_NO_DEADLINE,
              "fd reuse does not inherit timeout");
    }
    close_pair(sv2);
    close(sv[1]);
}

static void step(const char *name) {
    fprintf(stderr, "[step] %s\n", name);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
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
