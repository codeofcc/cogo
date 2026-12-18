/*
 * cogo/netio.h - coroutine-driven socket I/O
 *
 * WHY THIS LAYER EXISTS AND WHY IT IS NOT OPTIONAL
 * ----------------------------------------------
 * A coroutine library only wins if blocking syscalls suspend the coroutine
 * instead of the OS thread. Two ways to get that:
 *
 *   (A) Explicit API: you call cogo_net_read() instead of read(). Clean, but
 *       only works for code you control.
 *   (B) libc hooking: read()/recv()/poll()/usleep() are replaced process-wide
 *       so that *third-party* blocking code becomes coroutine-aware.
 *
 * libgo used (B), and any media player built on it needs (B), because ffmpeg
 * calls recv()/read()/poll() deep inside avformat/avcodec. A player written
 * against (A) alone would still block a scheduler thread inside
 * avformat_open_input() and stall every other player sharing that thread.
 * That is the measured behaviour in the predecessor: with the hook layer
 * compiled in, a single scheduler thread served concurrent network reads;
 * with it compiled out, that thread spun zero times inside the wait window
 * and the read never completed.
 *
 * So: (A) is the API new code should use. (B) stays available and is on by
 * default (COGO_ENABLE_LIBC_HOOK), for the third-party code you cannot edit.
 */
#ifndef COGO_NETIO_H
#define COGO_NETIO_H

#include "config.h"
#include "cogo.h"

#if !COGO_ENABLE_NETIO
#  error "cogo/netio.h requires COGO_ENABLE_NETIO=1 for this platform"
#endif

/* Needed by the hook table's prototypes. Listed explicitly: a public header
 * that only works because some other header happened to pull in a type is a
 * header that breaks the moment someone reorders their includes. */
#if defined(_WIN32)
/* Winsock gives SOCKET, sockaddr, socklen_t, fd_set, struct pollfd and
 * (via ws2tcpip) WSAPoll. The POSIX-only shapes (iovec, msghdr, nfds_t)
 * are declared as minimal compatible shells so the hook table keeps the
 * SAME member layout on every platform; on Windows those calls are
 * unhooked and the coroutine msg_* API reports EOPNOTSUPP. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOGDI
#define NOGDI
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>          /* FILE for the hook table */
#include <basetsd.h>        /* SSIZE_T */
#if !defined(_SSIZE_T_DEFINED) && !defined(_SSIZE_T_)
typedef long long ssize_t;  /* POSIX type; MSVC lacks it, MinGW guards it */
#define _SSIZE_T_DEFINED
#define _SSIZE_T_
#endif
typedef long nfds_t;
struct iovec { void *iov_base; size_t iov_len; };
struct msghdr {
    void *msg_name; socklen_t msg_namelen;
    struct iovec *msg_iov; size_t msg_iovlen;
    void *msg_control; size_t msg_controllen;
    int msg_flags;
};
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>    /* fd_set, struct timeval  */
#include <sys/uio.h>       /* struct iovec            */
#include <poll.h>
#include <time.h>          /* struct timespec         */
#endif

COGO_EXTERN_C_BEGIN

/* Interest set. Values match POLLIN/POLLOUT/POLLERR/POLLHUP so they can be
 * passed straight to a reactor; asserted in tests/abi_check.c. */
typedef enum cogo_io_event {
    COGO_EV_READ  = 0x0001,   /* readable, or EOF reached          */
    COGO_EV_WRITE = 0x0004,   /* writable                           */
    COGO_EV_ERROR = 0x0008,   /* error condition                    */
    COGO_EV_HUP   = 0x0010    /* hangup
                               *
                               * COGO_EV_READ|COGO_EV_ERROR|COGO_EV_HUP is the
                               * combination a read loop must wait on. Waiting
                               * only on COGO_EV_READ on a socket whose peer
                               * closed is how you get a coroutine that never
                               * wakes up. */
} cogo_io_event;

/* ==========================================================================
 * Install / inspect
 * ========================================================================== */

