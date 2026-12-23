/*
 * cogo/netio_win.c - Windows IOCP backend for the cogo netio layer
 *
 * Same public surface as netio.c (netio.h), different completion model.
 * POSIX netio.c is a READINESS reactor (epoll arms interest, the next
 * raw syscall reports truth); Windows has no readiness primitive that
 * survives hooking, so this file is a COMPLETION reactor:
 *
 *   fd_wait(READ)  = pre-post a 1-byte MSG_PEEK WSARecv, suspend;
 *                    the completion packet IS the readiness event.
 *   fd_wait(WRITE) = pre-post a zero-byte WSASend; it completes exactly
 *                    when the send buffer can queue (asio's trick).
 *   listen sockets = WSAEventSelect(FD_ACCEPT) into one shared event,
 *                    polled by the reactor between completion packets
 *                    (AcceptEx pre-posting is a later milestone).
 *
 * Design notes that matter:
 *   - The per-op struct is owned by fd_wait, NOT by the reactor: the
 *     reactor only marks op->done and wakes the waiter, fd_wait frees.
 *     A timed-out wait cancels its op with CancelIoEx(ov) precisely, so
 *     a stale packet can never wake the NEXT waiter on the fd: aborted
 *     packets are absorbed silently by the reactor.
 *   - Overlapped ops that complete synchronously still enqueue a packet
 *     (no FILE_SKIP_COMPLETION_PORT_ON_SUCCESS), so one drain path.
 *   - SOCKET handles are ints-in-practice (per-process small handles);
 *     fd_ok() rejects anything above COGO_NETIO_FD_MAX with EINVAL
 *     rather than guessing at a map.
 *   - The libc network hook layer does not exist here: Windows has no
 *     LD_PRELOAD. cogo_hook_install(COGO_HOOK_TARGET_NET) returns
 *     EUNSUPPORTED; COGO_HOOK_TARGET_FILE installs the IOCP file IAT hook;
 *     the explicit cogo_net_* API is the way for networking.
 *   - errno is the CRT errno (bridged like netio.c), and wsa2errno
 *     maps WSAEWOULDBLOCK->EAGAIN so rw_generic's retry loop keeps its
 *     POSIX shape unchanged.
 *
 * Lock ordering (same as netio.c): fd_mu -> g_lock. Packet handlers run on
 * the shared IOCP hub reactor or on an fs_iocp inline-polling worker; both
 * enter reactor_complete under s_fdmu, never hold s_fdmu while sleeping.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOGDI
#define NOGDI
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mswsock.h>

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cogo/cogo.h"
#include "cogo/netio.h"
#include "cogo/sync.h"
#include "cogo/timer.h"
#include "internal.h"
#include "fs_iocp_win.h"
#include "win_iocp_internal.h"

/* ---------------------------------------------------------------- */
/* errno across coroutine migration (same trick as netio.c)          */
/* ---------------------------------------------------------------- */

static int *(*volatile cogo_errno_fp)(void);
#if defined(_MSC_VER)
static __declspec(noinline) int *cogo_errno_loc(void);
#else
static int *cogo_errno_loc(void) __attribute__((noinline));
#endif
/* Pin libc's errno TLS slot address once (see netio.c for the rationale:
 * hooking read() and friends needs to preserve errno on syscall failure). */
static int *cogo_errno_loc(void) {
    if (!cogo_errno_fp) {
        cogo_errno_fp = _errno;
    }
    return cogo_errno_fp();
}
#undef errno
#define errno (*cogo_errno_loc())

/* WSAGetLastError -> POSIX errno, so callers see portable errno values. */
static void wsa2errno(void) {
    int e = WSAGetLastError();
    switch (e) {
    case WSAEWOULDBLOCK:    errno = EAGAIN;      break;
    case WSAEINTR:          errno = EINTR;       break;
    case WSAEINPROGRESS:    errno = EINPROGRESS; break;
    case WSAETIMEDOUT:      errno = ETIMEDOUT;   break;
    case WSAECONNRESET:     errno = ECONNRESET;  break;
    case WSAECONNABORTED:   errno = ECONNABORTED;break;
    case WSAECONNREFUSED:   errno = ECONNREFUSED;break;
    case WSAENOTCONN:       errno = ENOTCONN;    break;
    case WSAEISCONN:        errno = EISCONN;     break;
    case WSAEADDRINUSE:     errno = EADDRINUSE;  break;
    case WSAEACCES:         errno = EACCES;      break;
    case WSAEMSGSIZE:       errno = EMSGSIZE;    break;
    case WSAENETDOWN:       errno = ENETDOWN;    break;
    case WSAENETUNREACH:    errno = ENETUNREACH; break;
    case WSAEAFNOSUPPORT:   errno = EAFNOSUPPORT;break;
    case WSAEINVAL:         errno = EINVAL;      break;
    case WSAEMFILE:         errno = EMFILE;      break;
    case WSAENOBUFS:        errno = ENOBUFS;     break;
    case WSAENOPROTOOPT:    errno = ENOPROTOOPT; break;
    case WSAENOTSOCK:       errno = ENOTSOCK;    break;
    case WSAEOPNOTSUPP:     errno = EOPNOTSUPP;  break;
    default:                errno = EIO;         break;
    }
}

/* ---------------------------------------------------------------- */
/* raw originals: winsock directly (no syscall(), no dlsym)          */
/* ---------------------------------------------------------------- */

