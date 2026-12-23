/*
 * fs_uring_linux.h - Linux io_uring file backend for the unified FILE hook.
 *
 * This is an internal cogo module (not part of the public headers).  The
 * public entry point is cogo_hook_install(COGO_HOOK_TARGET_FILE) in netio.c,
 * which installs the libc open/read/write/pread/pwrite wrappers and starts
 * the single ring owned by this module.  Only regular files opened while the
 * FILE hook is installed and while running in a cogo coroutine are tracked.
 *
 * Boundaries:
 *   - cogo_fs_uring_start(): creates the ring/mappings.  Caller holds no
 *     locks.  Returns 0 or a negative errno; on failure nothing is left
 *     running.  Calling it twice is idempotent.  The ring is not serviced
 *     until cogo_fs_uring_attach_reactor() registers its fd on the shared
 *     epoll reactor (done by cogo_hook_install(FILE) after the reactor is
 *     up).
 *   - cogo_fs_uring_attach_reactor(): registers ring_fd on the shared
 *     reactor and marks the backend ready.  Returns 0 or negative errno.
 *   - cogo_fs_uring_stop(): unregisters the ring fd, releases the ring and
 *     forgets all tracked fds.  The caller must guarantee there are no file
 *     operations in flight (same teardown contract as the Windows IOCP
 *     backend).  Idempotent.
 *   - cogo_fs_uring_track_fd(fd, flags): marks fd when it is a regular file
 *     and fd is in [0, 4095]; stores whether O_DIRECT is set.  Returns 1 if
 *     tracked, 0 otherwise.  Never fails the caller's open.
 *   - cogo_fs_uring_untrack_fd(fd): clears a tracked slot; out-of-range fd
 *     is ignored.  Safe before start/after stop.
 *   - cogo_fs_uring_tracked(fd): 1 if fd currently has a file-hook slot,
 *     else 0.  Pure lookup, no syscall.
 *   - cogo_fs_uring_pread_fd/pwrite_fd(): [CORO] submit one READ/WRITE to
 *     the ring and park the calling coroutine until the CQE is posted.
 *     off == UINT64_MAX means "use the fd's current file offset" (read and
 *     write semantics), otherwise it is an explicit offset.  pread_fd with
 *     an explicit offset on a buffered fd first tries a non-blocking
 *     RWF_NOWAIT hot-page-cache read and only parks in the ring on EAGAIN;
 *     O_DIRECT fds and all writes go straight to the ring.  Returns 0 with
 *     *out = bytes transferred (0 at EOF), or a negative errno.  The buffer
 *     must stay valid until the call returns; cancellation is reported as
 *     -ECANCELED while the kernel may still touch the buffer until the
 *     abandoned request completes (same boundary as the prototype and
 *     Windows IOCP path).
 *   - cogo_fs_uring_ready(): 1 while the ring/reactor is running.
 */
#ifndef COGO_FS_URING_LINUX_H
#define COGO_FS_URING_LINUX_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

int cogo_fs_uring_start(void);
int cogo_fs_uring_attach_reactor(void);
void cogo_fs_uring_stop(void);
int cogo_fs_uring_ready(void);

int cogo_fs_uring_track_fd(int fd, int open_flags);
void cogo_fs_uring_untrack_fd(int fd);
int cogo_fs_uring_tracked(int fd);

int cogo_fs_uring_pread_fd(int fd, void *buf, size_t len, uint64_t off,
                           ssize_t *out);
int cogo_fs_uring_pwrite_fd(int fd, const void *buf, size_t len, uint64_t off,
                            ssize_t *out);

#ifdef __cplusplus
}
#endif

#endif /* COGO_FS_URING_LINUX_H */