/* [ANY] Install the libc hook layer and start the reactor thread(s).
 * Idempotent. Safe to call before any scheduler start.
 *
 * Two hooking modes, and the choice is a build-time property, not a runtime
 * one - getting this wrong is how the predecessor shipped a broken Linux
 * build for months:
 *
 *   dynamic: hooks resolve the original libc symbols with dlsym(RTLD_NEXT).
 *            Works when cogo is a shared library. FAILS when everything is
 *            statically linked, because RTLD_NEXT then has nothing to find.
 *   static:  hooks call libc.a's internal aliases (__read, __recv, ...).
 *            Required for static links. Not every libc provides every alias:
 *            glibc's libc.a has no __recv/__send, bionic's has no __usleep,
 *            so a static build must be verified per libc, and cogo reports
 *            which aliases it found at install time rather than crashing at
 *            first use (COGO_EUNSUPPORTED with the missing name in
 *            cogo_last_error()).
 *
 * mode: COGO_HOOK_AUTO picks static when the link is known-static, else
 * dynamic. Override it when you know better - the heuristic that the
 * predecessor used (BUILD_SHARED_LIBS == OFF, or a "-static" *substring* in
 * the linker flags) misclassified Android builds, because the NDK always
 * passes -static-libstdc++, and that substring matched. */
typedef enum cogo_hook_mode {
    COGO_HOOK_AUTO = 0,
    COGO_HOOK_DYNAMIC = 1,
    COGO_HOOK_STATIC = 2,
    COGO_HOOK_NONE = 3      /* no libc hooking: explicit API only */
} cogo_hook_mode;

COGO_EXPORT cogo_result cogo_netio_install(cogo_hook_mode mode);

/* [ANY] Report what actually happened, because "install succeeded" is not
 * enough information to debug with. `report` receives a multi-line,
 * human-readable summary: mode chosen, which libc aliases were resolved,
 * which were missing, reactor thread count. */
COGO_EXPORT cogo_result cogo_netio_describe(char *report, size_t report_size);

/* [ANY] Detach hooks. Only for teardown/testing: code already blocked inside
 * a hooked call is not rescued by uninstalling. */
COGO_EXPORT cogo_result cogo_netio_uninstall(void);

/* [ANY] 1 after a successful install, 0 before it (install is idempotent). */
COGO_EXPORT int cogo_netio_is_installed(void);

/* [ANY] Reactor threads actually running.
 * Tunable through cogo_options.reactor_count BEFORE install. In the
 * predecessor this was hard-coded to 1 and raising it to 8 measured almost
 * no end-to-end gain at 24 concurrent network players - so treat raising it
 * as an experiment to be measured, not a fix to be assumed. */
COGO_EXPORT int cogo_netio_reactor_count(void);

/* ==========================================================================
 * Waiting on a descriptor
 * ========================================================================== */

/* [CORO] Park until `fd` satisfies `events`, or deadline, or cancel.
 * deadline: absolute monotonic time from cogo_now_us(), or COGO_NO_DEADLINE.
 *
 * Returns COGO_OK and fills *events_out with what actually happened
 * (always a subset of what you asked for, plus possibly COGO_EV_ERROR /
 * COGO_EV_HUP). COGO_ETIMEDOUT / COGO_ECANCELED otherwise.
 *
 * Rules that matter:
 *   - One waiter per (fd, event-set) at a time. Two coroutines waiting on
 *     the same fd for the same event is COGO_EBUSY, on purpose: a reactor
 *     cannot promise which of them the kernel data belongs to. If you need
 *     two readers, they need two fds or a dispatcher coroutine.
 *   - The fd must be non-blocking (cogo_fd_set_nonblocking does that for
 *     you). A blocking fd plus a reactor is a race against the kernel.
 *   - This never lies: if it returns COGO_OK for COGO_EV_READ, exactly one
 *     read() on that fd is guaranteed not to return EAGAIN. */
COGO_EXPORT cogo_result cogo_fd_wait(int fd, int events, cogo_us deadline_us,
                                     int *events_out /* may be NULL */);
/* Relative form: fd_wait(fd, events, now + duration_us, events_out). */
COGO_EXPORT cogo_result cogo_fd_wait_for(int fd, int events, cogo_us duration_us,
                                         int *events_out);

/* [CORO] Convenience: park until there is something to read (including EOF)
 * or something to write. Handles the ERROR/HUP combination for you. */
COGO_EXPORT cogo_result cogo_fd_wait_readable(int fd, cogo_us deadline_us);
COGO_EXPORT cogo_result cogo_fd_wait_writable(int fd, cogo_us deadline_us);