static ssize_t raw_read(int fd, void *buf, size_t n) {
    int r = recv((SOCKET)(uintptr_t)fd, (char *)buf, (int)n, 0);
    if (r == SOCKET_ERROR) { wsa2errno(); return -1; }
    return (ssize_t)r;
}
static ssize_t raw_write(int fd, const void *buf, size_t n) {
    int r = send((SOCKET)(uintptr_t)fd, (const char *)buf, (int)n, 0);
    if (r == SOCKET_ERROR) { wsa2errno(); return -1; }
    return (ssize_t)r;
}
static ssize_t raw_recvfrom(int fd, void *buf, size_t n, int flags,
                            struct sockaddr *src, socklen_t *slen) {
    int fromlen = slen ? (int)*slen : 0;
    int r = recvfrom((SOCKET)(uintptr_t)fd, (char *)buf, (int)n, flags, src,
                     slen ? &fromlen : NULL);
    if (r == SOCKET_ERROR) { wsa2errno(); return -1; }
    if (slen) { *slen = (socklen_t)fromlen; }
    return (ssize_t)r;
}
static ssize_t raw_sendto(int fd, const void *buf, size_t n, int flags,
                          const struct sockaddr *dst, socklen_t dlen) {
    int r = sendto((SOCKET)(uintptr_t)fd, (const char *)buf, (int)n, flags,
                   dst, (int)dlen);
    if (r == SOCKET_ERROR) { wsa2errno(); return -1; }
    return (ssize_t)r;
}
static ssize_t raw_recvmsg(int fd, struct msghdr *msg, int flags) {
    (void)fd; (void)msg; (void)flags;
    errno = EOPNOTSUPP; /* no msghdr on Winsock; multi-iovec lands later */
    return -1;
}
static ssize_t raw_sendmsg(int fd, struct msghdr *msg, int flags) {
    (void)fd; (void)msg; (void)flags;
    errno = EOPNOTSUPP;
    return -1;
}
static int raw_socket(int dom, int type, int proto) {
    SOCKET s = socket(dom, type, proto);
    if (s == INVALID_SOCKET) { wsa2errno(); return -1; }
    return (int)(intptr_t)s;
}
static int raw_close(int fd) {
    if (closesocket((SOCKET)(uintptr_t)fd) == SOCKET_ERROR) {
        wsa2errno();
        return -1;
    }
    return 0;
}
static int raw_accept(int fd, struct sockaddr *addr, socklen_t *len) {
    int alen = len ? (int)*len : 0;
    SOCKET s = accept((SOCKET)(uintptr_t)fd, addr, len ? &alen : NULL);
    if (s == INVALID_SOCKET) { wsa2errno(); return -1; }
    if (len) { *len = (socklen_t)alen; }
    return (int)(intptr_t)s;
}
static int raw_connect(int fd, const struct sockaddr *addr, socklen_t len) {
    if (connect((SOCKET)(uintptr_t)fd, addr, (int)len) == SOCKET_ERROR) {
        wsa2errno();
        return -1;
    }
    return 0;
}
static int raw_getsockopt(int fd, int lvl, int opt, void *v, socklen_t *l) {
    int vl = (int)*l;
    if (getsockopt((SOCKET)(uintptr_t)fd, lvl, opt, (char *)v, &vl) ==
        SOCKET_ERROR) {
        wsa2errno();
        return -1;
    }
    *l = (socklen_t)vl;
    return 0;
}
static int raw_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    /* Winsock WSAPoll: poll() with POSIX semantics (XP+). */
    int r = WSAPoll(fds, (ULONG)nfds, timeout_ms);
    if (r == SOCKET_ERROR) { wsa2errno(); return -1; }
    return r;
}
static COGO_UNUSED int raw_nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    DWORD ms = (DWORD)(req->tv_sec * 1000 + req->tv_nsec / 1000000);
    Sleep(ms);
    return 0;
}
static COGO_UNUSED int raw_usleep(unsigned int us) {
    Sleep(us / 1000u);
    return 0;
}
static COGO_UNUSED unsigned int raw_sleep(unsigned int sec) {
    Sleep(sec * 1000u);
    return sec; /* Win32 Sleep is not interruptible; nothing to return */
}
static COGO_UNUSED int raw_pipe(int fds[2]) {
    (void)fds;
    errno = EOPNOTSUPP; /* anonymous pipes exist but are not SOCKETs */
    return -1;
}
static COGO_UNUSED int raw_socketpair(int dom, int type, int proto, int sv[2]) {
    /* AF_UNIX socketpair: Win10 1803+ has real AF_UNIX but not paired
     * sockets; make a loopback TCP pair - good for tests and any code
     * that wants a bidirectional byte pipe between two fds. */
    if (sv == NULL) { errno = EINVAL; return -1; }
    int lfd = raw_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (lfd < 0) { return -1; }
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(lfd, 1) != 0) {
        wsa2errno();
        raw_close(lfd);
        return -1;
    }
    int len = sizeof(a);
    if (getsockopt(lfd, SOL_SOCKET, SO_ACCEPTCONN, NULL, NULL) != 0 ||
        getsockname(lfd, (struct sockaddr *)&a, &len) != 0) {
        wsa2errno();
        raw_close(lfd);
        return -1;
    }
    (void)proto;
    int cfd = raw_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (cfd < 0) { raw_close(lfd); return -1; }
    if (connect(cfd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        wsa2errno();
        raw_close(cfd);
        raw_close(lfd);
        return -1;
    }
    int afd = raw_accept(lfd, NULL, NULL);
    raw_close(lfd);
    if (afd < 0) { raw_close(cfd); return -1; }
    sv[0] = cfd;
    sv[1] = afd;
    return 0;
}

/* ---------------------------------------------------------------- */
/* 1. fd table                                                       */
/* ---------------------------------------------------------------- */

#define COGO_NETIO_FD_MAX 4096

typedef struct fd_ctx {
    cogo_us recv_to_us;
    cogo_us send_to_us;
    uint8_t registered;
    uint8_t nonblocking;
    uint8_t listening;    /* SO_ACCEPTCONN cached at arm time */
    uint8_t bound;        /* cogo associated this fd value; STALE after a
                           * raw closesocket() bypass - never trusted by
                           * bind_iocp, which re-associates every arm */
} fd_ctx;

static fd_ctx s_fd[COGO_NETIO_FD_MAX];
static cogo_os_mu s_fdmu = COGO_OS_MU_INIT;
static atomic_int s_installed = 0;
static cogo_os_mu s_install_mu = COGO_OS_MU_INIT;
static int s_hook_mode = COGO_HOOK_NONE;
static int s_hook_target = COGO_HOOK_TARGET_NONE;
static char s_missing[256];

/* SOCKET handle value in range (the fd table is indexed by them). */
static int fd_ok(int fd) {
    return fd >= 0 && fd < COGO_NETIO_FD_MAX;
}

/* Registered in the s_fd table (s_fdmu held internally). */
static int fd_registered(int fd) {
    if (!fd_ok(fd)) {
        return 0;
    }
    cogo_os_mu_lock(&s_fdmu);
    int r = s_fd[fd].registered;
    cogo_os_mu_unlock(&s_fdmu);
    return r;
}

COGO_EXPORT cogo_result cogo_fd_set_nonblocking(int fd, int nonblocking) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    u_long mode = nonblocking ? 1 : 0;
    if (ioctlsocket((SOCKET)(uintptr_t)fd, FIONBIO, &mode) == SOCKET_ERROR) {
        wsa2errno();
        return COGO_ERROR;
    }
    cogo_os_mu_lock(&s_fdmu);
    s_fd[fd].nonblocking = nonblocking ? 1 : 0;
    cogo_os_mu_unlock(&s_fdmu);
    return COGO_OK;
}

