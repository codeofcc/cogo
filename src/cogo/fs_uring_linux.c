/*
 * fs_uring_linux.c - raw io_uring file backend for the Linux FILE hook.
 *
 * Design:
 *   - raw io_uring_setup/io_uring_enter syscalls, no liburing dependency and
 *     no dependency on the host's <linux/io_uring.h> (the old arm64 cross
 *     sysroot does not ship it), so x64 and arm64 build from the same file;
 *   - one ring per process, created by
 *     cogo_hook_install(COGO_HOOK_TARGET_FILE) and torn down by uninstall;
 *     the ring fd is serviced by the shared net/epoll reactor (reactor 0),
 *     not a private reactor thread; timer sets' timerfds share the same
 *     reactor;
 *   - each coroutine files one SQE and parks in cogo_suspend_until(); the
 *     reactor drains the CQ and wakes the coroutine with cogo_wakeup_now();
 *   - requests are heap-allocated: if a coroutine is cancelled before its
 *     CQE arrives, it marks the request abandoned and the reactor frees it
 *     when the kernel finally posts the completion (the kernel may still
 *     reference the caller's buffer until then).
 *
 * The reactor thread only drains the CQ ring; submitters own the SQ ring
 * under s.sq_mu, so multiple worker threads and coroutines can share it.
 * Teardown requires no file operation in flight (documented boundary of
 * cogo_netio_uninstall()).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "fs_uring_linux.h"

#include "cogo/cogo.h"
#include "internal.h"
#include "reactor_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#ifndef RWF_NOWAIT
#define RWF_NOWAIT 0x00000008
#endif

#if !defined(__NR_io_uring_setup)
#define __NR_io_uring_setup 425
#endif
#if !defined(__NR_io_uring_enter)
#define __NR_io_uring_enter 426
#endif

#define COGO_URING_OP_READ            22u
#define COGO_URING_OP_WRITE           23u
#define COGO_URING_FEAT_SINGLE_MMAP   1u
#define COGO_URING_OFF_SQ_RING        0ULL
#define COGO_URING_OFF_CQ_RING        0x8000000ULL
#define COGO_URING_OFF_SQES           0x10000000ULL

#define COGO_FS_MAX_FD                4096
#define COGO_FS_TRACK_NONE            0u
#define COGO_FS_TRACK_BUFFERED        1u
#define COGO_FS_TRACK_DIRECT          2u

#define COGO_URING_REQ_INFLIGHT       0
#define COGO_URING_REQ_DONE           1
#define COGO_URING_REQ_ABANDONED      2

/* Minimal UAPI layouts (64-bit Linux).  Kept local because the arm64 glibc
 * 2.27 cross sysroot lacks <linux/io_uring.h>; layouts are asserted below. */
struct cogo_uring_sqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries;
    uint32_t flags, dropped, array, resv1;
    uint64_t resv2;
};

struct cogo_uring_cqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries;
    uint32_t overflow, cqes, flags, resv1;
    uint64_t resv2;
};

struct cogo_uring_params {
    uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle;
    uint32_t features, wq_fd, resv[3];
    struct cogo_uring_sqring_offsets sq_off;
    struct cogo_uring_cqring_offsets cq_off;
};

struct cogo_uring_sqe {
    uint8_t opcode;
    uint8_t flags;
    uint16_t ioprio;
    int32_t fd;
    uint64_t off;
    uint64_t addr;
    uint32_t len;
    uint32_t rw_flags;
    uint64_t user_data;
    uint16_t buf_index;
    uint16_t personality;
    int32_t splice_fd_in;
    uint64_t addr3;
    uint64_t pad2;
};

struct cogo_uring_cqe {
    uint64_t user_data;
    int32_t res;
    uint32_t flags;
};

_Static_assert(sizeof(struct cogo_uring_sqe) == 64, "sqe size");
_Static_assert(sizeof(struct cogo_uring_cqe) == 16, "cqe size");
_Static_assert(sizeof(struct cogo_uring_params) == 120, "params size");

typedef struct cogo_uring_req {
    cogo_suspend_token tok;
    ssize_t res;
    _Atomic int state;
} cogo_uring_req;

