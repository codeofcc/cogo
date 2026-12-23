/*
 * cogo/netio.c - reactor, fd table, explicit socket API, STATIC libc hooks
 *
 * One file on purpose: the hook layer and the reactor share the fd table
 * and the install state machine, and the predecessor's split across five
 * files with friend classes is exactly the shape that made "is the hook
 * really installed?" unanswerable.
 *
 * Layout:
 *   1. fd table            - per-fd timeouts, registered set, epoll state
 *   2. reactor             - one epoll thread, level-triggered, MOD to arm
 *   3. fd_wait             - the single wait primitive (epoll + suspend)
 *   4. explicit socket API - cogo_net_read/... built on fd_wait
 *   5. STATIC hook layer   - libc-shaped wrappers + original aliases
 *   6. install/describe    - the state machine + the debug report
 *
 * Originals (the "call libc for real" path) go through syscall(__NR_...)
 * unconditionally - NOT through dlsym(RTLD_NEXT) (that fails on static
 * links, netio.h) and NOT through libc.a internal aliases alone (glibc's
 * libc.a has no __recv/__send). syscall() is the one path that behaves
 * identically across dynamic, static, glibc and bionic. Where libc.a does
 * export an alias (weak-extern declared) we prefer it so errno/timeout
 * quirks stay libc-native, and fall back to syscall() when it resolves to
 * NULL; cogo_netio_describe() reports which were found.
 *
 * Lock ordering (one-way): fd_mu -> g_lock (fd_wait arms the waiter under
 * fd_mu, then wakes outside it). The reactor thread takes fd_mu, never
 * g_lock. No path takes g_lock and then fd_mu.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* for SYS_* and accept4 constants via headers */
#endif

/* This TU must compile with glibc's _FORTIFY_SOURCE inline wrappers off.
 * Consumers (e.g. a CMake superproject) often build every source with
 * -D_FORTIFY_SOURCE=2/3; then header inlines redirect our own calls to the
 * hook names read/recv/recvfrom/poll into __*_chk -- the very symbols the
 * wrappers below define, i.e. infinite recursion. The #undef only affects
 * this file; caller code keeps its fortify level and reaches the same hooks
 * through the __*_chk wrappers. */
#ifdef _FORTIFY_SOURCE
#undef _FORTIFY_SOURCE
#endif

#include "cogo/netio.h"
#include "cogo/sync.h" /* cogo_mutex: DNS serialization (libgo g_dns_mtx) */

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "cogo/cogo.h"
#include "cogo/timer.h"
#include "internal.h"
#include "reactor_internal.h"
#if defined(__linux__) && !defined(__ANDROID__) && !defined(__BIONIC__)
#include "fs_uring_linux.h"
#define COGO_HAVE_FS_URING 1
#endif

/* ---------------------------------------------------------------- */
/* errno across coroutine migration                                   */
/*                                                                    */
/* glibc declares __errno_location() __attribute_const__, so the      */
/* compiler CSEs every call inside a function: the pointer is taken   */
/* once (usually cached in a callee-saved register) and reused. That  */
/* is correct for plain threads, but a coroutine that suspends in     */
/* fd_wait may be resumed on a DIFFERENT worker thread - the cached   */
/* pointer then names the old thread's TLS errno slot, so             */
/* "errno = EAGAIN" writes where the caller will never look.          */
/*                                                                    */
/* Defeat the CSE inside this file: our own non-const, noinline       */
/* wrapper forces a fresh __errno_location() at every use, so all     */
/* errno reads/writes after a resume name the *current* thread's      */
/* slot - exactly the POSIX view the hook layer promises.             */
/* ---------------------------------------------------------------- */
static int *(*volatile cogo_errno_fp)(void);
static int *cogo_errno_loc(void) __attribute__((noinline));
static int *cogo_errno_loc(void) {
    /* volatile function pointer: opaque to the optimizer, so every
     * call is a genuine, un-foldable call into libc.  The libc-side
     * errno getter differs per platform: glibc/musl use
     * __errno_location, bionic uses __errno, Windows CRT uses _errno. */
    if (!cogo_errno_fp) {
#if defined(__BIONIC__) || defined(__ANDROID__)
        cogo_errno_fp = __errno;
#elif defined(_WIN32)
        cogo_errno_fp = _errno;
#else
        cogo_errno_fp = __errno_location;
#endif
    }
    return cogo_errno_fp();
}
#undef errno
#define errno (*cogo_errno_loc())

/* ---------------------------------------------------------------- */
/* raw originals                                                     */
/* ---------------------------------------------------------------- */

static ssize_t raw_read(int fd, void *buf, size_t n) {
    return (ssize_t)syscall(__NR_read, fd, buf, n);
}
static ssize_t raw_write(int fd, const void *buf, size_t n) {
    return (ssize_t)syscall(__NR_write, fd, buf, n);
}
static ssize_t raw_readv(int fd, const struct iovec *iov, int cnt) {
    return (ssize_t)syscall(__NR_readv, fd, iov, cnt);
}
static ssize_t raw_writev(int fd, const struct iovec *iov, int cnt) {
    return (ssize_t)syscall(__NR_writev, fd, iov, cnt);
}
static ssize_t raw_recvfrom(int fd, void *buf, size_t n, int flags,
                            struct sockaddr *src, socklen_t *slen) {
    return (ssize_t)syscall(__NR_recvfrom, fd, buf, n, flags, src, slen);
}
static ssize_t raw_sendto(int fd, const void *buf, size_t n, int flags,
                          const struct sockaddr *dst, socklen_t dlen) {
    return (ssize_t)syscall(__NR_sendto, fd, buf, n, flags, dst, dlen);
}
static ssize_t raw_recvmsg(int fd, struct msghdr *msg, int flags) {
    return (ssize_t)syscall(__NR_recvmsg, fd, msg, flags);
}
static ssize_t raw_sendmsg(int fd, const struct msghdr *msg, int flags) {
    return (ssize_t)syscall(__NR_sendmsg, fd, msg, flags);
}
static int raw_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
#if defined(__NR_poll)
    return (int)syscall(__NR_poll, fds, nfds, timeout_ms);
#else
    /* aarch64 (and other new-ish ABIs) has no poll syscall - only ppoll.
     * Same semantics: ms timeout, -1 = infinite; EINTR handling unchanged. */
    struct timespec ts, *tsp = NULL;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        tsp = &ts;
    }
    return (int)syscall(__NR_ppoll, fds, nfds, tsp, NULL);
#endif
}
static int raw_close(int fd) {
    return (int)syscall(__NR_close, fd);
}
#if defined(COGO_HAVE_FS_URING)
/* raw_openat4/raw_pread64/raw_pwrite64: the unhooked file syscalls used when
 * the FILE target is off, the caller is outside a coroutine, or the fd was
 * opened before the hook / is not a regular file. */
static int raw_openat4(int dirfd, const char *path, int flags, mode_t mode) {
    return (int)syscall(__NR_openat, dirfd, path, flags, mode);
}
static ssize_t raw_pread64(int fd, void *buf, size_t n, off_t off) {
    return (ssize_t)syscall(__NR_pread64, fd, buf, n, off);
}
static ssize_t raw_pwrite64(int fd, const void *buf, size_t n, off_t off) {
    return (ssize_t)syscall(__NR_pwrite64, fd, buf, n, off);
}
#endif
static int raw_accept(int fd, struct sockaddr *addr, socklen_t *len) {
    return (int)syscall(__NR_accept4, fd, addr, len, 0);
}
static int raw_connect(int fd, const struct sockaddr *addr, socklen_t len) {
    return (int)syscall(__NR_connect, fd, addr, len);
}
static int raw_socket(int dom, int type, int proto) {
    return (int)syscall(__NR_socket, dom, type, proto);
}
static int raw_socketpair(int dom, int type, int proto, int sv[2]) {
    return (int)syscall(__NR_socketpair, dom, type, proto, sv);
}
static int raw_pipe(int fds[2]) {
    return (int)syscall(__NR_pipe2, fds, 0);
}
static int raw_dup(int fd) {
    return (int)syscall(__NR_dup, fd);
}
static int raw_dup2(int oldfd, int newfd) {
    return (int)syscall(__NR_dup3, oldfd, newfd, 0);
}
static int raw_fcntl(int fd, int cmd, long arg) {
    return (int)syscall(__NR_fcntl, fd, cmd, arg);
}
static int raw_select(int nfds, fd_set *r, fd_set *w, fd_set *e,
                      struct timeval *tv) {
    /* pselect6 with zero sigmask is select with POSIX semantics */
    struct timespec ts, *tsp = NULL;
    if (tv) {
        ts.tv_sec = tv->tv_sec;
        ts.tv_nsec = tv->tv_usec * 1000;
        tsp = &ts;
    }
    return (int)syscall(__NR_pselect6, nfds, r, w, e, tsp, NULL);
}
static int raw_nanosleep(const struct timespec *req, struct timespec *rem) {
    return (int)syscall(__NR_nanosleep, req, rem);
}
static int raw_usleep(unsigned int us) {
    struct timespec ts;
    ts.tv_sec = us / 1000000u;
    ts.tv_nsec = (long)(us % 1000000u) * 1000L;
    while (raw_nanosleep(&ts, &ts) == -1 && errno == EINTR) {
        /* interrupted: retry with the remaining time */
    }
    return 0;
}
static unsigned int raw_sleep(unsigned int sec) {
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = 0;
    while (raw_nanosleep(&ts, &ts) == -1 && errno == EINTR) {
        /* interrupted: retry with the remaining time */
    }
    return 0;
}

/* libc.a aliases, resolved weakly; NULL means "use the raw syscall". */
extern ssize_t __read(int, void *, size_t) __attribute__((weak));
extern ssize_t __write(int, const void *, size_t) __attribute__((weak));
extern ssize_t __readv(int, const struct iovec *, int) __attribute__((weak));
extern ssize_t __writev(int, const struct iovec *, int) __attribute__((weak));
extern ssize_t __recvfrom(int, void *, size_t, int, struct sockaddr *,
                          socklen_t *) __attribute__((weak));
extern ssize_t __sendto(int, const void *, size_t, int, const struct sockaddr *,
                        socklen_t) __attribute__((weak));
extern int __poll(struct pollfd *, nfds_t, int) __attribute__((weak));
extern int __close(int) __attribute__((weak));
extern int __accept(int, struct sockaddr *, socklen_t *) __attribute__((weak));
extern int __connect(int, const struct sockaddr *, socklen_t)
    __attribute__((weak));