COGO_EXPORT int cogo_fd_is_nonblocking(int fd) {
    if (!fd_ok(fd)) {
        return 0;
    }
    cogo_os_mu_lock(&s_fdmu);
    int r = s_fd[fd].nonblocking;
    cogo_os_mu_unlock(&s_fdmu);
    return r;
}

COGO_EXPORT cogo_result cogo_fd_register(int fd) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&s_fdmu);
    s_fd[fd].registered = 1;
    cogo_os_mu_unlock(&s_fdmu);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_fd_unregister(int fd) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&s_fdmu);
    memset(&s_fd[fd], 0, sizeof(s_fd[fd]));
    cogo_os_mu_unlock(&s_fdmu);
    return COGO_OK;
}

/* Stored timeout (0 = none) -> wait primitive convention: NO_DEADLINE. */
static cogo_us fd_timeout_get(const fd_ctx *c, int send) {
    cogo_us v = send ? c->send_to_us : c->recv_to_us;
    return (v == 0) ? COGO_NO_DEADLINE : v;
}

COGO_EXPORT cogo_result cogo_fd_set_recv_timeout(int fd, cogo_us timeout_us) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&s_fdmu);
    s_fd[fd].recv_to_us = timeout_us;
    cogo_os_mu_unlock(&s_fdmu);
    return COGO_OK;
}
COGO_EXPORT cogo_result cogo_fd_set_send_timeout(int fd, cogo_us timeout_us) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&s_fdmu);
    s_fd[fd].send_to_us = timeout_us;
    cogo_os_mu_unlock(&s_fdmu);
    return COGO_OK;
}
COGO_EXPORT cogo_result cogo_fd_set_connect_timeout(int fd, cogo_ms tms) {
    (void)fd; (void)tms;
    return COGO_EUNSUPPORTED;
}
COGO_EXPORT cogo_us cogo_fd_get_recv_timeout(int fd) {
    if (!fd_ok(fd)) {
        return COGO_NO_DEADLINE;
    }
    cogo_os_mu_lock(&s_fdmu);
    cogo_us v = s_fd[fd].recv_to_us; /* round-trip: 0 stays 0 (header doc) */
    cogo_os_mu_unlock(&s_fdmu);
    return v;
}

/* ---------------------------------------------------------------- */
/* 2. reactor: shared process-wide IOCP hub + shared accept event    */
/* ---------------------------------------------------------------- */

/* s_iocp caches the hub port for bind_iocp/describe; the hub thread (shared
 * with the file backend and timer sets) owns the GQCS loop.  s_reactor_on
 * reflects whether the net backend is registered/active. */
static HANDLE s_iocp = NULL;
static atomic_int s_reactor_on = 0;
static WSAEVENT s_accept_evt = WSA_INVALID_EVENT;
static atomic_int s_wsa_started = 0;

/* 3. fd_waiter table: one waiter per fd at a time (netio.h contract). */
typedef struct fd_waiter {
    cogo_suspend_token tok;
    int events;
    int fired;
    int events_out;
    int canceled;
} fd_waiter;

static fd_waiter *s_wait[COGO_NETIO_FD_MAX];

/* Claim the single waiter slot for fd and register one net waiter with the
 * shared IOCP hub (keeps the reactor polling GQCS while a wait is armed).
 * Caller holds s_fdmu. */
static void wait_slot_set_locked(int fd, fd_waiter *w) {
    s_wait[fd] = w;
    cogo_win_iocp_waiter_enter(COGO_WIN_IOCP_WAIT_NET);
}

/* Release fd's waiter slot if set and drop its hub waiter registration.
 * Caller holds s_fdmu; idempotent on an already-cleared slot. */
static void wait_slot_clear_locked(int fd) {
    if (s_wait[fd]) {
        s_wait[fd] = NULL;
        cogo_win_iocp_waiter_exit(COGO_WIN_IOCP_WAIT_NET);
    }
}

/* Deliver one completion for fd (s_fdmu held): wake the waiter, free the
 * slot. Canceled pre-posted ops come back as OPERATIONS_ABORTED packets
 * and reach here as ok=0 -> COGO_EV_ERROR. */
static void waiter_finish_locked(int fd, int fired, int ev, int canceled) {
    fd_waiter *w = s_wait[fd];
    if (!w) {
        return;
    }
    w->fired = fired;
    w->events_out = ev;
    w->canceled = canceled;
    if (fired || canceled) {
        wait_slot_clear_locked(fd);
    }
    cogo_wakeup_now(w->tok);
}

/* per-op state for a pre-posted completion request. Owned by fd_wait;
 * the reactor only marks done and wakes - see file comment. */
typedef enum { OP_PEEK_READ = 1, OP_ZERO_WRITE = 2 } op_kind;

typedef struct wsaop {
    OVERLAPPED ov;
    WSABUF buf;
    char peek[1];
    int fd;
    op_kind kind;
    /* Ownership: an op that fd_wait abandoned (timeout/cancel) is marked
     * canceled and the REACTOR frees it when the packet shows up - every
     * pre-posted op gets exactly one packet (result or OPERATION_ABORTED),
     * so the reactor is the single free point after handoff. Freeing on
     * the fd_wait side races the queued packet: UAF. */
    atomic_int canceled;
} wsaop;

/* Completed op kind -> the COGO_EV_* the waiter asked about; failures
 * always carry COGO_EV_ERROR (the syscall re-run then reports the real
 * errno). */
static int ev_kind_to_cogo(op_kind k, int ok) {
    int ev = ok ? 0 : COGO_EV_ERROR;
    if (k == OP_PEEK_READ) {
        ev |= COGO_EV_READ;
    } else {
        ev |= COGO_EV_WRITE;
    }
    return ev;
}

/* Reactor side of one completion packet: deliver under s_fdmu. */
static void reactor_handle(op_kind k, int ok, int fd) {
    cogo_os_mu_lock(&s_fdmu);
    waiter_finish_locked(fd, 1, ev_kind_to_cogo(k, ok), 0);
    cogo_os_mu_unlock(&s_fdmu);
}