typedef struct cogo_uring_state {
    int ring_fd;
    int ring_created; /* 1 between successful setup and release */
    struct cogo_uring_params p;
    void *sq_ring;
    void *cq_ring;
    size_t sq_map_sz;
    size_t cq_map_sz;
    size_t sqes_map_sz;
    struct cogo_uring_sqe *sqes;
    unsigned *sq_head;
    unsigned *sq_tail;
    unsigned *sq_mask;
    unsigned *sq_entries;
    unsigned *sq_array;
    unsigned *cq_head;
    unsigned *cq_tail;
    unsigned *cq_mask;
    struct cogo_uring_cqe *cqes;
    pthread_mutex_t sq_mu;
    int sq_mu_ready;
    _Atomic int ready;
} cogo_uring_state;

static cogo_uring_state s;
/* Shared-reactor source kept outside `s` so uring_release_locked()'s memset
 * never zeroes the callback fields: a stale epoll event may still read
 * src->cb/arg after source_del (only fd/registered change across restarts). */
static cogo_reactor_source s_rsrc;
static pthread_mutex_t s_life_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned char s_tracked[COGO_FS_MAX_FD];

/*
 * uring_release_locked - unmap and close every resource owned by s.
 * Boundary: caller holds s_life_mu and has already unregistered the source
 * and quiesced the reactor callback (ready cleared).  Never returns an
 * error; all handles become -1/MAP_FAILED and the ring pointers are
 * cleared.  Does not touch s_tracked.
 */
static void uring_release_locked(void)
{
    if (s.sq_mu_ready) {
        pthread_mutex_destroy(&s.sq_mu);
        s.sq_mu_ready = 0;
    }
    if (s.sqes && s.sqes != MAP_FAILED) {
        munmap(s.sqes, s.sqes_map_sz);
    }
    if (s.cq_ring && s.cq_ring != MAP_FAILED && s.cq_ring != s.sq_ring) {
        munmap(s.cq_ring, s.cq_map_sz);
    }
    if (s.sq_ring && s.sq_ring != MAP_FAILED) {
        munmap(s.sq_ring, s.sq_map_sz);
    }
    if (s.ring_fd >= 0) close(s.ring_fd);

    memset(&s, 0, sizeof(s));
    s.ring_fd = -1;
    s.sq_ring = MAP_FAILED;
    s.cq_ring = MAP_FAILED;
    s.sqes = NULL;
}

/*
 * uring_drain_cq - consume all posted CQEs and wake their coroutines.
 * Boundary: only the shared reactor's reactor 0 thread calls this through
 * uring_ring_cb (single CQ consumer).  Each request is either woken
 * (state DONE) or freed (state ABANDONED); the caller's buffer is no longer
 * referenced once the CQE is consumed.
 */
static void uring_drain_cq(void)
{
    unsigned head = __atomic_load_n(s.cq_head, __ATOMIC_RELAXED);
    unsigned tail = __atomic_load_n(s.cq_tail, __ATOMIC_ACQUIRE);
    while (head != tail) {
        struct cogo_uring_cqe *cqe = &s.cqes[head & *s.cq_mask];
        uint64_t ud = cqe->user_data;
        int32_t res = cqe->res;
        head++;
        __atomic_store_n(s.cq_head, head, __ATOMIC_RELEASE);

        cogo_uring_req *req = (cogo_uring_req *)(uintptr_t)ud;
        cogo_suspend_token tok = req->tok;
        req->res = (ssize_t)res;
        int prev = atomic_exchange_explicit(&req->state,
                                            COGO_URING_REQ_DONE,
                                            memory_order_acq_rel);
        if (prev == COGO_URING_REQ_ABANDONED) {
            free(req);
        } else if (prev == COGO_URING_REQ_INFLIGHT) {
            (void)cogo_wakeup_now(tok);
        }
    }
}

/*
 * uring_ring_cb - shared-reactor callback for ring_fd readability.
 * Boundary: runs on reactor 0's thread.  s_life_mu serializes it against
 * cogo_fs_uring_stop(), which clears ready and unmaps the ring before
 * releasing the lock; a callback that arrives after stop sees ready==0 and
 * touches nothing.  Does not touch user buffers beyond uring_drain_cq().
 */
static void uring_ring_cb(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_life_mu);
    if (atomic_load_explicit(&s.ready, memory_order_acquire)) {
        uring_drain_cq();
    }
    pthread_mutex_unlock(&s_life_mu);
}

