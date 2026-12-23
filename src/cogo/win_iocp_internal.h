/*
 * cogo/win_iocp_internal.h - process-wide Windows IOCP hub
 *
 * One completion port and one reactor thread are shared by every Windows
 * asynchronous backend in the library:
 *   - netio_win.c   : socket completions (tagged completion key = fd)
 *   - fs_iocp_win.c : regular-file completions (tagged key = FILE)
 *   - timer.c       : per-timer-set deadline polling (no timer thread)
 *
 * Design / boundaries:
 *   - The hub is process-lifetime: cogo_win_iocp_start() creates the port,
 *     an auto-reset control event and one detached reactor thread once.
 *     IOCP handles are associated with the hub port by the backends
 *     themselves (CreateIoCompletionPort(handle, cogo_win_iocp_port(),
 *     key, 0)).
 *   - Completion keys carry a high-bit source tag.  Backends must never use
 *     an untagged key; the reactor dispatches by tag.  Tags live in the top
 *     four bits of ULONG_PTR and are safe because Windows targets are 64-bit
 *     (x64/arm64) in this library.  The hub port is created in
 *     cogo_win_iocp_start(); backends associate their handles with it using
 *     cogo_win_iocp_port().
 *   - The reactor waits in GetQueuedCompletionStatus only while a net or
 *     file waiter is registered.  With no waiters it parks on the control
 *     event so the fs_iocp buffered fast path can reap its own completion
 *     inline without the reactor competing for the port.  Timer deadlines
 *     are still serviced on the park path via the wait timeout.
 *   - Timer sets register an immutable node (allocated inside the timer set,
 *     which is never freed) and are polled by the reactor each iteration.
 *     The poll callback runs on the reactor thread and must dispatch due
 *     entries and lower *next_wait_ms to the wait until its next deadline.
 *   - Once registered, a timer node must stay reachable for the process
 *     lifetime; stopped sets simply make their poll callback return without
 *     touching the heap.
 *   - Callbacks for net/file packets may run on the reactor thread or on an
 *     fs_iocp inline-polling worker; they must be internally synchronized
 *     (both backends already guard their state with their own locks).
 *   - The hub never shuts down (matching the POSIX process-wide reactor);
 *     do not close the port/control event/thread while any backend or timer
 *     set may still use them.
 */
#ifndef COGO_WIN_IOCP_INTERNAL_H
#define COGO_WIN_IOCP_INTERNAL_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOGDI
#define NOGDI
#endif
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Completion-key tags (top bits of ULONG_PTR; targets are 64-bit). */
#define COGO_WIN_IOCP_KEY_NET_TAG  ((ULONG_PTR)1 << 60)
#define COGO_WIN_IOCP_KEY_FILE_TAG ((ULONG_PTR)1 << 61)
#define COGO_WIN_IOCP_KEY_WAKE_TAG ((ULONG_PTR)1 << 62)
#define COGO_WIN_IOCP_KEY_NET(fd)  (COGO_WIN_IOCP_KEY_NET_TAG | (ULONG_PTR)(fd))
#define COGO_WIN_IOCP_KEY_FILE     COGO_WIN_IOCP_KEY_FILE_TAG

/* Busy-waiter classes: an IOCP wait is needed while either count is > 0. */
enum {
    COGO_WIN_IOCP_WAIT_FS = 0,
    COGO_WIN_IOCP_WAIT_NET = 1
};

/* Packet handler: key is a tagged completion key, ov is never NULL when the
 * hub invokes this.  ok/err are the raw GQCS result and GetLastError() value
 * captured immediately after GQCS (err == 0 when ok != 0). */
typedef void (*cogo_win_iocp_handler_fn)(ULONG_PTR key, DWORD bytes,
                                         LPOVERLAPPED ov, BOOL ok, DWORD err);

/* Start the process-wide hub once.  Returns 0 on success or a negative Win32
 * error code.  Idempotent and thread-safe. */
int cogo_win_iocp_start(void);

/* Hub completion-port handle; NULL before cogo_win_iocp_start().  Valid for
 * the process lifetime.  Callers associate handles with tagged keys. */
HANDLE cogo_win_iocp_port(void);

/* Register the file backend packet handler.  Thread-safe; the handler runs
 * for every completion packet carrying COGO_WIN_IOCP_KEY_FILE_TAG. */
void cogo_win_iocp_register_fs(cogo_win_iocp_handler_fn fn);

/* Register the network backend packet handler and its accept-poll callback.
 * poll_accepts (may be NULL) runs on the reactor thread once per loop
 * iteration regardless of whether the reactor is in GQCS or parked. */
void cogo_win_iocp_register_net(cogo_win_iocp_handler_fn fn,
                                void (*poll_accepts)(void));

/* Register/drop a backend's waiter count.  Enter wakes the reactor when the
 * combined count transitions 0 -> 1; exit wakes it when the last waiter
 * leaves so it can park off the IOCP.  Thread-safe and callable with backend
 * locks held (only atomics + event/PQCS, no hub locks). */
void cogo_win_iocp_waiter_enter(int kind);
void cogo_win_iocp_waiter_exit(int kind);

/* Nudge the reactor: signals the control event and, if the reactor is
 * currently blocked in GQCS, posts a coalesced WAKE completion packet.  Safe
 * from any thread and while holding locks (kernel calls only). */
void cogo_win_iocp_kick(void);

/* Non-blocking poll used by fs_iocp_win's buffered inline fast path.  Reaps
 * at most one completion and dispatches it to the owning backend.  Returns 1
 * when a WAKE sentinel was consumed (the caller should stop inline polling so
 * the reactor claims the reposted wake), 0 otherwise. */
int cogo_win_iocp_poll_inline(void);

/* Timer-set registration.  The node lives inside the timer set (calloc'd,
 * never freed); next is managed by the hub.  poll runs on the reactor thread
 * and must add its deadline wait in milliseconds to *next_wait_ms (0 = due
 * now; ULLONG_MAX means no pending deadline). */
typedef struct cogo_win_iocp_timer_node cogo_win_iocp_timer_node;
typedef void (*cogo_win_timer_poll_fn)(void *ctx,
                                       unsigned long long *next_wait_ms);
struct cogo_win_iocp_timer_node {
    void *ctx;
    cogo_win_timer_poll_fn poll;
    cogo_win_iocp_timer_node *next;
};

/* Publish a timer node (once per set, before the set schedules entries).
 * The node's fields are immutable after this call; a kick makes the reactor
 * pick it up on its next pass. */
void cogo_win_iocp_timer_register(cogo_win_iocp_timer_node *node, void *ctx,
                                  cogo_win_timer_poll_fn poll);

#ifdef __cplusplus
}
#endif

#endif /* COGO_WIN_IOCP_INTERNAL_H */