/* Poll the shared FD_ACCEPT event and wake any listening waiter. */
static void reactor_poll_accepts(void) {
    if (s_accept_evt == WSA_INVALID_EVENT ||
        WaitForSingleObject(s_accept_evt, 0) != WAIT_OBJECT_0) {
        return;
    }
    for (int fd = 0; fd < COGO_NETIO_FD_MAX; fd++) {
        cogo_os_mu_lock(&s_fdmu);
        int interested = s_wait[fd] && s_fd[fd].listening;
        cogo_os_mu_unlock(&s_fdmu);
        if (!interested) {
            continue;
        }
        WSANETWORKEVENTS ne;
        memset(&ne, 0, sizeof(ne));
        if (WSAEnumNetworkEvents((SOCKET)(uintptr_t)fd, s_accept_evt, &ne) ==
            SOCKET_ERROR) {
            wsa2errno();
            continue;
        }
        if (ne.lNetworkEvents & FD_ACCEPT) {
            int err = ne.iErrorCode[FD_ACCEPT_BIT];
            reactor_handle(OP_PEEK_READ, err == 0, fd);
        }
    }
}

/* Deliver one completion and settle ownership under s_fdmu. Checking the
 * canceled flag here (not before taking the lock) closes the stale-wake
 * window: fd_wait marks an abandoned op canceled while holding s_fdmu,
 * so a packet arriving after a timeout can never wake a new waiter on the
 * same fd number. */
static void reactor_complete(wsaop *op, int good) {
    int fd = op->fd;
    op_kind kind = op->kind;
    cogo_os_mu_lock(&s_fdmu);
    if (atomic_load(&op->canceled)) {
        /* abandoned by fd_wait (timeout/cancel/close): the packet's only
         * remaining job is proving it safe to free. */
        cogo_os_mu_unlock(&s_fdmu);
        free(op);
        return;
    }
    waiter_finish_locked(fd, 1, ev_kind_to_cogo(kind, good), 0);
    cogo_os_mu_unlock(&s_fdmu);
}

/* Shared-hub packet handler: decode the wsaop and deliver it under s_fdmu.
 * May run on the hub reactor thread or on an fs_iocp inline-polling worker,
 * so it must not assume single-threaded callers; reactor_complete's s_fdmu
 * check is the synchronization point. */
static void net_iocp_packet(ULONG_PTR key, DWORD bytes, LPOVERLAPPED ov,
                            BOOL ok, DWORD err) {
    (void)key;
    (void)bytes;
    if (!ov) {
        return;
    }
    wsaop *op = CONTAINING_RECORD(ov, wsaop, ov);
    int good = ok ? 1 : (err == 0 ? 1 : 0);
    reactor_complete(op, good);
}

/* WSAStartup once per process; 0 ok, -1 on failure. */
static int wsa_start_once(void) {
    if (atomic_load(&s_wsa_started)) {
        return 0;
    }
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d) != 0) {
        return -1;
    }
    atomic_store(&s_wsa_started, 1);
    return 0;
}

/* Ensure WSAStartup ran, the shared IOCP hub is running, the accept event
 * exists and the net handler/poll callback are registered with the hub.  The
 * hub thread is process-wide (shared with fs_iocp_win and timer sets), so
 * there is no per-net thread to roll back; failure leaves s_reactor_on clear
 * and invalidates the cached port/event. Caller holds s_install_mu. */
static cogo_result reactor_start_locked(void) {
    if (atomic_load(&s_reactor_on)) {
        return COGO_OK;
    }
    if (wsa_start_once() != 0) {
        return COGO_ERROR;
    }
    if (cogo_win_iocp_start() != 0) {
        return COGO_ERROR;
    }
    s_iocp = cogo_win_iocp_port();
    if (s_iocp == NULL) {
        return COGO_ERROR;
    }
    if (s_accept_evt == WSA_INVALID_EVENT) {
        s_accept_evt = WSACreateEvent();
        if (s_accept_evt == WSA_INVALID_EVENT) {
            s_iocp = NULL;
            return COGO_ERROR;
        }
    }
    cogo_win_iocp_register_net(net_iocp_packet, reactor_poll_accepts);
    atomic_store(&s_reactor_on, 1);
    return COGO_OK;
}

/* ---------------------------------------------------------------- */
/* 3. fd_wait - the single wait primitive, completion model          */
/* ---------------------------------------------------------------- */

/* (Re)associate the socket with the IOCP - unconditionally, every arm.
 * Never trust a stale .bound flag; the full rationale is inline below. */
static int bind_iocp(int fd) {
    /* Windows reuses small SOCKET handle values aggressively (the fd table
     * is indexed by them). A stale .bound flag cannot be trusted: a raw
     * closesocket() that bypasses cogo_fd_on_close leaves it set while the
     * NEW object at that handle value was never associated - and reads on
     * an unassociated socket lose their completion packets forever (the
     * coroutine parks indefinitely). So we always (re)associate here; the
     * call is a cheap kernel-side list insert and idempotent for an object
     * that is already bound: it then fails with ERROR_ALREADY_EXISTS
     * (documented) or ERROR_INVALID_PARAMETER (measured on ARM64, the
     * original gle=87 fault). Both mean "already associated" = success. */
    HANDLE h = CreateIoCompletionPort((HANDLE)(uintptr_t)(SOCKET)(uintptr_t)fd,
                                      s_iocp, COGO_WIN_IOCP_KEY_NET(fd), 0);
    if (h == NULL) {
        int e = (int)GetLastError();
        if (e != ERROR_ALREADY_EXISTS && e != ERROR_INVALID_PARAMETER) {
            return -1;
        }
    }
    cogo_os_mu_lock(&s_fdmu);
    s_fd[fd].bound = 1;
    cogo_os_mu_unlock(&s_fdmu);
    return 0;
}

/* Submit a pre-posted WSARecv/WSASend/connect/accept op. The wsaop keeps
 * a reference until its completion packet arrives; the reactor is the
 * single free point after handoff (see the wsaop struct comment). */
static int op_submit(wsaop *op, int fd) {
    SOCKET s = (SOCKET)(uintptr_t)fd;
    DWORD bytes = 0;
    DWORD flags = 0;
    int r;
    if (op->kind == OP_PEEK_READ) {
        flags = MSG_PEEK;
        r = WSARecv(s, &op->buf, 1, &bytes, &flags, &op->ov, NULL);
    } else {
        r = WSASend(s, &op->buf, 1, &bytes, 0, &op->ov, NULL);
    }
    if (r == 0) {
        return 0; /* completed synchronously; packet still enqueued */
    }
    int e = WSAGetLastError();
    if (e == WSA_IO_PENDING) {
        return 0;
    }
    return -1; /* failed outright: no packet will come */
}