extern int __socket(int, int, int) __attribute__((weak));
extern int __socketpair(int, int, int, int[2]) __attribute__((weak));
extern int __pipe(int[2]) __attribute__((weak));
extern int __dup(int) __attribute__((weak));
extern int __dup2(int, int) __attribute__((weak));
extern int __nanosleep(const struct timespec *, struct timespec *)
    __attribute__((weak));
extern unsigned int __sleep(unsigned int) __attribute__((weak));
extern int __usleep(useconds_t) __attribute__((weak));
extern int __fcntl(int, int, ...) __attribute__((weak));

/* glibc-internal aliases used to reach the ORIGINAL libc function from a
 * same-named wrapper. bionic exports none of these: on Android the
 * affected hook-table slots stay NULL (the header documents that). The
 * names mirror what libgo's static_hook.cpp resolves on glibc. */
extern int __new_fclose(FILE *) __attribute__((weak));
extern ssize_t __recvmsg(int, struct msghdr *, int) __attribute__((weak));
extern ssize_t __sendmsg(int, const struct msghdr *, int) __attribute__((weak));
extern int __gethostbyname_r(const char *, struct hostent *, char *, size_t,
                             struct hostent **, int *)
    __attribute__((weak));
extern int __gethostbyname2_r(const char *, int, struct hostent *, char *,
                              size_t, struct hostent **, int *)
    __attribute__((weak));
extern int __gethostbyaddr_r(const void *, socklen_t, int, struct hostent *,
                             char *, size_t, struct hostent **, int *)
    __attribute__((weak));

/* libc internal alias with raw-syscall fallback: `__X ? __X(...) : raw_X(...)`.
 * The alias exists in glibc's libc.a for most calls; where it does not
 * (or in dlsym builds) the raw syscall replaces only the DATA PLANE -
 * callers must still do fd_registered/parking around it (invariant 9). */

static ssize_t orig_read(int fd, void *buf, size_t n) {
    return __read ? __read(fd, buf, n) : raw_read(fd, buf, n);
}
static ssize_t orig_write(int fd, const void *buf, size_t n) {
    return __write ? __write(fd, buf, n) : raw_write(fd, buf, n);
}
static ssize_t orig_readv(int fd, const struct iovec *iov, int c) {
    return __readv ? __readv(fd, iov, c) : raw_readv(fd, iov, c);
}
static ssize_t orig_writev(int fd, const struct iovec *iov, int c) {
    return __writev ? __writev(fd, iov, c) : raw_writev(fd, iov, c);
}
static ssize_t orig_recvfrom(int fd, void *b, size_t n, int fl,
                             struct sockaddr *s, socklen_t *l) {
    return __recvfrom ? __recvfrom(fd, b, n, fl, s, l)
                      : raw_recvfrom(fd, b, n, fl, s, l);
}
static ssize_t orig_sendto(int fd, const void *b, size_t n, int fl,
                           const struct sockaddr *d, socklen_t l) {
    return __sendto ? __sendto(fd, b, n, fl, d, l)
                    : raw_sendto(fd, b, n, fl, d, l);
}
static ssize_t orig_recvmsg(int fd, struct msghdr *m, int fl) {
    return __recvmsg ? __recvmsg(fd, m, fl) : raw_recvmsg(fd, m, fl);
}
static ssize_t orig_sendmsg(int fd, const struct msghdr *m, int fl) {
    return __sendmsg ? __sendmsg(fd, m, fl) : raw_sendmsg(fd, m, fl);
}
static int orig_poll(struct pollfd *f, nfds_t n, int t) {
    return __poll ? __poll(f, n, t) : raw_poll(f, n, t);
}
static int orig_close(int fd) {
    return __close ? __close(fd) : raw_close(fd);
}
static int orig_accept(int fd, struct sockaddr *a, socklen_t *l) {
    return __accept ? __accept(fd, a, l) : raw_accept(fd, a, l);
}
static int orig_connect(int fd, const struct sockaddr *a, socklen_t l) {
    return __connect ? __connect(fd, a, l) : raw_connect(fd, a, l);
}
static int orig_socket(int d, int t, int p) {
    return __socket ? __socket(d, t, p) : raw_socket(d, t, p);
}
static int orig_socketpair(int d, int t, int p, int sv[2]) {
    return __socketpair ? __socketpair(d, t, p, sv)
                        : raw_socketpair(d, t, p, sv);
}
static int orig_pipe(int fds[2]) {
    return __pipe ? __pipe(fds) : raw_pipe(fds);
}
static int orig_dup(int fd) {
    return __dup ? __dup(fd) : raw_dup(fd);
}
static int orig_dup2(int o, int n) {
    return __dup2 ? __dup2(o, n) : raw_dup2(o, n);
}
static int orig_fcntl(int fd, int cmd, long arg) {
    return __fcntl ? __fcntl(fd, cmd, arg) : raw_fcntl(fd, cmd, arg);
}
static int orig_nanosleep(const struct timespec *r, struct timespec *rem) {
    return __nanosleep ? __nanosleep(r, rem) : raw_nanosleep(r, rem);
}
static unsigned int orig_sleep(unsigned int s) {
    return __sleep ? __sleep(s) : raw_sleep(s);
}
static int orig_usleep(useconds_t us) {
    return __usleep ? __usleep(us) : raw_usleep(us);
}

/* ---------------------------------------------------------------- */
/* 1. fd table                                                       */
/* ---------------------------------------------------------------- */

#define COGO_NETIO_FD_MAX 4096

typedef struct fd_ctx {
    cogo_us recv_to_us;    /* 0 or COGO_NO_DEADLINE = none */
    cogo_us send_to_us;
    uint8_t registered;    /* in cogo's managed set (hook auto-register) */
    uint8_t nonblocking;   /* cache of O_NONBLOCK */
} fd_ctx;

static fd_ctx s_fd[COGO_NETIO_FD_MAX];
static pthread_mutex_t s_fdmu = PTHREAD_MUTEX_INITIALIZER;
static atomic_int s_installed = 0;    /* hook layer state */
static pthread_mutex_t s_install_mu = PTHREAD_MUTEX_INITIALIZER;
static int s_hook_mode = COGO_HOOK_NONE;
static int s_hook_target = COGO_HOOK_TARGET_NONE; /* installed target bits */
static char s_missing[256];           /* aliases not found, for describe */

/* Any hook target installed (NET or FILE).  Used by install/describe/is_installed
 * and by the file wrappers; s_installed is published with release after
 * s_hook_target is written under s_install_mu. */
static int hook_any_active(void) {
    return atomic_load_explicit(&s_installed, memory_order_acquire);
}

/* NET hooks only.  A FILE-only install must not make socket()/pipe() switch
 * fds to nonblocking or route read/write through the socket reactor. */
static int net_hook_active(void) {
    return hook_any_active() &&
           (((unsigned)s_hook_target & (unsigned)COGO_HOOK_TARGET_NET) != 0);
}

#if defined(COGO_HAVE_FS_URING)
/* FILE hook is installed and its io_uring ring may be live. */
static int file_hook_active(void) {
    return hook_any_active() &&
           (((unsigned)s_hook_target & (unsigned)COGO_HOOK_TARGET_FILE) != 0);
}
#endif

static int fd_ok(int fd) {
    return fd >= 0 && fd < COGO_NETIO_FD_MAX;
}

/* Registered in the s_fd table (s_fdmu held internally). */
static int fd_registered(int fd) {
    if (!fd_ok(fd)) {
        return 0;
    }
    pthread_mutex_lock(&s_fdmu);
    int r = s_fd[fd].registered;
    pthread_mutex_unlock(&s_fdmu);
    return r;
}

COGO_EXPORT cogo_result cogo_fd_set_nonblocking(int fd, int nonblocking) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    int fl = orig_fcntl(fd, F_GETFL, 0);
    if (fl < 0) {
        return COGO_ERROR;
    }
    fl = nonblocking ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    if (orig_fcntl(fd, F_SETFL, fl) < 0) {
        return COGO_ERROR;
    }
    pthread_mutex_lock(&s_fdmu);
    s_fd[fd].nonblocking = nonblocking ? 1 : 0;
    pthread_mutex_unlock(&s_fdmu);
    return COGO_OK;
}

COGO_EXPORT int cogo_fd_is_nonblocking(int fd) {
    if (!fd_ok(fd)) {
        return 0;
    }
    int fl = orig_fcntl(fd, F_GETFL, 0);
    return (fl >= 0 && (fl & O_NONBLOCK)) ? 1 : 0;
}

COGO_EXPORT cogo_result cogo_fd_register(int fd) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    pthread_mutex_lock(&s_fdmu);
    s_fd[fd].registered = 1;
    pthread_mutex_unlock(&s_fdmu);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_fd_unregister(int fd) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    pthread_mutex_lock(&s_fdmu);
    memset(&s_fd[fd], 0, sizeof(s_fd[fd]));
    pthread_mutex_unlock(&s_fdmu);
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
    pthread_mutex_lock(&s_fdmu);
    s_fd[fd].recv_to_us = timeout_us; /* 0 clears, NO_DEADLINE = none */
    pthread_mutex_unlock(&s_fdmu);
    return COGO_OK;
}
COGO_EXPORT cogo_result cogo_fd_set_send_timeout(int fd, cogo_us timeout_us) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    pthread_mutex_lock(&s_fdmu);
    s_fd[fd].send_to_us = timeout_us;
    pthread_mutex_unlock(&s_fdmu);
    return COGO_OK;
}
COGO_EXPORT cogo_result cogo_fd_set_connect_timeout(int fd, cogo_ms tms) {
    (void)fd;
    (void)tms;
    return COGO_EUNSUPPORTED; /* v0.1: connect timeout set per-call */
}
COGO_EXPORT cogo_us cogo_fd_get_recv_timeout(int fd) {
    if (!fd_ok(fd)) {
        return COGO_NO_DEADLINE;
    }
    pthread_mutex_lock(&s_fdmu);
    cogo_us v = s_fd[fd].recv_to_us; /* round-trip: 0 stays 0 (header doc) */
    pthread_mutex_unlock(&s_fdmu);
    return v;
}

/* ---------------------------------------------------------------- */
/* 2. reactor: epoll thread(s) + eventfd for stop.  Reactor 0 also services
 *    internal tagged sources (io_uring ring fd, timerfds); see
 *    reactor_internal.h. */
