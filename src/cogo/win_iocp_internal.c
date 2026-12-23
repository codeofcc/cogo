/*
 * cogo/win_iocp_internal.c - process-wide Windows IOCP hub
 *
 * See win_iocp_internal.h for the contract.  Implementation notes:
 *   - One detached thread owns the GQCS/control-event loop for the process
 *     lifetime.  There is no shutdown path: the port is shared by sockets,
 *     files and timer sets; shutting it down would strand whichever module
 *     still has work queued.
 *   - Timer nodes are appended to a lock-free singly-linked list published
 *     with InterlockedCompareExchangePointer.  Nodes are immutable once
 *     published and are never removed (timer sets are never freed), so the
 *     reactor can walk the list without holding a lock that would invert
 *     against ts->mu.
 *   - WAKE packets are coalesced with g_wake_posted.  A WAKE packet is only
 *     posted while the reactor is inside its GQCS critical section
 *     (g_in_gqcs); when it is parked on the control event, SetEvent alone
 *     wakes it.  Both consumers of a WAKE packet clear g_wake_posted before
 *     deciding what to do, so a timer change racing the GQCS wakeup cannot
 *     be lost.
 */

#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "os.h"
#include "win_iocp_internal.h"

/* Hub objects: created once by hub_init_once, valid for process lifetime. */
static HANDLE g_port;
static HANDLE g_ctrl;
static INIT_ONCE g_init_once = INIT_ONCE_STATIC_INIT;
static DWORD g_init_err;

/* Registered packet handlers and the net accept-poll callback, protected by
 * a small SRWLOCK.  Callbacks are copied out before invocation so backend
 * code never runs under this lock. */
static SRWLOCK g_cb_lock = SRWLOCK_INIT;
static cogo_win_iocp_handler_fn g_fs_handler;
static cogo_win_iocp_handler_fn g_net_handler;
static void (*g_net_poll)(void);

/* Combined busy-waiter counts: GQCS is used while fs + net > 0. */
static atomic_int g_wait_fs;
static atomic_int g_wait_net;

/* Wake protocol state: see file comment. */
static atomic_int g_in_gqcs;
static atomic_int g_wake_posted;

/* Lock-free timer-node list; nodes live in cogo_timer_set forever. */
static PVOID volatile g_timer_head;

/* Snapshot the registered callbacks under g_cb_lock.  Any output pointer may
 * be NULL.  Never runs backend code while holding the lock. */
static void cb_snapshot(cogo_win_iocp_handler_fn *fs_out,
                        cogo_win_iocp_handler_fn *net_out,
                        void (**poll_out)(void))
{
    AcquireSRWLockShared(&g_cb_lock);
    if (fs_out) {
        *fs_out = g_fs_handler;
    }
    if (net_out) {
        *net_out = g_net_handler;
    }
    if (poll_out) {
        *poll_out = g_net_poll;
    }
    ReleaseSRWLockShared(&g_cb_lock);
}

/* Route one completion packet by its tagged key.  Called on the reactor
 * thread or from an inline file waiter; handlers synchronize internally. */
static void dispatch_packet(ULONG_PTR key, DWORD bytes, LPOVERLAPPED ov,
                            BOOL ok, DWORD err)
{
    if ((key & COGO_WIN_IOCP_KEY_FILE_TAG) != 0) {
        cogo_win_iocp_handler_fn h = NULL;
        cb_snapshot(&h, NULL, NULL);
        if (h) {
            h(key, bytes, ov, ok, err);
        }
        return;
    }
    if ((key & COGO_WIN_IOCP_KEY_NET_TAG) != 0) {
        cogo_win_iocp_handler_fn h = NULL;
        cb_snapshot(NULL, &h, NULL);
        if (h) {
            h(key, bytes, ov, ok, err);
        }
    }
}

/* Poll every registered timer set on the reactor thread: it dispatches due
 * entries and lowers *next_wait_ms to its nearest deadline.  New nodes may be
 * appended while walking; the kick from timer registration ensures the next
 * pass sees them. */