/* Cancel a parked waiter's pre-posted op: CancelIoEx makes the packet
 * come back as OPERATION_ABORTED (the reactor's single free point). */
static void op_cancel(wsaop *op) {
    CancelIoEx((HANDLE)(uintptr_t)(SOCKET)(uintptr_t)op->fd, &op->ov);
}

/* Is this socket a listener? (drives the WSAEventSelect arm) */
static int fd_is_listening(int fd) {
    SOCKET s = (SOCKET)(uintptr_t)fd;
    BOOL val = FALSE;
    int vlen = sizeof(val);
    if (getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, (char *)&val, &vlen) != 0) {
        return 0;
    }
    return val ? 1 : 0;
}

/* Map cogo event bits <-> WSAPoll bits. COGO_EV_* numerically match *Linux*
 * poll bits (netio.h "Values match POLLIN/..."), but Winsock reuses 0x0001
 * as POLLERR and 0x0004 as POLLNVAL — passing cogo bits straight in makes
 * WSAPoll fail with WSAEINVAL (measured: OS-path fd_wait returned
 * COGO_ERROR on every event). Translate both ways. */
static short ev_to_poll(int events) {
    short p = 0;
    if (events & COGO_EV_READ) {
        p |= POLLRDNORM;
    }
    if (events & COGO_EV_WRITE) {
        p |= POLLWRNORM;
    }
    return p;
}
/* WSAPOLLFD revents -> COGO_EV_*; HUP arrives as readable-EOF. */
static int ev_from_poll(short revents) {
    int ev = 0;
    if (revents & (POLLRDNORM | POLLHUP)) {
        ev |= COGO_EV_READ; /* HUP arrives as readable-EOF */
    }
    if (revents & POLLWRNORM) {
        ev |= COGO_EV_WRITE;
    }
    if (revents & (POLLERR | POLLNVAL)) {
        ev |= COGO_EV_ERROR;
    }
    return ev;
}