/* ---------------------------------------------------------------- */

/* Reactor pool: one epoll fd + stop eventfd per reactor, fixed assignment
 * fd % reactor_count. options.reactor_count is install-time (0 -> 1). */
#define COGO_REACTOR_MAX 64
#define COGO_REACTOR_SOURCE_TAG (UINT64_C(1) << 63)

typedef struct reactor_slot {
    int epfd;
    int evfd;
    cogo_os_thread thr;
} reactor_slot;

static reactor_slot s_reactors[COGO_REACTOR_MAX];
static _Atomic int s_reactor_count = 0; /* running reactor threads */
static int s_reactor_target = 0;        /* s_install_mu: configured count */
static int s_epoll_events = 64;         /* options.epoll_event_size, install-time */
static atomic_int s_reactor_on = 0;

/* 3. fd_waiter table: one waiter per fd at a time (netio.h contract). */
typedef struct fd_waiter {
    cogo_suspend_token tok;   /* who is parked */
    int events;               /* requested interest */
    int fired;                /* reactor wrote result */
    int events_out;
    int canceled;             /* fd closed/canceled while parked */
} fd_waiter;

static fd_waiter *s_wait[COGO_NETIO_FD_MAX];

/* Optional callback watches (default-off explicit API): reactor invokes cb
 * outside s_fdmu after copying it; the callback drains the fd's source. */
typedef struct fd_watch {
    cogo_fd_watch_fn cb;
    void *ctx;
    int events;
} fd_watch;
static fd_watch s_watch[COGO_NETIO_FD_MAX];

/* Deliver or drop one reactor event for fd (s_fdmu held). The stale-fire
 * guard below is why dropped events must NOT clear the slot. Wakes the
 * waiter and frees the slot on delivery. */
static void waiter_finish_locked(int fd, int fired, int ev, int canceled) {
    fd_waiter *w = s_wait[fd];
    if (!w) {
        return;
    }
    /* Stale-fire guard: the epoll mask still holds the PREVIOUS waiter's
     * interest until the new waiter's EPOLL_CTL_MOD lands, so an event for
     * the old interest can arrive here and hit the new slot. Delivering it
     * would wake the waiter with a bogus "ready" (e.g. READ-ready before
     * any data arrived -> caller reads EAGAIN and drops the connection).
     * Drop events that match neither the requested interest nor the
     * always-reported error conditions; level-triggered epoll re-reports,
     * and the waiter's own MOD brings the mask in line right after. */
    if (fired && (ev & (w->events | COGO_EV_ERROR | COGO_EV_HUP)) == 0) {
        return;
    }
    w->fired = fired;
    w->events_out = ev;
    w->canceled = canceled;
    if (fired || canceled) {
        s_wait[fd] = NULL; /* slot free; w itself is on the waiter's stack */
    }
    cogo_wakeup_now(w->tok);
}

static int epoll_to_ev(uint32_t e);

/* Reactor thread body: epoll_wait loop, deliver via waiter_finish_locked,
 * exit when s_reactor_on clears (200ms poll so stop is prompt). Each
 * reactor watches its own epoll fd and stop eventfd. */
static void *reactor_main(void *arg) {
    reactor_slot *r = (reactor_slot *)arg;
    int cap = s_epoll_events > 0 ? s_epoll_events : 64;
    struct epoll_event *evs =
        (struct epoll_event *)malloc((size_t)cap * sizeof *evs);
    if (!evs) {
        return NULL;
    }
    while (atomic_load(&s_reactor_on)) {
        int n = epoll_wait(r->epfd, evs, cap, 200);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int i = 0; i < n; i++) {
            if (evs[i].data.ptr == &r->evfd) {
                continue; /* stop token: just loops back to the flag check */
            }
            uint64_t tag = evs[i].data.u64;
            if ((tag & COGO_REACTOR_SOURCE_TAG) != 0) {
                /* Shared-reactor source (timerfd / io_uring ring): the same
                 * reactor 0 services it; callback runs outside s_fdmu. */
                cogo_reactor_source *src = (cogo_reactor_source *)(uintptr_t)
                    (tag & ~COGO_REACTOR_SOURCE_TAG);
                cogo_reactor_cb cb = src->cb;
                void *arg = src->arg;
                if (cb) {
                    cb(arg);
                }
                continue;
            }
            int fd = (int)(intptr_t)evs[i].data.ptr;
            int ev = epoll_to_ev(evs[i].events);
            cogo_fd_watch_fn wcb = NULL;
            void *wctx = NULL;
            pthread_mutex_lock(&s_fdmu);
            if (fd_ok(fd) && s_watch[fd].cb) {
                wcb = s_watch[fd].cb;
                wctx = s_watch[fd].ctx;
            }
            waiter_finish_locked(fd, 1, ev, 0);
            pthread_mutex_unlock(&s_fdmu);
            if (wcb) {
                wcb(fd, ev, wctx);
            }
        }
    }
    free(evs);
    return NULL;
}

/* Which reactor owns fd (fixed for the reactor pool's lifetime). */
static int fd_reactor_index(int fd) {
    int n = atomic_load_explicit(&s_reactor_count, memory_order_acquire);
    if (n <= 0) {
        return 0;
    }
    int u = fd < 0 ? 0 : fd;
    return u % n;
}

/* Spawn the reactor thread(s) if not running (s_install_mu held). */
static cogo_result reactor_start_locked(void) {
    if (atomic_load(&s_reactor_on)) {
        return COGO_OK;
    }
    int target = s_reactor_target;
    if (target <= 0) {
        cogo_options opt;
        if (cogo_get_options(&opt) == COGO_OK && opt.reactor_count > 0) {
            target = opt.reactor_count;
        } else {
            target = 1;
        }
        if (cogo_get_options(&opt) == COGO_OK && opt.epoll_event_size > 0 &&
            s_epoll_events == 64) {
            s_epoll_events = (int)opt.epoll_event_size;
        }
    }
    if (target < 1) {
        target = 1;
    }
    if (target > COGO_REACTOR_MAX) {
        target = COGO_REACTOR_MAX;
    }
    s_reactor_target = target;

    for (int i = 0; i < target; i++) {
        s_reactors[i].epfd = -1;
        s_reactors[i].evfd = -1;
    }
    for (int i = 0; i < target; i++) {
        reactor_slot *r = &s_reactors[i];
        r->epfd = epoll_create1(EPOLL_CLOEXEC);
        if (r->epfd < 0) {
            goto fail;
        }
        r->evfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (r->evfd < 0) {
            goto fail;
        }
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = &r->evfd;
        if (epoll_ctl(r->epfd, EPOLL_CTL_ADD, r->evfd, &ev) < 0) {
            goto fail;
        }
    }
    /* Publish count before on: once another thread observes s_reactor_on,
     * fd_reactor_index(fd) must already use the final pool size. */
    atomic_store_explicit(&s_reactor_count, target, memory_order_release);
    atomic_store_explicit(&s_reactor_on, 1, memory_order_release);
    int spawned = 0;
    for (; spawned < target; spawned++) {
        if (cogo_os_thread_create(&s_reactors[spawned].thr, reactor_main,
                                  &s_reactors[spawned]) != 0) {
            break;
        }
    }
    if (spawned < target) {
        atomic_store_explicit(&s_reactor_on, 0, memory_order_release);
        atomic_store_explicit(&s_reactor_count, 0, memory_order_release);
        for (int i = 0; i < spawned; i++) {
            cogo_os_thread_join(s_reactors[i].thr);
        }
        for (int i = 0; i < target; i++) {
            if (s_reactors[i].evfd >= 0) {
                raw_close(s_reactors[i].evfd);
            }
            if (s_reactors[i].epfd >= 0) {
                raw_close(s_reactors[i].epfd);
            }
            s_reactors[i].epfd = -1;
            s_reactors[i].evfd = -1;
        }
        return COGO_ERROR;
    }
    return COGO_OK;

fail:
    atomic_store_explicit(&s_reactor_on, 0, memory_order_release);
    atomic_store_explicit(&s_reactor_count, 0, memory_order_release);
    for (int i = 0; i < target; i++) {
        if (s_reactors[i].evfd >= 0) {
            raw_close(s_reactors[i].evfd);
        }
        if (s_reactors[i].epfd >= 0) {
            raw_close(s_reactors[i].epfd);
        }
        s_reactors[i].epfd = -1;
        s_reactors[i].evfd = -1;
    }
    return COGO_ERROR;
}

/* Start the shared reactor if it is not running (0 ok, -1 failure).  Safe
 * from modules that do not hold s_install_mu; callers already holding it
 * (hook_install) must have started the reactor first, so the atomic fast
 * path avoids a recursive lock. */
int cogo_reactor_ensure_running(void) {
    if (atomic_load(&s_reactor_on)) {
        return 0;
    }
    pthread_mutex_lock(&s_install_mu);
    cogo_result rr = reactor_start_locked();
    pthread_mutex_unlock(&s_install_mu);
    return rr == COGO_OK ? 0 : -1;
}

/* Register an internal fd source on reactor 0.  Tagged with bit 63 so the
 * reactor loop can tell it apart from the low integer net-fd tokens. */