/*
 * uring_setup_locked - create ring, mappings and the submission mutex.
 * Boundary: caller holds s_life_mu with s.ready == 0 and s.ring_fd == -1.
 * Returns 0 on success; on failure returns a negative errno and leaves all
 * fields reset with no ring or fd alive.  The ring fd is registered on the
 * shared reactor later by cogo_fs_uring_attach_reactor().  Fails with
 * -ENOSYS on kernels without io_uring (for example the 4.4 Firefly board).
 */
static int uring_setup_locked(void)
{
    memset(&s, 0, sizeof(s));
    s.ring_fd = -1;
    s.sq_ring = MAP_FAILED;
    s.cq_ring = MAP_FAILED;
    s.sqes = NULL;

    s.ring_fd = (int)syscall(__NR_io_uring_setup, 256u, &s.p);
    if (s.ring_fd < 0) {
        int e = errno;
        uring_release_locked();
        return -e;
    }
    if (s.p.sq_entries == 0 || s.p.cq_entries == 0) {
        uring_release_locked();
        return -EINVAL;
    }

    size_t sq_sz = s.p.sq_off.array + s.p.sq_entries * sizeof(unsigned);
    size_t cq_sz = s.p.cq_off.cqes +
                   s.p.cq_entries * sizeof(struct cogo_uring_cqe);
    size_t sqes_sz = s.p.sq_entries * sizeof(struct cogo_uring_sqe);

    if (s.p.features & COGO_URING_FEAT_SINGLE_MMAP) {
        size_t ring_sz = sq_sz > cq_sz ? sq_sz : cq_sz;
        s.sq_ring = mmap(NULL, ring_sz, PROT_READ | PROT_WRITE,
                         MAP_SHARED | MAP_POPULATE, s.ring_fd,
                         COGO_URING_OFF_SQ_RING);
        if (s.sq_ring == MAP_FAILED) {
            int e = errno;
            uring_release_locked();
            return -e;
        }
        s.cq_ring = s.sq_ring;
        s.sq_map_sz = ring_sz;
        s.cq_map_sz = 0;
    } else {
        s.sq_ring = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE,
                         MAP_SHARED | MAP_POPULATE, s.ring_fd,
                         COGO_URING_OFF_SQ_RING);
        if (s.sq_ring == MAP_FAILED) {
            int e = errno;
            uring_release_locked();
            return -e;
        }
        s.sq_map_sz = sq_sz;
        s.cq_ring = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE,
                         MAP_SHARED | MAP_POPULATE, s.ring_fd,
                         COGO_URING_OFF_CQ_RING);
        if (s.cq_ring == MAP_FAILED) {
            int e = errno;
            uring_release_locked();
            return -e;
        }
        s.cq_map_sz = cq_sz;
    }
    s.sqes = mmap(NULL, sqes_sz, PROT_READ | PROT_WRITE,
                  MAP_SHARED | MAP_POPULATE, s.ring_fd,
                  COGO_URING_OFF_SQES);
    if (s.sqes == MAP_FAILED) {
        int e = errno;
        s.sqes = NULL;
        uring_release_locked();
        return -e;
    }
    s.sqes_map_sz = sqes_sz;

    char *sq = (char *)s.sq_ring;
    char *cq = (char *)s.cq_ring;
    s.sq_head = (unsigned *)(sq + s.p.sq_off.head);
    s.sq_tail = (unsigned *)(sq + s.p.sq_off.tail);
    s.sq_mask = (unsigned *)(sq + s.p.sq_off.ring_mask);
    s.sq_entries = (unsigned *)(sq + s.p.sq_off.ring_entries);
    s.sq_array = (unsigned *)(sq + s.p.sq_off.array);
    s.cq_head = (unsigned *)(cq + s.p.cq_off.head);
    s.cq_tail = (unsigned *)(cq + s.p.cq_off.tail);
    s.cq_mask = (unsigned *)(cq + s.p.cq_off.ring_mask);
    s.cqes = (struct cogo_uring_cqe *)(cq + s.p.cq_off.cqes);

    if (pthread_mutex_init(&s.sq_mu, NULL) != 0) {
        uring_release_locked();
        return -EAGAIN;
    }
    s.sq_mu_ready = 1;
    if (!s_rsrc.cb) {
        /* Initialize callback fields once; never rewritten afterwards so a
         * stale epoll event can always safely read them. */
        s_rsrc.events = EPOLLIN;
        s_rsrc.cb = uring_ring_cb;
        s_rsrc.arg = NULL;
    }
    s_rsrc.fd = s.ring_fd;
    s_rsrc.registered = 0;
    s.ring_created = 1;
    return 0;
}