/* Map events + zero timeout to a WSAPoll call for OS-thread callers. */
static cogo_result fd_wait_os(int fd, int events, cogo_us deadline_us,
                              int *events_out) {
    WSAPOLLFD p;
    p.fd = fd;
    p.events = ev_to_poll(events);
    p.revents = 0;
    int timeout_ms = -1;
    if (deadline_us != COGO_NO_DEADLINE) {
        cogo_us now = cogo_now_us();
        timeout_ms = (deadline_us > now) ? (int)((deadline_us - now) / 1000)
                                         : 0;
    }
    int r = raw_poll(&p, 1, timeout_ms);
    if (r < 0) {
        return (errno == EINTR) ? COGO_ECANCELED : COGO_ERROR;
    }
    if (r == 0) {
        return COGO_ETIMEDOUT;
    }
    if (events_out) {
        *events_out = ev_from_poll(p.revents);
    }
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_fd_wait(int fd, int events, cogo_us deadline_us,
                                     int *events_out) {
    if (!fd_ok(fd) || events == 0) {
        return COGO_EINVAL;
    }
    if (events_out) {
        *events_out = 0;
    }

    if (!cogo_in_coroutine()) {
        return fd_wait_os(fd, events, deadline_us, events_out);
    }

    cogo_result rr;
    cogo_os_mu_lock(&s_install_mu);
    rr = reactor_start_locked();
    cogo_os_mu_unlock(&s_install_mu);
    if (rr != COGO_OK) {
        cogo_set_last_error("netio: IOCP reactor failed to start");
        return COGO_ERROR;
    }

    fd_waiter w;
    memset(&w, 0, sizeof(w));
    w.tok = cogo_self_token();

    /* Arm: claim the fd's single waiter slot, bind to IOCP, submit op. */
    cogo_os_mu_lock(&s_fdmu);
    if (s_wait[fd]) {
        cogo_os_mu_unlock(&s_fdmu);
        return COGO_EBUSY;
    }
    wait_slot_set_locked(fd, &w);
    s_fd[fd].listening = 0;
    cogo_os_mu_unlock(&s_fdmu);

    wsaop *op = NULL;
    wsaop *op_heap = calloc(1, sizeof(wsaop));
    const char *arm_err = NULL;
    if (op_heap == NULL) {
        arm_err = "op alloc";
    }
    op = op_heap;

    if (bind_iocp(fd) != 0) {
        arm_err = "CreateIoCompletionPort";
    } else if (events & COGO_EV_READ && fd_is_listening(fd)) {
        /* listener: WSAEventSelect(FD_ACCEPT) into the shared event */
        cogo_os_mu_lock(&s_fdmu);
        s_fd[fd].listening = 1;
        cogo_os_mu_unlock(&s_fdmu);
        if (WSAEventSelect((SOCKET)(uintptr_t)fd, s_accept_evt, FD_ACCEPT) ==
            SOCKET_ERROR) {
            cogo_os_mu_lock(&s_fdmu);
            s_fd[fd].listening = 0;
            cogo_os_mu_unlock(&s_fdmu);
            arm_err = "WSAEventSelect";
        }
    } else {
        op->fd = fd;
        op->kind = (events & COGO_EV_READ) ? OP_PEEK_READ : OP_ZERO_WRITE;
        if (op->kind == OP_PEEK_READ) {
            op->buf.buf = op->peek;
            op->buf.len = 1;
        } else {
            op->buf.buf = NULL;
            op->buf.len = 0;
        }
        atomic_store(&op->canceled, 0);
        if (op_submit(op, fd) != 0) {
            arm_err = "WSARecv/WSASend";
        }
    }

    if (arm_err) {
        cogo_os_mu_lock(&s_fdmu);
        wait_slot_clear_locked(fd);
        cogo_os_mu_unlock(&s_fdmu);
        /* nothing was pre-posted or the submit failed outright: no packet
         * will ever arrive for this op, so it is ours to drop */
        free(op);
        return COGO_ERROR;
    }

    /* Park. OK = reactor or cancel woke us; ETIMEDOUT = deadline. */
    cogo_result r = cogo_suspend_until(deadline_us, NULL);

    cogo_os_mu_lock(&s_fdmu);
    int fired = w.fired;
    int ev_out = w.events_out;
    int canceled = w.canceled;
    int was_listening = s_fd[fd].listening;
    s_fd[fd].listening = 0;
    if (!fired) {
        if (!canceled) {
            wait_slot_clear_locked(fd);
        }
        if (!was_listening && op != NULL) {
            /* Mark canceled and cancel while s_fdmu is held: the reactor
             * checks this flag under the same lock before touching s_wait,
             * so this op can never wake a following waiter on this fd. */
            atomic_store(&op->canceled, 1);
            op_cancel(op);
        }
    }
    cogo_os_mu_unlock(&s_fdmu);

    /* Disarm. */
    if (was_listening) {
        WSAEventSelect((SOCKET)(uintptr_t)fd, NULL, 0);
        free(op);                  /* listener arm never submitted op */
    } else if (op != NULL && fired) {
        /* The reactor consumed our packet to wake us: the op has no
         * in-flight IO and the reactor will never touch it again. */
        free(op);
    }

    if (canceled || cogo_task_canceled()) {
        if (events_out) {
            *events_out = 0;
        }
        return COGO_ECANCELED;
    }
    if (fired) {
        if (events_out) {
            *events_out = ev_out;
        }
        return COGO_OK;
    }
    return r; /* COGO_ETIMEDOUT */
}

COGO_EXPORT cogo_result cogo_fd_wait_for(int fd, int events, cogo_us dur_us,
                                         int *events_out) {
    cogo_us dl = (dur_us == COGO_NO_DEADLINE) ? COGO_NO_DEADLINE
                                              : cogo_deadline_add_us(cogo_now_us(), dur_us);
    return cogo_fd_wait(fd, events, dl, events_out);
}

COGO_EXPORT cogo_result cogo_fd_wait_readable(int fd, cogo_us deadline_us) {
    /* Do NOT read SO_ERROR here: it clears the pending socket error so
     * the caller's next syscall would lose the real reason. */
    return cogo_fd_wait(fd, COGO_EV_READ | COGO_EV_ERROR | COGO_EV_HUP,
                        deadline_us, NULL);
}

COGO_EXPORT cogo_result cogo_fd_wait_writable(int fd, cogo_us deadline_us) {
    return cogo_fd_wait(fd, COGO_EV_WRITE | COGO_EV_ERROR | COGO_EV_HUP,
                        deadline_us, NULL);
}

/* [ANY] Callback watches are not implemented on the Windows backend yet.
 * Declared in netio.h for API parity; the Linux/epoll backend implements
 * them (used by the io_uring experiment's cold-fallback path). */
COGO_EXPORT cogo_result cogo_fd_watch_add(int fd, int events,
                                          cogo_fd_watch_fn cb, void *ctx) {
    (void)fd;
    (void)events;
    (void)cb;
    (void)ctx;
    return COGO_EUNSUPPORTED;
}

COGO_EXPORT cogo_result cogo_fd_watch_del(int fd) {
    (void)fd;
    return COGO_EUNSUPPORTED;
}

/* ---------------------------------------------------------------- */
/* 4. explicit socket API (same shape as netio.c)                    */
/* ---------------------------------------------------------------- */

/* Relative per-call timeout or the fd's stored per-fd timeout -> an
 * ABSOLUTE deadline for fd_wait (table stores a duration). */
static cogo_us wait_deadline_for_fd(int fd, int send, cogo_us per_call) {
    if (per_call != COGO_NO_DEADLINE) {
        return cogo_deadline_add_us(cogo_now_us(), per_call);
    }
    if (!fd_ok(fd)) {
        return COGO_NO_DEADLINE;   /* fd_wait reports COGO_EINVAL */
    }
    cogo_os_mu_lock(&s_fdmu);
    cogo_us to = fd_timeout_get(&s_fd[fd], send);
    cogo_os_mu_unlock(&s_fdmu);
    return (to == COGO_NO_DEADLINE) ? COGO_NO_DEADLINE
                                    : cogo_deadline_add_us(cogo_now_us(), to);
}

/* The one loop behind net_read/write/recv/send/sendto/recvfrom (raw
 * data plane + WSAPoll waits on EAGAIN; EINTR -> canceled?(-1):retry;
 * ERR/HUP re-run for the real errno). Same contract as netio.c. */
static ssize_t rw_generic(int fd, void *buf, size_t n, int flags,
                          struct sockaddr *addr, socklen_t *alen, int send,
                          int datagram) {
    (void)datagram;
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    int is_recv = !send;
    for (;;) {
        ssize_t r = is_recv ? ((flags || addr || alen)
                                   ? raw_recvfrom(fd, buf, n, flags, addr,
                                                  alen)
                                   : raw_read(fd, buf, n))
                            : (flags || addr ? raw_sendto(fd, buf, n, flags,
                                                          addr,
                                                          alen ? *alen : 0)
                                             : raw_write(fd, buf, n));
        if (r >= 0) {
            return r;
        }
        if (errno == EINTR) {
            if (cogo_task_canceled()) {
                errno = EINTR;
                return -1;
            }
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return -1;
        }
        cogo_us dl = wait_deadline_for_fd(fd, send, COGO_NO_DEADLINE);
        int ev = 0;
        int interest = is_recv ? (COGO_EV_READ | COGO_EV_ERROR | COGO_EV_HUP)
                               : (COGO_EV_WRITE | COGO_EV_ERROR | COGO_EV_HUP);
        cogo_result wr = cogo_fd_wait(fd, interest, dl, &ev);

        if (wr == COGO_ETIMEDOUT) {
            errno = EAGAIN;
            return -1;
        }
        if (wr == COGO_ECANCELED) {
            errno = EINTR;
            return -1;
        }
        if (wr != COGO_OK) {
            errno = EIO;
            return -1;
        }
    }
}

COGO_EXPORT ssize_t cogo_net_read(int fd, void *buf, size_t n) {
    return rw_generic(fd, buf, n, 0, NULL, NULL, 0, 0);
}
COGO_EXPORT ssize_t cogo_net_write(int fd, const void *buf, size_t n) {
    return rw_generic(fd, (void *)buf, n, 0, NULL, NULL, 1, 0);
}
COGO_EXPORT ssize_t cogo_net_recv(int fd, void *buf, size_t n, int flags) {
    return rw_generic(fd, buf, n, flags, NULL, NULL, 0, 1);
}
COGO_EXPORT ssize_t cogo_net_send(int fd, const void *buf, size_t n, int flags) {
    return rw_generic(fd, (void *)buf, n, flags, NULL, NULL, 1, 1);
}
COGO_EXPORT ssize_t cogo_net_recvfrom(int fd, void *buf, size_t n, int flags,
                                      struct sockaddr *src,
                                      socklen_t *src_len) {
    return rw_generic(fd, buf, n, flags, src, src_len, 0, 1);
}
COGO_EXPORT ssize_t cogo_net_sendto(int fd, const void *buf, size_t n,
                                    int flags, const struct sockaddr *dst,
                                    socklen_t dst_len) {
    socklen_t dl = dst_len;
    return rw_generic(fd, (void *)buf, n, flags, (struct sockaddr *)dst, &dl,
                      1, 1);
}
COGO_EXPORT ssize_t cogo_net_recvmsg(int fd, struct msghdr *msg, int flags) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    return raw_recvmsg(fd, msg, flags);
}
COGO_EXPORT ssize_t cogo_net_sendmsg(int fd, const struct msghdr *msg,
                                     int flags) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    return raw_sendmsg(fd, (struct msghdr *)(uintptr_t)msg, flags);
}