int cogo_reactor_source_add(cogo_reactor_source *src) {
    if (!src || src->fd < 0 || !src->cb) {
        return -EINVAL;
    }
    if (cogo_reactor_ensure_running() != 0) {
        return -1;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = src->events;
    ev.data.u64 = COGO_REACTOR_SOURCE_TAG | (uint64_t)(uintptr_t)src;
    int rc = epoll_ctl(s_reactors[0].epfd, EPOLL_CTL_ADD, src->fd, &ev);
    if (rc < 0 && errno == EEXIST) {
        rc = epoll_ctl(s_reactors[0].epfd, EPOLL_CTL_MOD, src->fd, &ev);
    }
    if (rc < 0) {
        return -errno;
    }
    src->registered = 1;
    return 0;
}

void cogo_reactor_source_del(cogo_reactor_source *src) {
    if (!src || !src->registered) {
        return;
    }
    if (atomic_load(&s_reactor_on)) {
        (void)epoll_ctl(s_reactors[0].epfd, EPOLL_CTL_DEL, src->fd, NULL);
    }
    src->registered = 0;
}

/* ---------------------------------------------------------------- */
/* 3. fd_wait - the single wait primitive                            */
/* ---------------------------------------------------------------- */

/* COGO_EV_* <-> epoll mask. ERR/HUP are always reported by epoll and
 * cannot be masked, so ev_to_epoll maps only READ/WRITE. */
static int ev_to_epoll(int events) {
    int e = 0;
    if (events & COGO_EV_READ) {
        e |= EPOLLIN;
    }
    if (events & COGO_EV_WRITE) {
        e |= EPOLLOUT;
    }
    return e; /* ERR/HUP are always reported by epoll, not maskable */
}

/* epoll mask -> COGO_EV_* (the inverse of ev_to_epoll). */
static int epoll_to_ev(uint32_t e) {
    int ev = 0;
    if (e & EPOLLIN) {
        ev |= COGO_EV_READ;
    }
    if (e & EPOLLOUT) {
        ev |= COGO_EV_WRITE;
    }
    if (e & EPOLLERR) {
        ev |= COGO_EV_ERROR;
    }
    if (e & EPOLLHUP) {
        ev |= COGO_EV_HUP;
    }
    return ev;
}

/* Map events + zero timeout to a poll() call for OS-thread callers. */
static cogo_result fd_wait_os(int fd, int events, cogo_us deadline_us,
                              int *events_out) {
    struct pollfd p;
    p.fd = fd;
    p.events = (short)events;
    p.revents = 0;
    int timeout_ms = -1;
    if (deadline_us != COGO_NO_DEADLINE) {
        cogo_us now = cogo_now_us();
        timeout_ms = (deadline_us > now) ? (int)((deadline_us - now) / 1000)
                                         : 0;
    }
    int r = orig_poll(&p, 1, timeout_ms);
    if (r < 0) {
        return (errno == EINTR) ? COGO_ECANCELED : COGO_ERROR;
    }
    if (r == 0) {
        return COGO_ETIMEDOUT;
    }
    if (events_out) {
        *events_out = p.revents & (events | POLLERR | POLLHUP | POLLNVAL);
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
    pthread_mutex_lock(&s_install_mu);
    rr = reactor_start_locked();
    pthread_mutex_unlock(&s_install_mu);
    if (rr != COGO_OK) {
        cogo_set_last_error("netio: reactor failed to start");
        return COGO_ERROR;
    }

    fd_waiter w;
    memset(&w, 0, sizeof(w));
    w.tok = cogo_self_token();
    w.events = events; /* consumed by the stale-fire guard in finish */

    /* Arm: claim the fd's single waiter slot, then make epoll watch. */
    pthread_mutex_lock(&s_fdmu);
    if (s_wait[fd] || s_watch[fd].cb) {
        pthread_mutex_unlock(&s_fdmu);
        cogo_set_last_error("fd_wait: another coroutine waits on this fd");
        return COGO_EBUSY;
    }
    s_wait[fd] = &w;
    pthread_mutex_unlock(&s_fdmu);

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = (uint32_t)ev_to_epoll(events);
    ev.data.ptr = (void *)(intptr_t)fd;
    const char *ctl_err = NULL;
    int repfd = s_reactors[fd_reactor_index(fd)].epfd;
    if (epoll_ctl(repfd, EPOLL_CTL_MOD, fd, &ev) < 0) {
        if (errno == ENOENT) {
            if (epoll_ctl(repfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
                ctl_err = strerror(errno);
            }
        } else {
            ctl_err = strerror(errno);
        }
    }
    if (ctl_err) {
        pthread_mutex_lock(&s_fdmu);
        s_wait[fd] = NULL;
        pthread_mutex_unlock(&s_fdmu);
        cogo_set_last_error("fd_wait: epoll_ctl failed");
        return COGO_ERROR;
    }

    /* Park. OK = reactor or cancel woke us; ETIMEDOUT = deadline. */
    cogo_result r = cogo_suspend_until(deadline_us, NULL);

    pthread_mutex_lock(&s_fdmu);
    int fired = w.fired;
    int ev_out = w.events_out;
    int canceled = w.canceled;
    /* Timeout path: we own the slot still. Cancelled-by-close path sets
     * w.canceled but the close already freed the slot. */
    if (!fired && !canceled) {
        s_wait[fd] = NULL;
        /* disarm so a stale event cannot wake a future waiter */
        memset(&ev, 0, sizeof(ev));
        epoll_ctl(s_reactors[fd_reactor_index(fd)].epfd, EPOLL_CTL_DEL, fd,
                  &ev);
    }
    pthread_mutex_unlock(&s_fdmu);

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
    /* Do NOT read SO_ERROR here: getsockopt(SO_ERROR) clears the pending
     * socket error, so the next syscall would lose the real reason.  The
     * header promises ERROR/HUP are left for the syscall to report. */
    return cogo_fd_wait(fd, COGO_EV_READ | COGO_EV_ERROR | COGO_EV_HUP,
                        deadline_us, NULL);
}

COGO_EXPORT cogo_result cogo_fd_wait_writable(int fd, cogo_us deadline_us) {
    return cogo_fd_wait(fd, COGO_EV_WRITE | COGO_EV_ERROR | COGO_EV_HUP,
                        deadline_us, NULL);
}

/* [ANY] Add a callback watch on the shared reactor. Starts the reactor if
 * needed; rejects fds already parked in cogo_fd_wait() or watched (EBUSY).
 * The callback runs on the reactor thread outside s_fdmu and owns draining
 * the fd's source until cogo_fd_watch_del(). See netio.h for the contract. */
COGO_EXPORT cogo_result cogo_fd_watch_add(int fd, int events,
                                          cogo_fd_watch_fn cb, void *ctx) {
    if (!fd_ok(fd) || events == 0 || !cb) {
        return COGO_EINVAL;
    }
    cogo_result rr;
    pthread_mutex_lock(&s_install_mu);
    rr = reactor_start_locked();
    pthread_mutex_unlock(&s_install_mu);
    if (rr != COGO_OK) {
        cogo_set_last_error("netio: reactor failed to start");
        return COGO_ERROR;
    }
    pthread_mutex_lock(&s_fdmu);
    if (s_wait[fd] || s_watch[fd].cb) {
        pthread_mutex_unlock(&s_fdmu);
        cogo_set_last_error("fd_watch: fd already watched or waited");
        return COGO_EBUSY;
    }
    s_watch[fd].cb = cb;
    s_watch[fd].ctx = ctx;
    s_watch[fd].events = events;
    pthread_mutex_unlock(&s_fdmu);
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = (uint32_t)ev_to_epoll(events);
    ev.data.ptr = (void *)(intptr_t)fd;
    int repfd = s_reactors[fd_reactor_index(fd)].epfd;
    int crc = epoll_ctl(repfd, EPOLL_CTL_MOD, fd, &ev);
    if (crc < 0 && errno == ENOENT) {
        crc = epoll_ctl(repfd, EPOLL_CTL_ADD, fd, &ev);
    }
    if (crc < 0) {
        pthread_mutex_lock(&s_fdmu);
        memset(&s_watch[fd], 0, sizeof(s_watch[fd]));
        pthread_mutex_unlock(&s_fdmu);
        cogo_set_last_error("fd_watch: epoll_ctl failed");
        return COGO_ERROR;
    }
    return COGO_OK;
}

/* [ANY] Remove the callback watch and its epoll registration. Safe from the
 * callback itself; a delivery already copied by the reactor may still run. */
COGO_EXPORT cogo_result cogo_fd_watch_del(int fd) {
    if (!fd_ok(fd)) {
        return COGO_EINVAL;
    }
    pthread_mutex_lock(&s_fdmu);
    memset(&s_watch[fd], 0, sizeof(s_watch[fd]));
    pthread_mutex_unlock(&s_fdmu);
    if (atomic_load(&s_reactor_on)) {
        epoll_ctl(s_reactors[fd_reactor_index(fd)].epfd, EPOLL_CTL_DEL, fd,
                  NULL);
    }
    return COGO_OK;
}

/* ---------------------------------------------------------------- */
/* 4. explicit socket API                                            */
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
    pthread_mutex_lock(&s_fdmu);
    cogo_us to = fd_timeout_get(&s_fd[fd], send);
    pthread_mutex_unlock(&s_fdmu);
    /* table stores a DURATION; fd_wait takes an ABSOLUTE deadline */
    return (to == COGO_NO_DEADLINE) ? COGO_NO_DEADLINE
                                    : cogo_deadline_add_us(cogo_now_us(), to);
}

/* The one loop behind net_read/write/recv/send/sendto/recvfrom: run the
 * orig syscall; EINTR -> canceled?(-1,EINTR):retry; EAGAIN -> fd_wait on
 * the reactor (honoring per-fd timeouts) then retry; ERR/HUP re-run the
 * syscall so the real errno surfaces. */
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
                                   ? orig_recvfrom(fd, buf, n, flags, addr,
                                                   alen)
                                   : orig_read(fd, buf, n))
                            : (flags || addr ? orig_sendto(fd, buf, n, flags,
                                                           addr,
                                                           alen ? *alen : 0)
                                             : orig_write(fd, buf, n));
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
        cogo_result wr =
            cogo_fd_wait(fd, interest, dl, &ev);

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
        /* OK: loop and retry the syscall; ERR/HUP makes the syscall itself
         * report the real failure. */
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
    /* copy-in the length, then pass the value (sendto takes it by value) */
    socklen_t dl = dst_len;
    return rw_generic(fd, (void *)buf, n, flags, (struct sockaddr *)dst, &dl,
                      1, 1);
}

/* msg variant of rw_generic: same reactor loop, msghdr syscalls. */
static ssize_t msg_generic(int fd, struct msghdr *msg, int flags, int send) {
    for (;;) {
        ssize_t r = send ? orig_sendmsg(fd, msg, flags)
                         : orig_recvmsg(fd, msg, flags);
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
        int interest = send ? (COGO_EV_WRITE | COGO_EV_ERROR | COGO_EV_HUP)
                            : (COGO_EV_READ | COGO_EV_ERROR | COGO_EV_HUP);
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

COGO_EXPORT ssize_t cogo_net_recvmsg(int fd, struct msghdr *msg, int flags) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    return msg_generic(fd, msg, flags, 0);
}
COGO_EXPORT ssize_t cogo_net_sendmsg(int fd, const struct msghdr *msg,
                                     int flags) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    /* sendmsg takes the msghdr by value; the kernel does not write it. */
    return msg_generic(fd, (struct msghdr *)(uintptr_t)msg, flags, 1);
}