static unsigned long long poll_timers(void)
{
    unsigned long long next_wait = ULLONG_MAX;
    PVOID p = InterlockedCompareExchangePointer(&g_timer_head, NULL, NULL);
    cogo_win_iocp_timer_node *n = (cogo_win_iocp_timer_node *)p;
    while (n) {
        if (n->poll) {
            n->poll(n->ctx, &next_wait);
        }
        n = n->next;
    }
    return next_wait;
}

/* Hub reactor thread.  Each iteration services timers and the net accept
 * poll, then either blocks in GQCS (when a net/file waiter is registered) or
 * parks on the control event (leaving the IOCP to inline file pollers). */
static void *reactor_thread(void *arg)
{
    (void)arg;
    for (;;) {
        /* Mark GQCS-relevant before polling timers so any timer change that
         * happens after the poll is guaranteed to post a WAKE packet. */
        atomic_store_explicit(&g_in_gqcs, 1, memory_order_seq_cst);

        unsigned long long next_timer = poll_timers();

        void (*poll_accepts)(void) = NULL;
        cb_snapshot(NULL, NULL, &poll_accepts);
        if (poll_accepts) {
            poll_accepts();
        }

        int waiters = atomic_load_explicit(&g_wait_fs, memory_order_seq_cst) +
                      atomic_load_explicit(&g_wait_net, memory_order_seq_cst);
        if (waiters == 0) {
            atomic_store_explicit(&g_in_gqcs, 0, memory_order_seq_cst);
            DWORD wait_ms = 200;
            if (next_timer < (unsigned long long)wait_ms) {
                wait_ms = (DWORD)next_timer;
            }
            if (g_ctrl) {
                WaitForSingleObject(g_ctrl, wait_ms);
            }
            continue;
        }

        DWORD wait_ms = 20;
        if (next_timer < (unsigned long long)wait_ms) {
            wait_ms = (DWORD)next_timer;
        }
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED ov = NULL;
        BOOL ok = GetQueuedCompletionStatus(g_port, &bytes, &key, &ov, wait_ms);
        DWORD err = ok ? 0 : GetLastError();
        atomic_store_explicit(&g_in_gqcs, 0, memory_order_seq_cst);

        if (!ov) {
            if (key == COGO_WIN_IOCP_KEY_WAKE_TAG) {
                atomic_store_explicit(&g_wake_posted, 0, memory_order_seq_cst);
            }
            continue;
        }
        dispatch_packet(key, bytes, ov, ok, err);
    }
    return NULL;
}

/* INIT_ONCE body: create port, control event and reactor thread.  On any
 * failure stores a Win32 error in g_init_err and leaves g_port NULL. */
static BOOL CALLBACK hub_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    g_init_err = 0;
    g_port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    if (!g_port) {
        g_init_err = GetLastError();
        return TRUE;
    }
    g_ctrl = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_ctrl) {
        g_init_err = GetLastError();
        CloseHandle(g_port);
        g_port = NULL;
        return TRUE;
    }
    cogo_os_thread th = NULL;
    if (cogo_os_thread_create(&th, reactor_thread, NULL) != 0) {
        DWORD e = GetLastError();
        g_init_err = e ? e : ERROR_GEN_FAILURE;
        CloseHandle(g_ctrl);
        g_ctrl = NULL;
        CloseHandle(g_port);
        g_port = NULL;
        return TRUE;
    }
    cogo_os_thread_detach(th);
    return TRUE;
}

int cogo_win_iocp_start(void)
{
    InitOnceExecuteOnce(&g_init_once, hub_init_once, NULL, NULL);
    if (!g_port) {
        return -(int)(g_init_err ? g_init_err : ERROR_GEN_FAILURE);
    }
    return 0;
}

HANDLE cogo_win_iocp_port(void)
{
    return g_port;
}