COGO_EXPORT int cogo_net_accept(int fd, struct sockaddr *addr,
                                socklen_t *len) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        int cfd = raw_accept(fd, addr, len);
        if (cfd >= 0) {
            if (fd_ok(cfd)) {
                cogo_fd_register(cfd);
                cogo_fd_set_nonblocking(cfd, 1);
            }
            return cfd;
        }
        if (errno == EINTR) {
            if (cogo_task_canceled()) {
                return -1;
            }
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return -1;
        }
        cogo_us dl = wait_deadline_for_fd(fd, 0, COGO_NO_DEADLINE);
        cogo_result wr = cogo_fd_wait_readable(fd, dl);
        if (wr == COGO_ETIMEDOUT) {
            errno = EAGAIN;
            return -1;
        }
        if (wr != COGO_OK) {
            return -1;
        }
    }
}

COGO_EXPORT int cogo_net_connect(int fd, const struct sockaddr *addr,
                                 socklen_t len) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    int nb = cogo_fd_is_nonblocking(fd);
    if (!nb && cogo_fd_set_nonblocking(fd, 1) != COGO_OK) {
        return -1;
    }
    int r = raw_connect(fd, addr, len);
    if (r == 0) {
        return 0;
    }
    if (errno != EINPROGRESS && errno != EAGAIN && errno != EWOULDBLOCK) {
        return -1;
    }
    cogo_us dl = wait_deadline_for_fd(fd, 1, COGO_NO_DEADLINE);
    int ev = 0;
    cogo_result wr =
        cogo_fd_wait(fd, COGO_EV_WRITE | COGO_EV_ERROR | COGO_EV_HUP, dl, &ev);
    if (wr != COGO_OK) {
        if (wr == COGO_ETIMEDOUT) {
            errno = ETIMEDOUT;
        } else {
            errno = EINTR;
        }
        return -1;
    }
    int soerr = 0;
    socklen_t sl = sizeof(soerr);
    (void)raw_getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr) {
        /* winsock SO_ERROR is already a winsock code: map to errno */
        WSASetLastError(soerr);
        wsa2errno();
        return -1;
    }
    return 0;
}

/* cogo_net_poll public contract: fds[].events and revents use the cogo
 * EV_* bits (= Linux poll numbers). Winsock WSAPoll uses its own numbers
 * (0x0001 is POLLERR there), so translate in place around every call and
 * restore the COGO_EV_* events afterwards. */
static int win_poll_cogo(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (nfds == 0) {
        /* poll(NULL, 0, t) is legal POSIX (sleep t ms, return 0); WSAPoll
         * rejects it with WSAEINVAL */
        if (timeout_ms > 0) {
            Sleep((DWORD)timeout_ms);
        }
        return 0;
    }
    for (nfds_t i = 0; i < nfds; i++) {
        if ((intptr_t)fds[i].fd < 0) {
            fds[i].revents = 0;
            continue;
        }
        fds[i].events = ev_to_poll(fds[i].events);
        fds[i].revents = 0;
    }
    int r = raw_poll(fds, nfds, timeout_ms);
    for (nfds_t i = 0; i < nfds; i++) {
        if ((intptr_t)fds[i].fd < 0) {
            continue;
        }
        int orig = 0;
        if (fds[i].events & POLLRDNORM) {
            orig |= COGO_EV_READ;
        }
        if (fds[i].events & POLLWRNORM) {
            orig |= COGO_EV_WRITE;
        }
        fds[i].events = (short)orig;
        fds[i].revents = (short)ev_from_poll(fds[i].revents);
    }
    return r;
}

COGO_EXPORT int cogo_net_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (!cogo_in_coroutine()) {
        return win_poll_cogo(fds, nfds, timeout_ms);
    }
    /* same first-ready loop as netio.c, WSAPoll fast path */
    int any = 0;
    for (nfds_t i = 0; i < nfds; i++) {
        if (fds[i].fd >= 0 && fds[i].events != 0) {
            any = 1;
            break;
        }
    }
    if (!any) {
        /* WSAPoll-compatible poll semantics: sleep for the timeout even
         * with no positive fd (the coroutine must yield, not busy-return). */
        if (timeout_ms == 0) {
            return 0;
        }
        if (timeout_ms < 0) {
            cogo_suspend_for(COGO_NO_DEADLINE, NULL);
            return 0;
        }
        cogo_result sr = cogo_sleep_ms(timeout_ms);
        if (sr == COGO_ECANCELED) {
            errno = EINTR;
            return -1;
        }
        return 0;
    }
    cogo_us now = cogo_now_us();
    cogo_us dl = (timeout_ms < 0) ? COGO_NO_DEADLINE
                                  : cogo_deadline_add_ms(now, timeout_ms);
    for (;;) {
        int r = win_poll_cogo(fds, nfds, 0);
        if (r != 0) {
            return r;
        }
        if (dl != COGO_NO_DEADLINE && cogo_now_us() >= dl) {
            return 0;
        }
        cogo_result wr = COGO_ETIMEDOUT;
        for (nfds_t i = 0; i < nfds; i++) {
            if (fds[i].fd < 0 || fds[i].events == 0) {
                continue;
            }
            int ev = 0;
            wr = cogo_fd_wait(fds[i].fd, (int)(short)fds[i].events, dl, &ev);
            if (wr == COGO_OK) {
                break;
            }
            if (wr == COGO_ECANCELED) {
                errno = EINTR;
                return -1;
            }
        }
        if (wr == COGO_ETIMEDOUT) {
            return 0;
        }
        r = win_poll_cogo(fds, nfds, 0);
        return r;
    }
}