COGO_EXPORT int cogo_net_accept(int fd, struct sockaddr *addr,
                                socklen_t *len) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    for (;;) {
        int cfd = orig_accept(fd, addr, len);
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
            return -1; /* ECANCELED: errno left at EINTR by fd_wait? set it */
        }
    }
}

COGO_EXPORT int cogo_net_connect(int fd, const struct sockaddr *addr,
                                 socklen_t len) {
    if (!fd_ok(fd)) {
        errno = EINVAL;
        return -1;
    }
    /* require non-blocking fd for the connect itself */
    int nb = cogo_fd_is_nonblocking(fd);
    if (!nb && cogo_fd_set_nonblocking(fd, 1) != COGO_OK) {
        return -1;
    }
    int r = orig_connect(fd, addr, len);
    if (r == 0) {
        return 0;
    }
    if (errno != EINPROGRESS) {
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
    (void)syscall(__NR_getsockopt, fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr) {
        errno = soerr;
        return -1;
    }
    return 0;
}

COGO_EXPORT int cogo_net_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (!cogo_in_coroutine()) {
        return orig_poll(fds, nfds, timeout_ms);
    }
    /* v0.1: poll over N fds = wait on the first fd that has interest.
     * Full N-fd reactor support lands with the multi-wait milestone;
     * callers needing N-fd waits today use cogo_net_epoll_wait or the
     * explicit per-fd waits. */
    int any = 0;
    for (nfds_t i = 0; i < nfds; i++) {
        if (fds[i].fd >= 0 && fds[i].events != 0) {
            any = 1;
            break;
        }
    }
    if (!any) {
        /* POSIX poll sleeps for the timeout even with no positive fd. */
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
        /* fast path: anything already ready? */
        int r = orig_poll(fds, nfds, 0);
        if (r != 0) {
            return r; /* includes error/timeout-free readiness */
        }
        if (dl != COGO_NO_DEADLINE && cogo_now_us() >= dl) {
            return 0;
        }
        /* wait on each fd with interest until one fires or timeout */
        cogo_result wr = COGO_ETIMEDOUT;
        for (nfds_t i = 0; i < nfds; i++) {
            if (fds[i].fd < 0 || fds[i].events == 0) {
                continue;
            }
            int ev = 0;
            wr = cogo_fd_wait(fds[i].fd, (int)fds[i].events, dl, &ev);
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
        r = orig_poll(fds, nfds, 0);
        return r;
    }
}

COGO_EXPORT int cogo_net_epoll_wait(int epfd, struct epoll_event *events,
                                    int maxevents, int timeout_ms) {
    if (!cogo_in_coroutine()) {
        return (int)syscall(__NR_epoll_pwait, epfd, events, maxevents,
                            timeout_ms, NULL);
    }
    cogo_result rr;
    pthread_mutex_lock(&s_install_mu);
    rr = reactor_start_locked();
    pthread_mutex_unlock(&s_install_mu);
    if (rr != COGO_OK) {
        errno = EIO;
        return -1;
    }
    /* Park this coroutine on the epfd itself (epoll-in-epoll is legal).
     * Arm it for READ, wait, then let the caller drain the real events. */
    cogo_us dl = (timeout_ms < 0) ? COGO_NO_DEADLINE
                                  : cogo_deadline_add_ms(cogo_now_us(), timeout_ms);
    cogo_result wr =
        cogo_fd_wait(epfd, COGO_EV_READ | COGO_EV_ERROR, dl, NULL);
    if (wr == COGO_ETIMEDOUT) {
        return 0;
    }
    if (wr != COGO_OK) {
        errno = EINTR;
        return -1;
    }
    int n = (int)syscall(__NR_epoll_pwait, epfd, events, maxevents, 0, NULL);
    if (n < 0 && errno == EAGAIN) {
        n = 0; /* spurious wake: report "nothing ready" rather than fail */
    }
    return n;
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
    pthread_mutex_lock(&s_fdmu);
    fd_ctx saved = s_fd[fd];
    memset(&s_fd[fd], 0, sizeof(s_fd[fd]));
    memset(&s_watch[fd], 0, sizeof(s_watch[fd]));
    if (s_wait[fd]) {
        /* the number is about to be recycled: wake the waiter with cancel */
        waiter_finish_locked(fd, 0, 0, 1);
    }
    pthread_mutex_unlock(&s_fdmu);
    if (atomic_load(&s_reactor_on)) {
        epoll_ctl(s_reactors[fd_reactor_index(fd)].epfd, EPOLL_CTL_DEL, fd,
                  NULL);
    }
    (void)saved;
    return COGO_OK;
}

/* ---------------------------------------------------------------- */
/* 5. STATIC hook layer                                              */
/* ---------------------------------------------------------------- */

/* The hook table the header exposes, filled at install time. */
static cogo_libc_hooks s_hooks;
static char s_hooks_resolved[2048]; /* describe buffer: what got hooked */

#define HOOK_SYS(name, params, args, rawcall)                                 \
    static ssize_t h_##name params {                                          \
        if (net_hook_active() && fd_registered(fd) &&                 \
            cogo_in_coroutine()) {                                            \
            return cogo_net_##name args;                                      \
        }                                                                     \
        return orig_##name args;                                              \
    }

#if defined(COGO_HAVE_FS_URING)
/* file_fd_hooked - 1 when fd is a tracked regular file and the caller is a
 * coroutine with the FILE target active.  Boundary: pure lookup; does not
 * check whether the fd is still open (close() untracks before closing). */
static int file_fd_hooked(int fd) {
    return file_hook_active() && cogo_in_coroutine() &&
           cogo_fs_uring_tracked(fd);
}

/* file_hook_result - translate a backend negative errno into -1/errno,
 * or return the transferred byte count.  Boundary: rc == 0 means res >= 0. */
static ssize_t file_hook_result(int rc, ssize_t res) {
    if (rc == 0) {
        return res;
    }
    errno = -rc;
    return -1;
}

/* file_open_hook - openat path for open/open64/openat/openat64.  Always
 * executes the raw openat syscall; only a successful open of a regular file
 * from inside a coroutine while the FILE target is active is tracked. */
static int file_open_hook(int dirfd, const char *path, int flags,
                          mode_t mode) {
    int fd = raw_openat4(dirfd, path, flags, mode);
    if (fd >= 0 && file_hook_active() && cogo_in_coroutine()) {
        (void)cogo_fs_uring_track_fd(fd, flags);
    }
    return fd;
}

/* file_pread_hook / file_pwrite_hook - [CORO] async pread/pwrite for tracked
 * regular files; returns 1 if handled (with *out_res and -1/errno on error),
 * 0 when the caller should use the raw path.  Negative offsets are rejected
 * before they can alias UINT64_MAX (the "current file offset" sentinel). */
static int file_pread_hook(int fd, void *buf, size_t n, off_t off,
                           ssize_t *out_res) {
    if (!file_fd_hooked(fd)) {
        return 0;
    }
    if (off < 0) {
        errno = EINVAL;
        *out_res = -1;
        return 1;
    }
    ssize_t res = 0;
    int rc = cogo_fs_uring_pread_fd(fd, buf, n, (uint64_t)off, &res);
    *out_res = file_hook_result(rc, res);
    return 1;
}
static int file_pwrite_hook(int fd, const void *buf, size_t n, off_t off,
                            ssize_t *out_res) {
    if (!file_fd_hooked(fd)) {
        return 0;
    }
    if (off < 0) {
        errno = EINVAL;
        *out_res = -1;
        return 1;
    }
    ssize_t res = 0;
    int rc = cogo_fs_uring_pwrite_fd(fd, buf, n, (uint64_t)off, &res);
    *out_res = file_hook_result(rc, res);
    return 1;
}

/* open/open64/openat/openat64: libc-shaped entry points.  Hooked open files
 * become tracked only inside a coroutine with FILE installed; all other
 * opens (main thread, pre-install, special files) behave exactly like libc.
 * Boundary: mode is read only when O_CREAT or O_TMPFILE is present. */
static mode_t open_mode_arg(int flags, va_list ap) {
    if (flags & O_CREAT) {
        return (mode_t)va_arg(ap, int);
    }
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) {
        return (mode_t)va_arg(ap, int);
    }
#endif
    return 0;
}
COGO_EXPORT int open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    mode_t mode = open_mode_arg(flags, ap);
    va_end(ap);
    return file_open_hook(AT_FDCWD, path, flags, mode);
}
COGO_EXPORT int open64(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    mode_t mode = open_mode_arg(flags, ap);
    va_end(ap);
    return file_open_hook(AT_FDCWD, path, flags, mode);
}
COGO_EXPORT int openat(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    mode_t mode = open_mode_arg(flags, ap);
    va_end(ap);
    return file_open_hook(dirfd, path, flags, mode);
}
COGO_EXPORT int openat64(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    mode_t mode = open_mode_arg(flags, ap);
    va_end(ap);
    return file_open_hook(dirfd, path, flags, mode);
}
COGO_EXPORT int creat(const char *path, mode_t mode) {
    return file_open_hook(AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}
/* FORTIFY_SOURCE wrappers: fortified callers bind __open_2/__open64_2 and
 * __openat_2/__openat64_2 instead of open/openat. */
COGO_EXPORT int __open_2(const char *path, int flags) {
    return file_open_hook(AT_FDCWD, path, flags, 0);
}
COGO_EXPORT int __open64_2(const char *path, int flags) {
    return file_open_hook(AT_FDCWD, path, flags, 0);
}
COGO_EXPORT int __openat_2(int dirfd, const char *path, int flags) {
    return file_open_hook(dirfd, path, flags, 0);
}
COGO_EXPORT int __openat64_2(int dirfd, const char *path, int flags) {
    return file_open_hook(dirfd, path, flags, 0);
}

/* pread/pread64/pwrite/pwrite64: [CORO] tracked regular files go through
 * io_uring; everything else uses the raw syscall.  pread does not change the
 * file offset, pwrite likewise. */
COGO_EXPORT ssize_t pread(int fd, void *buf, size_t n, off_t off) {
    ssize_t res = 0;
    if (file_pread_hook(fd, buf, n, off, &res)) return res;
    return raw_pread64(fd, buf, n, off);
}
COGO_EXPORT ssize_t pread64(int fd, void *buf, size_t n, off64_t off) {
    ssize_t res = 0;
    if (file_pread_hook(fd, buf, n, (off_t)off, &res)) return res;
    return raw_pread64(fd, buf, n, (off_t)off);
}
COGO_EXPORT ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) {
    ssize_t res = 0;
    if (file_pwrite_hook(fd, buf, n, off, &res)) return res;
    return raw_pwrite64(fd, buf, n, off);
}
COGO_EXPORT ssize_t pwrite64(int fd, const void *buf, size_t n, off64_t off) {
    ssize_t res = 0;
    if (file_pwrite_hook(fd, buf, n, (off_t)off, &res)) return res;
    return raw_pwrite64(fd, buf, n, (off_t)off);
}
#endif /* __linux__ */

