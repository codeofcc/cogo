/*
 * fs_iocp_win.h - internal Windows file IOCP backend (explicit API + IAT hook)
 *
 * Scope / contract (internal cogo backend; public entry is cogo_hook_install with FILE target):
 *   - All regular-file I/O uses handles created with FILE_FLAG_OVERLAPPED and
 *     associated with the process-wide IOCP hub shared with netio_win and
 *     timer sets (win_iocp_internal.c). One shared reactor thread owns the
 *     blocking GetQueuedCompletionStatus wait and dispatches tagged file/net
 *     completions, but only blocks in GQCS while at least one suspended /
 *     non-coroutine waiter is registered. Buffered single reads/writes first
 *     poll the IOCP inline for up to 50 us (cached-hit fast path, no worker
 *     park); on expiry they register with the hub and suspend normally.
 *     Direct (FILE_FLAG_NO_BUFFERING) handles always use the reactor path.
 *   - Explicit API: cogo_fs_iocp_open() returns an overlapped handle wrapper.
 *     cogo_fs_iocp_pread()/pwrite() submit one operation and suspend the calling
 *     coroutine until its completion. cogo_fs_iocp_pread_many() submits up to qd
 *     operations, refills from the reactor thread, and wakes the caller once
 *     when all n operations finish.
 *   - Return convention: 0 on success, negative Win32 error code on failure
 *     (-(int)GetLastError()). Byte counts are written to got[]/got; a short
 *     read (including EOF with bytes=0) is still success.
 *   - Hook API: cogo_fs_iocp_hook_install(prefix) patches the import tables (IAT)
 *     of modules already loaded in this process for CreateFileA/W, ReadFile,
 *     WriteFile, SetFilePointerEx, SetFilePointer and CloseHandle. Only
 *     CreateFile calls whose path starts with prefix (case-insensitive
 *     directory prefix) get FILE_FLAG_OVERLAPPED added and are tracked.
 *     Hooked ReadFile/WriteFile calls with lpOverlapped == NULL are executed
 *     through the IOCP reactor at the tracked sequential file position; they
 *     suspend the current cogo coroutine instead of blocking the worker.
 *     Calls with a caller-supplied OVERLAPPED are passed through unchanged
 *     (the caller owns async completion). Calls on untracked handles and
 *     paths outside prefix are passed through unchanged.
 *   - Boundaries:
 *       * Call cogo_fs_iocp_hook_install() before concurrent file I/O starts;
 *         modules loaded after install are not patched (prototype limit).
 *       * Tracked handles: 1024 slots. Open fails with ERROR_TOO_MANY_OPEN_FILES
 *         when full. Close tracked handles with CloseHandle (hook removes the
 *         slot).
 *       * The sequential position of a tracked handle is updated by hooked
 *         SetFilePointer(Ex) and by successful read/write calls. Concurrent
 *         NULL-overlapped calls on the same tracked handle reserve disjoint
 *         ranges but have no cross-call ordering guarantee; use explicit
 *         offsets or one handle per coroutine for concurrent access.
 *       * Do not close a handle with operations in flight. Do not call
 *         cogo_fs_iocp_stop() with operations in flight.
 *       * Cancellation: a parked coroutine cancelled while an operation is in
 *         flight keeps its stack/buffers alive until the IOCP completion
 *         arrives (operation is cancelled with CancelIoEx for batch calls).
 *       * Contract violations are bugs, not runtime-checked behavior: this
 *         prototype relies on clear ownership/lifetime boundaries instead of
 *         defensive recovery.
 */

#ifndef COGO_FS_IOCP_WIN_H
#define COGO_FS_IOCP_WIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cogo_fs_iocp_file cogo_fs_iocp_file;

/* Start/attach the file backend to the process-wide IOCP hub once. Idempotent.
 * Returns 0 or a negative Win32 error code. The hub thread is shared with
 * netio_win and timer sets and lives for the process lifetime; stop() is a
 * no-op retained for API compatibility and callers must still close every
 * handle and drain every operation before shutdown. */
int cogo_fs_iocp_start(void);
void cogo_fs_iocp_stop(void);

/* Open path (UTF-8) with FILE_FLAG_OVERLAPPED. write=0: GENERIC_READ;
 * write!=0: GENERIC_READ|GENERIC_WRITE. create=0: OPEN_EXISTING;
 * create!=0: CREATE_ALWAYS. unbuffered!=0 adds FILE_FLAG_NO_BUFFERING
 * (caller must use sector-aligned buffers/offsets/lengths). Returns NULL and
 * sets GetLastError() on failure. */
cogo_fs_iocp_file *cogo_fs_iocp_open(const char *utf8_path, int write, int create,
                           int unbuffered);

/* Close an idle explicit handle and free the wrapper. */
void cogo_fs_iocp_close(cogo_fs_iocp_file *f);

/* Single-operation read/write at explicit byte offset. Must be called from a
 * cogo coroutine; suspends the coroutine (not the worker) until completion.
 * Buffered handles may poll inline for up to 50 us before suspending; direct
 * handles go straight to the reactor. got may be NULL. Returns 0 or -Win32
 * error. */
int cogo_fs_iocp_pread(cogo_fs_iocp_file *f, void *buf, size_t len, uint64_t off,
                  size_t *got);
int cogo_fs_iocp_pwrite(cogo_fs_iocp_file *f, const void *buf, size_t len, uint64_t off,
                   size_t *got);

/* Batch read: n operations at offs[i], len lens[i], into bufs[i]. Up to qd
 * operations are in flight; the reactor refills the window as completions
 * arrive. The calling coroutine is suspended once until all operations are
 * complete (or the first error stops further submissions). got (optional)
 * receives each operation's byte count; failures get 0. Returns 0 if all
 * operations succeeded, otherwise the first negative Win32 error. n must be
 * >0 and qd is clamped to [1, n]. len==0 operations complete immediately with
 * got=0. Buffers must remain valid until return. */
int cogo_fs_iocp_pread_many(cogo_fs_iocp_file *f, void **bufs, size_t *lens,
                       uint64_t *offs, int n, int qd, size_t *got);

/* Patch import tables of already-loaded modules for the file APIs above.
 * prefix is a UTF-8 directory path; it is normalized to end with '\\' and
 * matched case-insensitively. NULL matches all non-device paths (any path not
 * starting with "\\\\.\\" or "\\\\?\\pipe\\"). Only CreateFile calls matching
 * the filter are opened overlapped and tracked; other calls pass through.
 * Returns 0 or a negative Win32 error. Hooks can be uninstalled with
 * cogo_fs_iocp_hook_uninstall(); call it only when no hooked operation is in
 * flight. */
int cogo_fs_iocp_hook_install(const char *utf8_prefix);
void cogo_fs_iocp_hook_uninstall(void);

#ifdef __cplusplus
}
#endif

#endif /* COGO_FS_IOCP_WIN_H */