COGO_EXPORT int cogo_net_epoll_wait(int epfd, struct epoll_event *events,
                                    int maxevents, int timeout_ms) {
    (void)epfd; (void)events; (void)maxevents; (void)timeout_ms;
    errno = ENOSYS; /* no epoll on Windows: netio.h documents this */
    return -1;
}

COGO_EXPORT ssize_t cogo_net_read_full(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = cogo_net_read(fd, p + got, n - got);
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            errno = ECONNRESET;
            return (ssize_t)got;
        }
        got += (size_t)r;
    }
    return (ssize_t)got;
}

COGO_EXPORT ssize_t cogo_net_write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r = cogo_net_write(fd, p + sent, n - sent);
        if (r < 0) {
            return -1;
        }
        sent += (size_t)r;
    }
    return (ssize_t)sent;
}

COGO_EXPORT cogo_result cogo_fd_on_close(int fd) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&s_fdmu);
    fd_ctx saved = s_fd[fd];
    memset(&s_fd[fd], 0, sizeof(s_fd[fd]));   /* clears .bound too */
    if (s_wait[fd]) {
        waiter_finish_locked(fd, 0, 0, 1);
    }
    cogo_os_mu_unlock(&s_fdmu);
    if (atomic_load(&s_reactor_on)) {
        /* cancel any pre-posted op so its packet is absorbed, not leaked */
        CancelIoEx((HANDLE)(uintptr_t)(SOCKET)(uintptr_t)fd, NULL);
        if (saved.listening) {
            WSAEventSelect((SOCKET)(uintptr_t)fd, NULL, 0);
        }
    }
    (void)saved;
    return COGO_OK;
}

/* ---------------------------------------------------------------- */
/* 5. hook layer: NOT AVAILABLE on Windows (no preload mechanism)     */
/* ---------------------------------------------------------------- */

COGO_EXPORT cogo_result cogo_hook_install(cogo_hook_target target) {
    if (((unsigned)target & ~(unsigned)(COGO_HOOK_TARGET_NET |
                                       COGO_HOOK_TARGET_FILE)) != 0) {
        cogo_set_last_error("netio: invalid hook target bits");
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&s_install_mu);
    if (atomic_load(&s_installed)) {
        cogo_os_mu_unlock(&s_install_mu);
        return COGO_OK; /* idempotent */
    }
    if (target == COGO_HOOK_TARGET_NONE) {
        s_hook_mode = COGO_HOOK_NONE;
        s_hook_target = COGO_HOOK_TARGET_NONE;
        cogo_os_mu_unlock(&s_install_mu);
        return COGO_OK;
    }
    if ((unsigned)target & (unsigned)COGO_HOOK_TARGET_NET) {
        snprintf(s_missing, sizeof(s_missing),
                 "network libc hooks unsupported on Windows (no preload); "
                 "use explicit cogo_net_* API or FILE target");
        cogo_set_last_error(s_missing);
        cogo_os_mu_unlock(&s_install_mu);
        return COGO_EUNSUPPORTED;
    }
    /* FILE target: patch IAT for the Win32 file APIs; all non-device paths
     * are hooked (prefix filter is only exposed by the experiment header). */
    int rc = cogo_fs_iocp_hook_install(NULL);
    if (rc != 0) {
        snprintf(s_missing, sizeof(s_missing),
                 "file IOCP hook install failed (win32 error %d)", -rc);
        cogo_set_last_error(s_missing);
        cogo_os_mu_unlock(&s_install_mu);
        return rc == -(int)ERROR_CALL_NOT_IMPLEMENTED ? COGO_EUNSUPPORTED
                                                       : COGO_ERROR;
    }
    s_hook_mode = COGO_HOOK_STATIC;
    s_hook_target = (int)target;
    s_missing[0] = '\0';
    atomic_store(&s_installed, 1);
    cogo_os_mu_unlock(&s_install_mu);
    return COGO_OK;
}

COGO_EXPORT int cogo_netio_is_installed(void) {
    return atomic_load(&s_installed);
}

COGO_EXPORT cogo_result cogo_netio_uninstall(void) {
    cogo_os_mu_lock(&s_install_mu);
    if ((unsigned)s_hook_target & (unsigned)COGO_HOOK_TARGET_FILE) {
        cogo_fs_iocp_hook_uninstall();
    }
    atomic_store(&s_installed, 0);
    s_hook_mode = COGO_HOOK_NONE;
    s_hook_target = COGO_HOOK_TARGET_NONE;
    cogo_os_mu_unlock(&s_install_mu);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_netio_describe(char *report, size_t report_size) {
    if (!report || report_size == 0) {
        return COGO_EINVAL;
    }
    const char *hooks =
        ((unsigned)s_hook_target & (unsigned)COGO_HOOK_TARGET_FILE)
            ? "file(IAT/IOCP)"
            : "none(explicit API only)";
    int n = snprintf(report, report_size,
                     "netio[win-IOCP]: reactor=%s iocp=%s accept_evt=%s "
                     "hooks=%s wsa=%s "
                     "missing: %s",
                     atomic_load(&s_reactor_on) ? "on" : "off",
                     s_iocp ? "ok" : "down",
                     s_accept_evt != WSA_INVALID_EVENT ? "ok" : "down",
                     hooks,
                     atomic_load(&s_wsa_started) ? "2.2" : "no",
                     s_missing[0] ? s_missing : "-");
    return (n > 0 && (size_t)n < report_size) ? COGO_OK : COGO_ERROR;
}

COGO_EXPORT int cogo_netio_reactor_count(void) {
    return atomic_load(&s_reactor_on) ? 1 : 0;
}

COGO_EXPORT cogo_result cogo_netio_get_hooks(cogo_libc_hooks *out) {
    if (!out) {
        return COGO_EINVAL;
    }
    memset(out, 0, sizeof(*out)); /* Windows: no libc network hooks; file hook
                                   * is IAT-level and not in this table. */
    return COGO_OK;
}

COGO_EXPORT int cogo_netio_hook_active(const char *name) {
    if (!name || !((unsigned)s_hook_target &
                   (unsigned)COGO_HOOK_TARGET_FILE)) {
        return 0;
    }
    static const char *const file_hooks[] = {
        "CreateFileW", "CreateFileA", "ReadFile", "WriteFile",
        "SetFilePointerEx", "SetFilePointer", "CloseHandle"
    };
    for (size_t i = 0; i < sizeof(file_hooks) / sizeof(file_hooks[0]); i++) {
        if (strcmp(name, file_hooks[i]) == 0) {
            return 1;
        }
    }
    return 0;
}