/* read/write/recv/send: redirect to the coroutine API for managed fds. */
COGO_EXPORT ssize_t read(int fd, void *buf, size_t n) {
#if defined(COGO_HAVE_FS_URING)
    if (file_fd_hooked(fd)) {
        ssize_t res = 0;
        int rc = cogo_fs_uring_pread_fd(fd, buf, n, UINT64_MAX, &res);
        return file_hook_result(rc, res);
    }
#endif
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_read(fd, buf, n);
    }
    return orig_read(fd, buf, n);
}
COGO_EXPORT ssize_t write(int fd, const void *buf, size_t n) {
#if defined(COGO_HAVE_FS_URING)
    if (file_fd_hooked(fd)) {
        ssize_t res = 0;
        int rc = cogo_fs_uring_pwrite_fd(fd, buf, n, UINT64_MAX, &res);
        return file_hook_result(rc, res);
    }
#endif
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_write(fd, buf, n);
    }
    return orig_write(fd, buf, n);
}
COGO_EXPORT ssize_t recv(int fd, void *buf, size_t n, int flags) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_recv(fd, buf, n, flags);
    }
    return orig_recvfrom(fd, buf, n, flags, NULL, NULL);
}
COGO_EXPORT ssize_t send(int fd, const void *buf, size_t n, int flags) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_send(fd, buf, n, flags);
    }
    return orig_sendto(fd, buf, n, flags, NULL, 0);
}
COGO_EXPORT ssize_t recvfrom(int fd, void *buf, size_t n, int flags,
                             struct sockaddr *src, socklen_t *slen) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_recvfrom(fd, buf, n, flags, src, slen);
    }
    return orig_recvfrom(fd, buf, n, flags, src, slen);
}
COGO_EXPORT ssize_t sendto(int fd, const void *buf, size_t n, int flags,
                           const struct sockaddr *dst, socklen_t dlen) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_sendto(fd, buf, n, flags, dst, dlen);
    }
    return orig_sendto(fd, buf, n, flags, dst, dlen);
}
COGO_EXPORT ssize_t recvmsg(int fd, struct msghdr *msg, int flags) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_recvmsg(fd, msg, flags);
    }
    return orig_recvmsg(fd, msg, flags);
}
COGO_EXPORT ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_sendmsg(fd, msg, flags);
    }
    return orig_sendmsg(fd, msg, flags);
}
#if !defined(__BIONIC__)
/* bionic exports no __new_fclose / __gethostbyname*_r aliases, so there is
 * no original to reach from a same-named wrapper: these hooks stay
 * unapplied on Android (table slots NULL) and the calls go straight to
 * bionic. glibc resolves the aliases weakly; when absent (musl etc.) the
 * table stays NULL there too. */
/* Hooked via the weak-extern __new_fclose alias — but that alias is
 * GLIBC_PRIVATE and does not resolve from executables on current glibc
 * (2.43: binds nil; bionic/musl never had it). A same-named wrapper with
 * no reachable original would jump to 0, so the wrapper is emitted only
 * when COGO_HOOK_FCLOSE=1 (config.h; verify the alias first). With the
 * default 0 the slot stays NULL and in-binary fclose calls reach real
 * libc directly. */
#if COGO_ENABLE_LIBC_HOOK && COGO_HOOK_FCLOSE
COGO_EXPORT int fclose(FILE *fp) {
    if (net_hook_active()) {
        /* glibc declares fp nonnull; fclose(NULL) is UB there too. */
        int fd = fileno(fp);
        if (fd_ok(fd)) {
            cogo_fd_on_close(fd); /* detach before close, mirrors close() */
        }
    }
    return __new_fclose(fp);
}
#endif /* COGO_ENABLE_LIBC_HOOK && COGO_HOOK_FCLOSE */

/* DNS: the resolver cannot be parked on the reactor (no fd), and glibc's
 * resolver is not re-entrant. libgo's answer is a process-wide CoMutex
 * (g_dns_mtx) around every resolver call; same semantics here with a
 * cogo_mutex - coroutines park on it, OS threads block, and re-entry is
 * impossible. Works for OS threads and coroutines alike, installed or not
 * (the wrapper is compiled in either way; serializing unconditionally is
 * the safer default). */
static cogo_mutex s_dns_mu; /* BSS-zero blob; sync layer lazy-inits */

COGO_EXPORT int gethostbyname_r(const char *name, struct hostent *ret,
                                char *buf, size_t buflen,
                                struct hostent **result, int *h_errnop) {
    if (!__gethostbyname_r) {
        errno = ENOSYS;
        return -1;
    }
    if (cogo_mutex_lock(&s_dns_mu) != COGO_OK) {
        errno = EINTR;
        return -1;
    }
    int r = __gethostbyname_r(name, ret, buf, buflen, result, h_errnop);
    (void)cogo_mutex_unlock(&s_dns_mu);
    return r;
}
COGO_EXPORT int gethostbyname2_r(const char *name, int af, struct hostent *ret,
                                 char *buf, size_t buflen,
                                 struct hostent **result, int *h_errnop) {
    if (!__gethostbyname2_r) {
        errno = ENOSYS;
        return -1;
    }
    if (cogo_mutex_lock(&s_dns_mu) != COGO_OK) {
        errno = EINTR;
        return -1;
    }
    int r = __gethostbyname2_r(name, af, ret, buf, buflen, result, h_errnop);
    (void)cogo_mutex_unlock(&s_dns_mu);
    return r;
}
COGO_EXPORT int gethostbyaddr_r(const void *addr, socklen_t len, int af,
                                struct hostent *ret, char *buf, size_t buflen,
                                struct hostent **result, int *h_errnop) {
    if (!__gethostbyaddr_r) {
        errno = ENOSYS;
        return -1;
    }
    if (cogo_mutex_lock(&s_dns_mu) != COGO_OK) {
        errno = EINTR;
        return -1;
    }
    int r = __gethostbyaddr_r(addr, len, af, ret, buf, buflen, result,
                              h_errnop);
    (void)cogo_mutex_unlock(&s_dns_mu);
    return r;
}
#endif /* !__BIONIC__ */
COGO_EXPORT ssize_t readv(int fd, const struct iovec *iov, int cnt) {
    /* v0.1: vector calls pass through single-buffer path when iovcnt==1 */
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine() && cnt == 1) {
        return cogo_net_read(fd, iov[0].iov_base, iov[0].iov_len);
    }
    return orig_readv(fd, iov, cnt);
}
COGO_EXPORT ssize_t writev(int fd, const struct iovec *iov, int cnt) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine() && cnt == 1) {
        return cogo_net_write(fd, iov[0].iov_base, iov[0].iov_len);
    }
    return orig_writev(fd, iov, cnt);
}

COGO_EXPORT int poll(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (net_hook_active() && cogo_in_coroutine()) {
        int managed = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            if (fds[i].fd >= 0 && fd_registered(fds[i].fd)) {
                managed = 1;
                break;
            }
        }
        if (managed) {
            return cogo_net_poll(fds, nfds, timeout_ms);
        }
    }
    return orig_poll(fds, nfds, timeout_ms);
}

/* FORTIFY_SOURCE wrappers.
 *
 * gcc -D_FORTIFY_SOURCE>=2 (Ubuntu default at -O1+) rewrites a caller's
 * read/recv/recvfrom/poll into __read_chk/__recv_chk/__recvfrom_chk/__poll_chk
 * whenever the buffer size is known at compile time. Those are DIFFERENT
 * symbols: without definitions here a fortified caller binds straight to
 * libc, bypassing every hook -- the syscall returns raw EAGAIN, nothing
 * parks, and reads of the hook table still say "on". This exact gap is what
 * looked like "hook recv/send dead on static link" (2026-12-11 issue).
 *
 * glibc's inline checks (n <= buflen, fdslen >= nfds) already ran before we
 * are called, so the extra size parameters are dropped here and each wrapper
 * forwards to the same-name hook above, whose 3-condition dispatch decides
 * between the coroutine API and the original. glibc does not fortify
 * send/sendto/recvmsg/sendmsg, and ppoll has no hook, so those need none. */