/* ==========================================================================
 * Descriptor setup
 * ========================================================================== */

/* Descriptor numbers must lie in [0, 4095]: cogo keeps a fixed per-fd table
 * (timeouts, registration, one waiter slot). Larger descriptors are treated
 * as invalid: setup/wait calls return COGO_EINVAL, and socket calls return
 * -1 with errno=EINVAL instead of indexing outside the table. */

/* [ANY] Set/clear O_NONBLOCK. cogo requires non-blocking fds for anything it
 * waits on. 1 = non-blocking. */
COGO_EXPORT cogo_result cogo_fd_set_nonblocking(int fd, int nonblocking);
/* [ANY] 1 = O_NONBLOCK currently set, 0 = not (unregistered fd -> 0). */
COGO_EXPORT int cogo_fd_is_nonblocking(int fd);

/* Per-fd timeouts, the equivalent of SO_RCVTIMEO/SO_SNDTIMEO but honoured by
 * cogo's own waits as well as by the hooked syscalls, so a third-party
 * library that sets them gets real behaviour instead of kernel-only
 * behaviour.
 * timeout_us == 0 clears the timeout; COGO_NO_DEADLINE means "no timeout".
 * The getter round-trips the stored value verbatim: set(x) then get() == x
 * (0 stays 0, NO_DEADLINE stays NO_DEADLINE). */
COGO_EXPORT cogo_result cogo_fd_set_recv_timeout(int fd, cogo_us timeout_us);
COGO_EXPORT cogo_result cogo_fd_set_send_timeout(int fd, cogo_us timeout_us);
COGO_EXPORT cogo_result cogo_fd_set_connect_timeout(int fd, cogo_ms timeout_ms);
/* Reads back what set_recv_timeout stored (see round-trip rule above);
 * COGO_NO_DEADLINE if the fd has no timeout or is not registered. */
COGO_EXPORT cogo_us   cogo_fd_get_recv_timeout(int fd);

/* [ANY] Called automatically by the hooked socket()/accept()/dup*() so normal
 * code does not need it. Call it for an fd that arrived from elsewhere
 * (a socket passed in from Dart/Java, a pipe() you made yourself). */
COGO_EXPORT cogo_result cogo_fd_register(int fd);
/* [ANY] Drop the fd's registration and per-fd context (timeouts, deadline,
 * waiter state). Unregistered/invalid fd returns COGO_EINVAL; the hooked
 * close() calls this for you. */
COGO_EXPORT cogo_result cogo_fd_unregister(int fd);

/* [ANY] The hooked close() does this: it must drop the fd's context before
 * the number is recycled, or a later fd inherits the old context and the old
 * reactor registration. This is the failure mode where a fresh socket
 * mysteriously reports EOF. */
COGO_EXPORT cogo_result cogo_fd_on_close(int fd);

/* ==========================================================================
 * Coroutine-aware socket calls
 * ==========================================================================
 * Same signatures and errno semantics as libc, but they park the coroutine
 * instead of the OS thread, and they retry internally on EAGAIN/EINTR after
 * re-waiting. New code should use these; the hook layer exists for code
 * that cannot be changed.
 *
 * Rules shared by the whole family (every function here is [CORO]):
 *   - EINTR is retried internally; a cancelled task gets -1, errno=EINTR.
 *   - EAGAIN parks the coroutine on the reactor (cogo_fd_wait) until the fd
 *     is ready, then the syscall is retried. If a per-fd timeout is set
 *     (cogo_fd_set_recv_timeout / _send_timeout / _connect_timeout; 0 =
 *     wait forever, the default) and expires: read/write/recv/send/
 *     recvfrom/sendto/accept fail with errno=EAGAIN, connect with
 *     errno=ETIMEDOUT.
 *   - ERROR/HUP do not fabricate errors: the syscall is re-run so it reports
 *     the real failure (ECONNRESET etc).
 *   - At most one parked waiter per (fd, direction): a second blocked call
 *     in the same direction fails with errno=EIO (the cogo_fd_wait EBUSY
 *     rule - see "Waiting on a descriptor"). One reader plus one writer on
 *     the same fd is fine.
 *
 * Zero-thread server pattern - the intended way to run a listener. The
 * accept loop is itself a coroutine; no dedicated thread is needed:
 *
 *     static cogo_result accept_loop(void *arg) {
 *         int lfd = *(int *)arg;
 *         for (;;) {
 *             int cfd = cogo_net_accept(lfd, NULL, NULL);
 *             if (cfd < 0) { if (errno == EINTR) continue; break; }
 *             cogo_go(conn_worker, (void *)(intptr_t)cfd);
 *         }
 *         return COGO_OK;
 *     }
 *     // setup, on any thread or inside a coroutine:
 *     cogo_fd_set_nonblocking(lfd, 1);
 *     cogo_fd_register(lfd);
 *     cogo_go(accept_loop, &lfd);
 * ========================================================================== */