void cogo_win_iocp_register_fs(cogo_win_iocp_handler_fn fn)
{
    AcquireSRWLockExclusive(&g_cb_lock);
    g_fs_handler = fn;
    ReleaseSRWLockExclusive(&g_cb_lock);
    cogo_win_iocp_kick();
}

void cogo_win_iocp_register_net(cogo_win_iocp_handler_fn fn,
                                void (*poll_accepts)(void))
{
    AcquireSRWLockExclusive(&g_cb_lock);
    g_net_handler = fn;
    g_net_poll = poll_accepts;
    ReleaseSRWLockExclusive(&g_cb_lock);
    cogo_win_iocp_kick();
}

/* Increment one waiter class.  Only the 0 -> 1 combined transition needs a
 * wake; a kick here cannot deadlock because it only calls kernel primitives. */
void cogo_win_iocp_waiter_enter(int kind)
{
    atomic_int *self = (kind == COGO_WIN_IOCP_WAIT_NET) ? &g_wait_net : &g_wait_fs;
    atomic_int *other = (kind == COGO_WIN_IOCP_WAIT_NET) ? &g_wait_fs : &g_wait_net;
    if (atomic_fetch_add_explicit(self, 1, memory_order_seq_cst) == 0) {
        if (atomic_load_explicit(other, memory_order_seq_cst) == 0) {
            cogo_win_iocp_kick();
        }
    }
}

/* Decrement one waiter class.  When the last waiter of either class leaves,
 * post a kick so a reactor blocked in GQCS returns to its park state (and an
 * inline file poller owns the port again). */
void cogo_win_iocp_waiter_exit(int kind)
{
    atomic_int *self = (kind == COGO_WIN_IOCP_WAIT_NET) ? &g_wait_net : &g_wait_fs;
    atomic_int *other = (kind == COGO_WIN_IOCP_WAIT_NET) ? &g_wait_fs : &g_wait_net;
    if (atomic_fetch_sub_explicit(self, 1, memory_order_seq_cst) == 1) {
        if (atomic_load_explicit(other, memory_order_seq_cst) == 0) {
            cogo_win_iocp_kick();
        }
    }
}

void cogo_win_iocp_kick(void)
{
    if (!g_port) {
        return;
    }
    if (g_ctrl) {
        SetEvent(g_ctrl);
    }
    if (atomic_load_explicit(&g_in_gqcs, memory_order_seq_cst)) {
        if (atomic_exchange_explicit(&g_wake_posted, 1,
                                     memory_order_seq_cst) == 0) {
            if (!PostQueuedCompletionStatus(g_port, 0,
                                            COGO_WIN_IOCP_KEY_WAKE_TAG, NULL)) {
                atomic_store_explicit(&g_wake_posted, 0, memory_order_seq_cst);
            }
        }
    }
}

int cogo_win_iocp_poll_inline(void)
{
    if (!g_port) {
        return 0;
    }
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED ov = NULL;
    BOOL ok = GetQueuedCompletionStatus(g_port, &bytes, &key, &ov, 0);
    DWORD err = ok ? 0 : GetLastError();
    if (!ov) {
        if (key == COGO_WIN_IOCP_KEY_WAKE_TAG) {
            atomic_store_explicit(&g_wake_posted, 0, memory_order_seq_cst);
            /* The reactor may still be blocked in GQCS; kick reposts the
             * wake if it is (or wakes a parked reactor via the event). */
            cogo_win_iocp_kick();
            return 1;
        }
        return 0;
    }
    dispatch_packet(key, bytes, ov, ok, err);
    return 0;
}

void cogo_win_iocp_timer_register(cogo_win_iocp_timer_node *node, void *ctx,
                                  cogo_win_timer_poll_fn poll)
{
    node->ctx = ctx;
    node->poll = poll;
    PVOID old;
    do {
        old = g_timer_head;
        node->next = (cogo_win_iocp_timer_node *)old;
    } while (InterlockedCompareExchangePointer(&g_timer_head, (PVOID)node,
                                               old) != old);
    cogo_win_iocp_kick();
}