COGO_EXPORT ssize_t __read_chk(int fd, void *buf, size_t n, size_t buflen) {
    (void)buflen;
    return read(fd, buf, n);
}
COGO_EXPORT ssize_t __recv_chk(int fd, void *buf, size_t n, size_t buflen,
                               int flags) {
    (void)buflen;
    return recv(fd, buf, n, flags);
}
COGO_EXPORT ssize_t __recvfrom_chk(int fd, void *buf, size_t n, size_t buflen,
                                   int flags, struct sockaddr *src,
                                   socklen_t *slen) {
    (void)buflen;
    return recvfrom(fd, buf, n, flags, src, slen);
}
COGO_EXPORT int __poll_chk(struct pollfd *fds, nfds_t nfds, int timeout_ms,
                           size_t fdslen) {
    (void)fdslen;
    return poll(fds, nfds, timeout_ms);
}
COGO_EXPORT int __ppoll_chk(struct pollfd *fds, nfds_t nfds,
                            const struct timespec *tmo, const sigset_t *ss,
                            size_t fdslen) {
    /* no coroutine path for ppoll (sigmask); forward raw like unhooked calls */
    (void)fdslen;
    return ppoll(fds, nfds, tmo, ss);
}
COGO_EXPORT int select(int nfds, fd_set *r, fd_set *w, fd_set *e,
                       struct timeval *tv) {
    /* v0.1: select passes through (callers should use poll/epoll);
     * hooked but not redirected so the hook table stays complete. */
    return raw_select(nfds, r, w, e, tv);
}
COGO_EXPORT int accept(int fd, struct sockaddr *addr, socklen_t *len) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_accept(fd, addr, len);
    }
    return orig_accept(fd, addr, len);
}
COGO_EXPORT int connect(int fd, const struct sockaddr *addr, socklen_t len) {
    if (net_hook_active() && fd_registered(fd) &&
        cogo_in_coroutine()) {
        return cogo_net_connect(fd, addr, len);
    }
    return orig_connect(fd, addr, len);
}
COGO_EXPORT int close(int fd) {
#if defined(COGO_HAVE_FS_URING)
    cogo_fs_uring_untrack_fd(fd);
#endif
    if (net_hook_active() && fd_ok(fd)) {
        cogo_fd_on_close(fd);
    }
    return orig_close(fd);
}
COGO_EXPORT int socket(int dom, int type, int proto) {
    int fd = orig_socket(dom, type, proto);
    if (fd >= 0 && net_hook_active() && fd_ok(fd)) {
        cogo_fd_register(fd);
        cogo_fd_set_nonblocking(fd, 1);
    }
    return fd;
}
COGO_EXPORT int socketpair(int dom, int type, int proto, int sv[2]) {
    int r = orig_socketpair(dom, type, proto, sv);
    if (r == 0 && net_hook_active()) {
        for (int i = 0; i < 2; i++) {
            if (fd_ok(sv[i])) {
                cogo_fd_register(sv[i]);
                cogo_fd_set_nonblocking(sv[i], 1);
            }
        }
    }
    return r;
}
COGO_EXPORT int pipe(int fds[2]) {
    int r = orig_pipe(fds);
    if (r == 0 && net_hook_active()) {
        for (int i = 0; i < 2; i++) {
            if (fd_ok(fds[i])) {
                cogo_fd_register(fds[i]);
                cogo_fd_set_nonblocking(fds[i], 1);
            }
        }
    }
    return r;
}
COGO_EXPORT int dup(int fd) {
    int nfd = orig_dup(fd);
    if (nfd >= 0 && net_hook_active() && fd_ok(nfd)) {
        cogo_fd_register(nfd);
        cogo_fd_set_nonblocking(nfd, 1);
    }
    return nfd;
}
COGO_EXPORT int dup2(int oldfd, int newfd) {
    int r = orig_dup2(oldfd, newfd);
    if (r >= 0 && net_hook_active() && fd_ok(newfd)) {
        cogo_fd_register(newfd);
        cogo_fd_set_nonblocking(newfd, 1);
    }
    return r;
}
COGO_EXPORT int fcntl(int fd, int cmd, ...) {
    /* fcntl stays raw; O_NONBLOCK toggles are the caller's business and
     * cogo_fd_is_nonblocking reads the real state when it needs it.
     * Commands with no third argument must not pop a va_arg (UB). */
    switch (cmd) {
    case F_GETFD:
    case F_GETFL:
    case F_GETOWN:
#ifdef F_GETSIG
    case F_GETSIG:
#endif
#ifdef F_GETLEASE
    case F_GETLEASE:
#endif
#ifdef F_GETPIPE_SZ
    case F_GETPIPE_SZ:
#endif
#ifdef F_GET_SEALS
    case F_GET_SEALS:
#endif
        return orig_fcntl(fd, cmd, 0);
    default:
        break;
    }
    va_list ap;
    va_start(ap, cmd);
    long arg = va_arg(ap, long);
    va_end(ap);
    return orig_fcntl(fd, cmd, arg);
}
COGO_EXPORT int getsockopt(int fd, int lvl, int opt, void *v, socklen_t *l) {
    return (int)syscall(__NR_getsockopt, fd, lvl, opt, v, l);
}
COGO_EXPORT int setsockopt(int fd, int lvl, int opt, const void *v, socklen_t l) {
    return (int)syscall(__NR_setsockopt, fd, lvl, opt, v, l);
}
COGO_EXPORT int usleep(unsigned int us) {
    if (net_hook_active() && cogo_in_coroutine()) {
        return (int)cogo_sleep_us((cogo_us)us);
    }
    return orig_usleep(us);
}
COGO_EXPORT int nanosleep(const struct timespec *req, struct timespec *rem) {
    if (net_hook_active() && cogo_in_coroutine()) {
        if (!req || req->tv_sec < 0 || req->tv_nsec < 0 ||
            req->tv_nsec >= 1000000000L) {
            errno = EINVAL;
            return -1;
        }
        cogo_us sec = (cogo_us)req->tv_sec;
        cogo_us nsec_us = (cogo_us)req->tv_nsec / 1000u;
        cogo_us total;
        if (sec > (COGO_NO_DEADLINE - 1 - nsec_us) / 1000000) {
            total = COGO_NO_DEADLINE - 1; /* saturate, do not overflow */
        } else {
            total = sec * 1000000u + nsec_us;
        }
        cogo_us start = cogo_now_us();
        cogo_result r = cogo_sleep_us(total);
        if (r != COGO_OK) {
            if (rem) {
                cogo_us elapsed = cogo_now_us() - start;
                cogo_us left = (total > elapsed) ? total - elapsed : 0;
                rem->tv_sec = (time_t)(left / 1000000);
                rem->tv_nsec = (long)((left % 1000000) * 1000);
            }
            errno = EINTR;
            return -1;
        }
        return 0;
    }
    return orig_nanosleep(req, rem);
}
COGO_EXPORT unsigned int sleep(unsigned int sec) {
    if (net_hook_active() && cogo_in_coroutine()) {
        (void)cogo_sleep_us((cogo_us)sec * 1000000u);
        return 0;
    }
    return orig_sleep(sec);
}
#if defined(__BIONIC__) || defined(__ANDROID__)
/* bionic declares ioctl(int, int, ...); a different-arity redefinition
 * trips clang's overloadable checks. Match the libc declaration. */