/* [CORO] read(2): bytes read, 0 at EOF, -1 with errno. Parks until readable
 * on EAGAIN. Short reads are returned as-is - loop yourself or use
 * cogo_net_read_full. */
COGO_EXPORT ssize_t cogo_net_read(int fd, void *buf, size_t n);
/* [CORO] write(2): bytes written, -1 with errno. Parks until writable on
 * EAGAIN. Short writes are returned as-is - use cogo_net_write_full for
 * all-or-error. */
COGO_EXPORT ssize_t cogo_net_write(int fd, const void *buf, size_t n);
/* [CORO] recv(2) with flags; otherwise exactly cogo_net_read. */
COGO_EXPORT ssize_t cogo_net_recv(int fd, void *buf, size_t n, int flags);
/* [CORO] send(2) with flags; otherwise exactly cogo_net_write. */
COGO_EXPORT ssize_t cogo_net_send(int fd, const void *buf, size_t n, int flags);
/* [CORO] recvfrom(2): src/src_len may be NULL; otherwise exactly
 * cogo_net_recv. */
COGO_EXPORT ssize_t cogo_net_recvfrom(int fd, void *buf, size_t n, int flags,
                                      struct sockaddr *src, socklen_t *src_len);
/* [CORO] sendto(2); otherwise exactly cogo_net_send. */
COGO_EXPORT ssize_t cogo_net_sendto(int fd, const void *buf, size_t n, int flags,
                                    const struct sockaddr *dst, socklen_t dst_len);
/* [CORO] accept(2) on a registered, non-blocking listen fd; parks until a
 * connection arrives. The accepted fd is returned ALREADY registered and
 * non-blocking - no setup needed before cogo_net_read on it. One accept
 * coroutine per listen fd (one-waiter rule above). This is the supported
 * way to run a listener with no dedicated thread - see the server pattern
 * in the section comment. */
COGO_EXPORT int     cogo_net_accept(int fd, struct sockaddr *addr, socklen_t *len);
/* [CORO] connect(2) on a stream socket. Forces the fd non-blocking for the
 * handshake (and leaves it so), parks during EINPROGRESS, then checks
 * SO_ERROR. Returns 0 or -1 with the real errno; -1/ETIMEDOUT when the
 * connect timeout (cogo_fd_set_connect_timeout) expires. */
COGO_EXPORT int     cogo_net_connect(int fd, const struct sockaddr *addr, socklen_t len);
/* [CORO] [LIMIT v0.1] poll over N fds currently waits on the FIRST fd that has
 * interest; events on the other fds are not delivered by this call (full
 * N-fd reactor lands with the multi-wait milestone). Callers needing true
 * N-fd waits today: use cogo_net_epoll_wait, or explicit per-fd
 * cogo_fd_wait_for on each fd. Mixing registered and unregistered fds in
 * one call is untested - register every fd the call should wait on. */
COGO_EXPORT int     cogo_net_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms);

/* [CORO] Coroutine version of epoll_wait, so code that already drives its own
 * epoll loop can be ported without rewriting the loop. Internally it is just
 * another reactor wait; the predecessor exposed the same thing as
 * libgo_epoll_wait(). */
struct epoll_event;
COGO_EXPORT int cogo_net_epoll_wait(int epfd, struct epoll_event *events,
                                    int maxevents, int timeout_ms);

/* [CORO] Read/write exactly n bytes, looping over partial transfers. Returns
 * n on success, -1 with errno set (ECONNRESET/EPIPE/ETIMEDOUT) or a short
 * count when the peer closed early. The loop is where most hand-written
 * socket code gets EOF handling wrong, so it is provided rather than
 * reimplemented in every caller. */