/*
 * cogo_fs_uring_start - lazily create the process-wide FILE ring.
 * Boundary: not held inside another cogo hook; returns 0 or negative errno.
 * Idempotent while running (including the brief ring-created-but-not-yet-
 * attached window); after stop it can be started again.
 */
int cogo_fs_uring_start(void)
{
    pthread_mutex_lock(&s_life_mu);
    if (atomic_load_explicit(&s.ready, memory_order_acquire) ||
        s.ring_created) {
        pthread_mutex_unlock(&s_life_mu);
        return 0;
    }
    int rc = uring_setup_locked();
    if (rc == 0) {
        for (int i = 0; i < COGO_FS_MAX_FD; i++) {
            atomic_store_explicit(&s_tracked[i], COGO_FS_TRACK_NONE,
                                  memory_order_relaxed);
        }
    }
    pthread_mutex_unlock(&s_life_mu);
    return rc;
}

/*
 * cogo_fs_uring_attach_reactor - register ring_fd on the shared epoll
 * reactor and mark the ring ready for submissions.
 * Boundary: cogo_fs_uring_start() succeeded; caller must already have the
 * shared reactor running (cogo_hook_install starts it before attaching so
 * this never recursively enters reactor_start_locked under s_install_mu).
 * Returns 0, or a negative errno with the ring left created but not ready.
 */
int cogo_fs_uring_attach_reactor(void)
{
    pthread_mutex_lock(&s_life_mu);
    if (atomic_load_explicit(&s.ready, memory_order_acquire)) {
        pthread_mutex_unlock(&s_life_mu);
        return 0;
    }
    if (!s.ring_created) {
        pthread_mutex_unlock(&s_life_mu);
        return -EINVAL;
    }
    int rc = cogo_reactor_source_add(&s_rsrc);
    if (rc == 0) {
        atomic_store_explicit(&s.ready, 1, memory_order_release);
    }
    pthread_mutex_unlock(&s_life_mu);
    return rc;
}

/*
 * cogo_fs_uring_stop - unregister the ring fd and release the ring.
 * Boundary: caller guarantees no file operation is in flight; otherwise
 * outstanding requests are abandoned and the queued CQEs are discarded.
 * Idempotent; forgets every tracked fd.
 */
void cogo_fs_uring_stop(void)
{
    pthread_mutex_lock(&s_life_mu);
    atomic_store_explicit(&s.ready, 0, memory_order_release);
    cogo_reactor_source_del(&s_rsrc);
    if (s.ring_created) {
        uring_release_locked();
    }
    for (int i = 0; i < COGO_FS_MAX_FD; i++) {
        atomic_store_explicit(&s_tracked[i], COGO_FS_TRACK_NONE,
                              memory_order_relaxed);
    }
    pthread_mutex_unlock(&s_life_mu);
}

/* cogo_fs_uring_ready - 1 while the ring is attached and alive, else 0. */
int cogo_fs_uring_ready(void)
{
    return atomic_load_explicit(&s.ready, memory_order_acquire);
}

/*
 * cogo_fs_uring_track_fd - remember a regular file for the FILE hook.
 * Boundary: fd must be open; out-of-range or non-regular fds are not tracked
 * (returns 0) and keep normal synchronous libc behavior.  O_DIRECT is
 * recorded so a future hot-read fast path can skip buffered-only shortcuts.
 */
int cogo_fs_uring_track_fd(int fd, int open_flags)
{
    if (fd < 0 || fd >= COGO_FS_MAX_FD) {
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        return 0;
    }
    unsigned char v = (open_flags & O_DIRECT) ? COGO_FS_TRACK_DIRECT
                                               : COGO_FS_TRACK_BUFFERED;
    atomic_store_explicit(&s_tracked[fd], v, memory_order_release);
    return 1;
}

/* cogo_fs_uring_untrack_fd - forget fd; out-of-range fd is ignored. */
void cogo_fs_uring_untrack_fd(int fd)
{
    if (fd < 0 || fd >= COGO_FS_MAX_FD) {
        return;
    }
    atomic_store_explicit(&s_tracked[fd], COGO_FS_TRACK_NONE,
                          memory_order_release);
}