COGO_EXPORT int ioctl(int fd, int req, ...) {
#else
COGO_EXPORT int ioctl(int fd, unsigned long req, ...) {
#endif
    switch (req) {
#ifdef FIOCLEX
    case FIOCLEX:
#endif
#ifdef FIONCLEX
    case FIONCLEX:
#endif
#ifdef TIOCEXCL
    case TIOCEXCL:
#endif
#ifdef TIOCNXCL
    case TIOCNXCL:
#endif
#ifdef TIOCNOTTY
    case TIOCNOTTY:
#endif
        return (int)syscall(__NR_ioctl, fd, req, 0);
    default:
        break;
    }
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return (int)syscall(__NR_ioctl, fd, req, arg);
}
COGO_EXPORT int dup3(int oldfd, int newfd, int flags) {
    int r = (int)syscall(__NR_dup3, oldfd, newfd, flags);
    if (r >= 0 && net_hook_active() && fd_ok(newfd)) {
        cogo_fd_register(newfd);
        cogo_fd_set_nonblocking(newfd, 1);
    }
    return r;
}
COGO_EXPORT int pipe2(int fds[2], int flags) {
    int r = (int)syscall(__NR_pipe2, fds, flags);
    if (r == 0 && net_hook_active()) {
        for (int i = 0; i < 2; i++) {
            if (fd_ok(fds[i])) {
                cogo_fd_register(fds[i]);
                cogo_fd_set_nonblocking(fds[i], 1);
            }
        }
    }
    return r;
}

COGO_EXPORT cogo_result cogo_netio_get_hooks(cogo_libc_hooks *out) {
    if (!out) {
        return COGO_EINVAL;
    }
    *out = s_hooks;
    return COGO_OK;
}

/* grep-style helper for cogo_netio_hook_active (kept as a function so the
 * caller reads as intent, not a bare strcmp). */
static int name_matches(const char *name, const char *cand) {
    return strcmp(name, cand) == 0;
}

COGO_EXPORT int cogo_netio_hook_active(const char *name) {
    if (!name || !hook_any_active()) {
        return 0;
    }
#if defined(COGO_HAVE_FS_URING)
    if (file_hook_active() &&
        (name_matches(name, "open") || name_matches(name, "open64") ||
         name_matches(name, "openat") || name_matches(name, "openat64") ||
         name_matches(name, "creat") || name_matches(name, "pread") ||
         name_matches(name, "pread64") || name_matches(name, "pwrite") ||
         name_matches(name, "pwrite64") || name_matches(name, "read") ||
         name_matches(name, "write") || name_matches(name, "file"))) {
        return 1;
    }
#endif
    if (name_matches(name, "read")) {
        return s_hooks.read != NULL;
    }
    if (name_matches(name, "write")) {
        return s_hooks.write != NULL;
    }
    if (name_matches(name, "recv")) {
        return s_hooks.recv != NULL;
    }
    if (name_matches(name, "send")) {
        return s_hooks.send != NULL;
    }
    if (name_matches(name, "poll")) {
        return s_hooks.poll != NULL;
    }
    if (name_matches(name, "close")) {
        return s_hooks.close != NULL;
    }
    if (name_matches(name, "socket")) {
        return s_hooks.socket != NULL;
    }
    if (name_matches(name, "usleep")) {
        return s_hooks.usleep != NULL;
    }
    if (name_matches(name, "nanosleep")) {
        return s_hooks.nanosleep != NULL;
    }
    if (name_matches(name, "recvmsg")) {
        return s_hooks.recvmsg != NULL;
    }
    if (name_matches(name, "sendmsg")) {
        return s_hooks.sendmsg != NULL;
    }
    if (name_matches(name, "fclose")) {
        return s_hooks.fclose != NULL;
    }
    if (name_matches(name, "gethostbyname_r") ||
        name_matches(name, "gethostbyname2_r") ||
        name_matches(name, "gethostbyaddr_r")) {
        /* all three share the DNS serialization gate */
        return s_hooks.gethostbyname_r != NULL;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* 6. install / describe / uninstall                                 */
/* ---------------------------------------------------------------- */

COGO_EXPORT cogo_result cogo_hook_install(cogo_hook_target target) {
    pthread_mutex_lock(&s_install_mu);
    if (hook_any_active()) {
        pthread_mutex_unlock(&s_install_mu);
        return COGO_OK; /* idempotent */
    }
    if (((unsigned)target & ~(unsigned)(COGO_HOOK_TARGET_NET |
                                       COGO_HOOK_TARGET_FILE)) != 0) {
        cogo_set_last_error("netio: invalid hook target bits");
        pthread_mutex_unlock(&s_install_mu);
        return COGO_EINVAL;
    }
    if (target == COGO_HOOK_TARGET_NONE) {
        s_hook_mode = COGO_HOOK_NONE;
        s_hook_target = COGO_HOOK_TARGET_NONE;
        pthread_mutex_unlock(&s_install_mu);
        return COGO_OK;
    }
    int want_net = ((unsigned)target & (unsigned)COGO_HOOK_TARGET_NET) != 0;
    int want_file = ((unsigned)target & (unsigned)COGO_HOOK_TARGET_FILE) != 0;
#if !defined(COGO_HAVE_FS_URING)
    if (want_file) {
        cogo_set_last_error("netio: file hook unsupported on this platform "
                            "(Linux uses io_uring, Windows IOCP)");
        pthread_mutex_unlock(&s_install_mu);
        return COGO_EUNSUPPORTED;
    }
#else
    if (want_file) {
        int frc = cogo_fs_uring_start();
        if (frc != 0) {
            char msg[160];
            int unsupported = (frc == -ENOSYS || frc == -EOPNOTSUPP ||
                               frc == -EINVAL || frc == -ENOTTY ||
                               frc == -EPERM);
            snprintf(msg, sizeof(msg),
                     "netio: file hook io_uring setup failed: %s",
                     strerror(-frc));
            cogo_set_last_error(msg);
            pthread_mutex_unlock(&s_install_mu);
            return unsupported ? COGO_EUNSUPPORTED : COGO_ERROR;
        }
    }
#endif
    /* The POSIX backend is the STATIC symbol-wrapper layer: wrappers call
     * libc aliases/syscall directly, no RTLD_NEXT involved, so it works for
     * both static and shared links. */

    /* epoll_event_size and reactor_count are install-time: >0 sizes the
     * reactor's event batch / number of reactor threads, 0 keeps defaults. */
    {
        cogo_options opt;
        if (cogo_get_options(&opt) == COGO_OK && opt.epoll_event_size > 0) {
            s_epoll_events = (int)opt.epoll_event_size;
        } else {
            s_epoll_events = 64;
        }
        if (cogo_get_options(&opt) == COGO_OK && opt.reactor_count > 0) {
            int n = opt.reactor_count;
            if (n > COGO_REACTOR_MAX) {
                n = COGO_REACTOR_MAX;
            }
            s_reactor_target = n;
        } else {
            s_reactor_target = 1;
        }
    }

    /* Fill the visible table first (values are what callers see).  A
     * FILE-only install leaves the network table empty so get_hooks() and
     * describe() do not claim socket hooks that were not requested. */
    memset(&s_hooks, 0, sizeof(s_hooks));
    s_missing[0] = '\0';
    s_hooks_resolved[0] = '\0';
    if (want_net) {
    s_hooks.read = read;
    s_hooks.write = write;
    s_hooks.recv = recv;
    s_hooks.send = send;
    s_hooks.recvfrom = recvfrom;
    s_hooks.sendto = sendto;
    s_hooks.recvmsg = recvmsg;
    s_hooks.sendmsg = sendmsg;
    s_hooks.readv = readv;
    s_hooks.writev = writev;
    s_hooks.poll = poll;
    s_hooks.select = select;
    s_hooks.accept = accept;
    s_hooks.connect = connect;
    s_hooks.close = close;
    s_hooks.socket = socket;
    s_hooks.socketpair = socketpair;
    s_hooks.pipe = pipe;
    s_hooks.fcntl = fcntl;
    s_hooks.dup = dup;
    s_hooks.dup2 = dup2;
    s_hooks.getsockopt = getsockopt;
    s_hooks.setsockopt = setsockopt;
    s_hooks.usleep = usleep;
    s_hooks.nanosleep = nanosleep;
    s_hooks.sleep = sleep;
    s_hooks.ioctl = ioctl;
    s_hooks.dup3 = dup3;
    s_hooks.pipe2 = pipe2;
#if !defined(__BIONIC__)
    /* Only applied when the glibc-internal alias actually resolved; a
     * NULL slot means the call goes straight to libc. The fclose slot
     * additionally requires the wrapper to exist (COGO_HOOK_FCLOSE=1):
     * without it there is nothing to install. */
#if COGO_HOOK_FCLOSE
    if (__new_fclose) {
        s_hooks.fclose = fclose;
    }
#endif
    if (__gethostbyname_r) {
        s_hooks.gethostbyname_r = gethostbyname_r;
    }
    if (__gethostbyname2_r) {
        s_hooks.gethostbyname2_r = gethostbyname2_r;
    }
    if (__gethostbyaddr_r) {
        s_hooks.gethostbyaddr_r = gethostbyaddr_r;
    }
#endif

    /* Which libc.a aliases resolved? Weak externs are NULL when absent. */
    char *p = s_hooks_resolved;
    size_t left = sizeof(s_hooks_resolved);
    struct {
        const char *name;
        void *addr;
    } alias[] = {
        { "__read", (void *)__read },           { "__write", (void *)__write },
        { "__readv", (void *)__readv },         { "__writev", (void *)__writev },
        { "__recvfrom", (void *)__recvfrom },   { "__sendto", (void *)__sendto },
        { "__poll", (void *)__poll },           { "__close", (void *)__close },
        { "__accept", (void *)__accept },       { "__connect", (void *)__connect },
        { "__socket", (void *)__socket },       { "__socketpair", (void *)__socketpair },
        { "__pipe", (void *)__pipe },           { "__dup", (void *)__dup },
        { "__dup2", (void *)__dup2 },           { "__nanosleep", (void *)__nanosleep },
        { "__sleep", (void *)__sleep },         { "__usleep", (void *)__usleep },
#if !defined(__BIONIC__)
        { "__new_fclose", (void *)__new_fclose },
        { "__gethostbyname_r", (void *)__gethostbyname_r },
        { "__gethostbyname2_r", (void *)__gethostbyname2_r },
        { "__gethostbyaddr_r", (void *)__gethostbyaddr_r },
#endif
    };
    size_t n_alias = sizeof(alias) / sizeof(alias[0]);
    for (size_t i = 0; i < n_alias; i++) {
        if (alias[i].addr) {
            int w = snprintf(p, left, "%s ", alias[i].name);
            if (w > 0 && (size_t)w < left) {
                p += w;
                left -= (size_t)w;
            }
        } else {
            size_t mlen = strlen(s_missing);
            if (mlen + strlen(alias[i].name) + 2 < sizeof(s_missing)) {
                strcat(s_missing, alias[i].name);
                strcat(s_missing, " ");
            }
        }
    }
    } /* want_net */

    s_hook_mode = COGO_HOOK_STATIC;
    s_hook_target = (int)target;
    atomic_store(&s_installed, 1);

    /* The shared epoll reactor (reactor 0) services net fds, the io_uring
     * ring fd and timerfds.  Start it for FILE-only installs too; attach the
     * ring after it is up so cogo_reactor_source_add() never re-enters
     * reactor_start_locked while s_install_mu is held. */
    cogo_result rr = (want_net || want_file) ? reactor_start_locked()
                                             : COGO_OK;
#if defined(COGO_HAVE_FS_URING)
    if (rr == COGO_OK && want_file) {
        int arc = cogo_fs_uring_attach_reactor();
        if (arc != 0) {
            cogo_set_last_error("netio: file hook ring attach failed");
            rr = COGO_ERROR;
        }
    }
#endif
    if (rr != COGO_OK) {
        /* roll back the FILE ring so a failed install leaves nothing live */
        atomic_store(&s_installed, 0);
        s_hook_mode = COGO_HOOK_NONE;
        s_hook_target = COGO_HOOK_TARGET_NONE;
#if defined(COGO_HAVE_FS_URING)
        if (want_file) {
            cogo_fs_uring_stop();
        }
#endif
        (void)want_net;
    }
    pthread_mutex_unlock(&s_install_mu);
    return rr;
}

COGO_EXPORT cogo_result cogo_netio_describe(char *report, size_t report_size) {
    if (!report || report_size == 0) {
        return COGO_EINVAL;
    }
    pthread_mutex_lock(&s_install_mu);
    int n = snprintf(report, report_size,
                     "cogo netio\n"
                     "  mode: %s\n"
                     "  installed: %s\n"
                     "  reactor: %d thread(s) "
                     "(options.reactor_count/options.epoll_event_size are "
                     "install-time)\n"
                     "  libc aliases resolved: %s\n"
                     "  aliases missing (raw syscall used): %s\n"
                     "  hook table: read=%s write=%s recv=%s send=%s "
                     "poll=%s close=%s\n"
                     "  file hook: %s\n",
                     s_hook_mode == COGO_HOOK_STATIC
                         ? "static"
                         : (s_hook_mode == COGO_HOOK_NONE ? "none"
                                                          : "other"),
                     hook_any_active() ? "yes" : "no",
                     atomic_load(&s_reactor_on)
                         ? atomic_load(&s_reactor_count)
                         : 0,
                     s_hooks_resolved[0] ? s_hooks_resolved : "(none)",
                     s_missing[0] ? s_missing : "(none)",
                     s_hooks.read ? "on" : "off", s_hooks.write ? "on" : "off",
                     s_hooks.recv ? "on" : "off", s_hooks.send ? "on" : "off",
                     s_hooks.poll ? "on" : "off", s_hooks.close ? "on" : "off",
#if defined(COGO_HAVE_FS_URING)
                     file_hook_active() ? "io_uring (on)" : "off"
#else
                     "off"
#endif
                     );
    pthread_mutex_unlock(&s_install_mu);
    if (n < 0 || (size_t)n >= report_size) {
        return COGO_ERROR; /* truncated */
    }
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_netio_uninstall(void) {
    pthread_mutex_lock(&s_install_mu);
#if defined(COGO_HAVE_FS_URING)
    int had_file = ((unsigned)s_hook_target &
                    (unsigned)COGO_HOOK_TARGET_FILE) != 0;
#endif
    atomic_store(&s_installed, 0);
    memset(&s_hooks, 0, sizeof(s_hooks));
    s_hook_mode = COGO_HOOK_NONE;
    s_hook_target = COGO_HOOK_TARGET_NONE;
#if defined(COGO_HAVE_FS_URING)
    if (had_file) {
        cogo_fs_uring_stop();
    }
#endif
    pthread_mutex_unlock(&s_install_mu);
    return COGO_OK;
}

COGO_EXPORT int cogo_netio_is_installed(void) {
    return hook_any_active();
}

COGO_EXPORT int cogo_netio_reactor_count(void) {
    return atomic_load(&s_reactor_on) ? atomic_load(&s_reactor_count) : 0;
}