COGO_EXPORT ssize_t cogo_net_read_full(int fd, void *buf, size_t n);
COGO_EXPORT ssize_t cogo_net_write_full(int fd, const void *buf, size_t n);

/* [CORO] Vector forms over the reactor, same loop as read/write but with
 * scatter/gather msghdr arguments. Explicit counterparts of the recvmsg/
 * sendmsg hooks, for callers that bypass the libc-shaped layer. */
COGO_EXPORT ssize_t cogo_net_recvmsg(int fd, struct msghdr *msg, int flags);
COGO_EXPORT ssize_t cogo_net_sendmsg(int fd, const struct msghdr *msg,
                                     int flags);

/* ==========================================================================
 * Hook table (diagnostics and selective bypass)
 * ==========================================================================
 * The hook layer is a table of libc-shaped function pointers, exactly the
 * shape libgo used (`read_f`, `recv_f`, ... inside extern "C"). Exposed here
 * for two legitimate reasons:
 *   1. a caller can call the ORIGINAL libc version on purpose, for a fd that
 *      cogo does not manage (a device node, a stdin, an fd owned by another
 *      library that must not be parked);
 *   2. a test can assert that a hook really is installed, which is the only
 *      way to tell "the reactor is broken" from "the hook was never applied"
 *      - the exact ambiguity that made the predecessor's Linux build
 *      silently non-functional until it was measured. */

typedef struct cogo_libc_hooks {
    ssize_t (*read)(int, void *, size_t);
    ssize_t (*write)(int, const void *, size_t);
    ssize_t (*recv)(int, void *, size_t, int);
    ssize_t (*send)(int, const void *, size_t, int);
    ssize_t (*recvfrom)(int, void *, size_t, int, struct sockaddr *, socklen_t *);
    ssize_t (*sendto)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
    ssize_t (*recvmsg)(int, struct msghdr *, int);
    ssize_t (*sendmsg)(int, const struct msghdr *, int);
    ssize_t (*readv)(int, const struct iovec *, int);
    ssize_t (*writev)(int, const struct iovec *, int);
    int     (*poll)(struct pollfd *, nfds_t, int);
    int     (*select)(int, fd_set *, fd_set *, fd_set *, struct timeval *);
    int     (*accept)(int, struct sockaddr *, socklen_t *);
    int     (*connect)(int, const struct sockaddr *, socklen_t);
    int     (*close)(int);
    int     (*socket)(int, int, int);
    int     (*socketpair)(int, int, int, int[2]);
    int     (*pipe)(int[2]);
    int     (*fcntl)(int, int, ...);
    int     (*dup)(int);
    int     (*dup2)(int, int);
    int     (*getsockopt)(int, int, int, void *, socklen_t *);
    int     (*setsockopt)(int, int, int, const void *, socklen_t);
    int     (*usleep)(unsigned int);
    int     (*nanosleep)(const struct timespec *, struct timespec *);
    unsigned int (*sleep)(unsigned int);
    int     (*fclose)(FILE *);
    /* second argument type differs per libc (glibc: unsigned long, bionic:
     * int). Kept behind a macro so this header cannot produce a
     * "conflicting types for 'ioctl'" error on Android. */
#if defined(__ANDROID__)
    int     (*ioctl)(int fd, int request, ...);
#else
    int     (*ioctl)(int fd, unsigned long request, ...);
#endif
    /* Present only when the build resolved them; NULL otherwise. Check
     * before calling. */
    void    *epoll_wait;   /* see cogo_net_epoll_wait() for the typed form */
    void    *dup3;
    void    *pipe2;        /* Linux only */
    void    *gethostbyname_r;
    void    *gethostbyname2_r;   /* bionic: __INTRODUCED_IN(23) */
    void    *gethostbyaddr_r;    /* bionic: __INTRODUCED_IN(23) */
} cogo_libc_hooks;

/* [ANY] Fill `out` with the currently installed hooks. A NULL member means
 * that call is not hooked (it goes straight to libc). */
COGO_EXPORT cogo_result cogo_netio_get_hooks(cogo_libc_hooks *out);

/* [ANY] 1 if `name` (e.g. "recv") is currently hooked. Debugging aid. */
COGO_EXPORT int cogo_netio_hook_active(const char *name);

COGO_EXTERN_C_END

#endif /* COGO_NETIO_H */