/* cogo_fs_uring_tracked - 1 if fd is a tracked regular file, else 0. */
int cogo_fs_uring_tracked(int fd)
{
    if (fd < 0 || fd >= COGO_FS_MAX_FD) {
        return 0;
    }
    return atomic_load_explicit(&s_tracked[fd], memory_order_acquire) !=
           COGO_FS_TRACK_NONE;
}

/*
 * track_is_direct - 1 when the tracked fd was opened with O_DIRECT.
 * Boundary: caller only calls this after cogo_fs_uring_tracked(fd) == 1;
 * untracked/invalid fd returns 0 (buffered default).
 */
static int track_is_direct(int fd)
{
    if (fd < 0 || fd >= COGO_FS_MAX_FD) {
        return 0;
    }
    return atomic_load_explicit(&s_tracked[fd], memory_order_acquire) ==
           COGO_FS_TRACK_DIRECT;
}

/*
 * nowait_pread_try - hot-page-cache fast path for buffered pread.
 * Boundary: [CORO] tracked buffered regular fd with explicit off >= 0.
 * Returns 0 with *out set when RWF_NOWAIT completed without blocking,
 * -EAGAIN when the page was not immediately available (caller submits the
 * same request to io_uring and parks), or another negative errno for a real
 * error.  O_DIRECT fds skip this path: RWF_NOWAIT is not a useful signal
 * there and they always stay on the io_uring path.
 */
static int nowait_pread_try(int fd, void *buf, size_t len, uint64_t off,
                            ssize_t *out)
{
    if (off > (uint64_t)INT64_MAX || track_is_direct(fd)) {
        return -EAGAIN;
    }
    if (len > (size_t)SSIZE_MAX) {
        return -EAGAIN; /* let the uring path report EINVAL */
    }
    struct iovec iov;
    iov.iov_base = buf;
    iov.iov_len = len;
    for (;;) {
        ssize_t pr = preadv2(fd, &iov, 1, (off_t)off, RWF_NOWAIT);
        if (pr >= 0) {
            if (out) *out = pr;
            return 0;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK ||
            errno == EOPNOTSUPP || errno == ENOSYS || errno == EINVAL) {
            return -EAGAIN;
        }
        return -errno;
    }
}

/*
 * uring_wait_req - park the coroutine until req's CQE is posted.
 * Boundary: req is owned by the caller unless it was marked ABANDONED, in
 * which case the reactor owns its lifetime.  Cancellation returns
 * -ECANCELED; the kernel may still write the caller's buffer until the
 * abandoned CQE arrives.
 */
static int uring_wait_req(cogo_uring_req *req, ssize_t *out_res)
{
    if (out_res) *out_res = 0;
    if (cogo_task_canceled()) {
        int prev = atomic_exchange_explicit(&req->state,
                                            COGO_URING_REQ_ABANDONED,
                                            memory_order_acq_rel);
        if (prev == COGO_URING_REQ_DONE) free(req);
        return -ECANCELED;
    }
    cogo_suspend_until(COGO_NO_DEADLINE, NULL);

    if (cogo_task_canceled()) {
        int prev = atomic_exchange_explicit(&req->state,
                                            COGO_URING_REQ_ABANDONED,
                                            memory_order_acq_rel);
        if (prev == COGO_URING_REQ_DONE) free(req);
        return -ECANCELED;
    }
    int st = atomic_load_explicit(&req->state, memory_order_acquire);
    if (st != COGO_URING_REQ_DONE) {
        int prev = atomic_exchange_explicit(&req->state,
                                            COGO_URING_REQ_ABANDONED,
                                            memory_order_acq_rel);
        if (prev == COGO_URING_REQ_DONE) free(req);
        return -EIO;
    }
    ssize_t res = req->res;
    free(req);
    if (res < 0) {
        return (int)res;
    }
    if (out_res) *out_res = res;
    return 0;
}

/*
 * uring_submit - enqueue one READ/WRITE SQE and wait for its CQE.
 * Boundary: [CORO] only; fd >= 0; len <= UINT32_MAX; off is either an
 * explicit byte offset or UINT64_MAX (current file offset).  Returns 0 with
 * *out = kernel result, or a negative errno.  Retries while the SQ is full
 * instead of failing a valid caller.
 */
static int uring_submit(unsigned opcode, int fd, const void *buf, size_t len,
                        uint64_t off, ssize_t *out_res)
{
    if (out_res) *out_res = 0;
    if (!cogo_in_coroutine()) return -EPERM;
    if (!cogo_fs_uring_ready()) return -EIO;
    if (fd < 0 || (len != 0 && !buf) || len > UINT32_MAX) return -EINVAL;
    if (off != UINT64_MAX && off > (uint64_t)INT64_MAX) return -EINVAL;
    if (len == 0) return 0;

    cogo_uring_req *req = calloc(1, sizeof(*req));
    if (!req) return -ENOMEM;
    req->tok = cogo_self_token();
    atomic_init(&req->state, COGO_URING_REQ_INFLIGHT);

    for (;;) {
        if (cogo_task_canceled()) {
            free(req);
            return -ECANCELED;
        }
        pthread_mutex_lock(&s.sq_mu);
        unsigned head = __atomic_load_n(s.sq_head, __ATOMIC_ACQUIRE);
        unsigned tail = *s.sq_tail;
        if (tail - head >= *s.sq_entries) {
            pthread_mutex_unlock(&s.sq_mu);
            cogo_yield();
            continue;
        }
        unsigned idx = tail & *s.sq_mask;
        struct cogo_uring_sqe *sqe = &s.sqes[idx];
        memset(sqe, 0, sizeof(*sqe));
        sqe->opcode = (uint8_t)opcode;
        sqe->fd = fd;
        sqe->off = off;
        sqe->addr = (uint64_t)(uintptr_t)buf;
        sqe->len = (uint32_t)len;
        sqe->user_data = (uint64_t)(uintptr_t)req;
        s.sq_array[idx] = idx;
        __atomic_store_n(s.sq_tail, tail + 1, __ATOMIC_RELEASE);

        int ret;
        for (;;) {
            ret = (int)syscall(__NR_io_uring_enter, s.ring_fd, 1u, 0u, 0u,
                               NULL, 0u);
            if (ret >= 0) break;
            if (errno == EINTR) continue;
            int e = errno;
            pthread_mutex_unlock(&s.sq_mu);
            /* SQE remains in the ring; let the reactor free it if the
             * kernel still posts a completion for it. */
            atomic_store_explicit(&req->state, COGO_URING_REQ_ABANDONED,
                                  memory_order_release);
            return -e;
        }
        pthread_mutex_unlock(&s.sq_mu);
        break;
    }
    return uring_wait_req(req, out_res);
}

/*
 * cogo_fs_uring_pread_fd - async pread through io_uring.
 * Boundary: [CORO]; fd must be tracked; off==UINT64_MAX means current file
 * offset and updates it through the kernel, otherwise offset is unchanged.
 * Returns 0 with *out >= 0, or negative errno.
 */
int cogo_fs_uring_pread_fd(int fd, void *buf, size_t len, uint64_t off,
                           ssize_t *out)
{
    if (out) *out = 0;
    if (!cogo_in_coroutine()) return -EPERM;
    if (!cogo_fs_uring_ready()) return -EIO;
    if (fd < 0 || (len != 0 && !buf) || len > UINT32_MAX) return -EINVAL;
    if (off != UINT64_MAX && off > (uint64_t)INT64_MAX) return -EINVAL;
    if (len == 0) return 0;
    if (off != UINT64_MAX) {
        ssize_t fast = 0;
        int rc = nowait_pread_try(fd, buf, len, off, &fast);
        if (rc == 0) {
            if (out) *out = fast;
            return 0;
        }
        if (rc != -EAGAIN) return rc;
    }
    return uring_submit(COGO_URING_OP_READ, fd, buf, len, off, out);
}

/*
 * cogo_fs_uring_pwrite_fd - async pwrite through io_uring.
 * Boundary: same as pread; off==UINT64_MAX uses the kernel's current file
 * offset (and O_APPEND behavior); explicit offsets leave the offset alone.
 */
int cogo_fs_uring_pwrite_fd(int fd, const void *buf, size_t len, uint64_t off,
                            ssize_t *out)
{
    return uring_submit(COGO_URING_OP_WRITE, fd, buf, len, off, out);
}
