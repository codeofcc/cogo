/*
 * fs_iocp_win.c - Windows file IOCP backend (explicit API + IAT hook)
 *
 * See fs_iocp_win.h for the contract and boundaries.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOGDI
#define NOGDI
#endif
#include <windows.h>
#include <psapi.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "fs_iocp_win.h"
#include "win_iocp_internal.h"
#include "cogo/cogo.h"

/* ------------------------------------------------------------------ */
/* Raw Win32 entry points (resolved once, never through a patched IAT) */
/* ------------------------------------------------------------------ */

typedef HANDLE(WINAPI *CreateFileW_fn)(LPCWSTR, DWORD, DWORD,
                                       LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                       HANDLE);
typedef HANDLE(WINAPI *CreateFileA_fn)(LPCSTR, DWORD, DWORD,
                                       LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                       HANDLE);
typedef BOOL(WINAPI *ReadFile_fn)(HANDLE, LPVOID, DWORD, LPDWORD,
                                  LPOVERLAPPED);
typedef BOOL(WINAPI *WriteFile_fn)(HANDLE, LPCVOID, DWORD, LPDWORD,
                                   LPOVERLAPPED);
typedef BOOL(WINAPI *SetFilePointerEx_fn)(HANDLE, LARGE_INTEGER,
                                          PLARGE_INTEGER, DWORD);
typedef DWORD(WINAPI *SetFilePointer_fn)(HANDLE, LONG, PLONG, DWORD);
typedef BOOL(WINAPI *CloseHandle_fn)(HANDLE);
typedef BOOL(WINAPI *SetFileCompletionNotificationModes_fn)(HANDLE, UCHAR);

#ifndef FILE_SKIP_COMPLETION_PORT_ON_SUCCESS
#define FILE_SKIP_COMPLETION_PORT_ON_SUCCESS 0x1
#endif
#ifndef FILE_SKIP_SET_EVENT_ON_HANDLE
#define FILE_SKIP_SET_EVENT_ON_HANDLE 0x2
#endif

static INIT_ONCE g_raw_once = INIT_ONCE_STATIC_INIT;
static CreateFileW_fn p_CreateFileW;
static CreateFileA_fn p_CreateFileA;
static ReadFile_fn p_ReadFile;
static WriteFile_fn p_WriteFile;
static SetFilePointerEx_fn p_SetFilePointerEx;
static SetFilePointer_fn p_SetFilePointer;
static CloseHandle_fn p_CloseHandle;
static SetFileCompletionNotificationModes_fn p_SetFileCompletionNotificationModes;

static BOOL CALLBACK raw_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE src = kb ? kb : k32;
    if (src) {
        p_CreateFileW = (CreateFileW_fn)(void *)GetProcAddress(src, "CreateFileW");
        p_CreateFileA = (CreateFileA_fn)(void *)GetProcAddress(src, "CreateFileA");
        p_ReadFile = (ReadFile_fn)(void *)GetProcAddress(src, "ReadFile");
        p_WriteFile = (WriteFile_fn)(void *)GetProcAddress(src, "WriteFile");
        p_SetFilePointerEx =
            (SetFilePointerEx_fn)(void *)GetProcAddress(src, "SetFilePointerEx");
        p_SetFilePointer =
            (SetFilePointer_fn)(void *)GetProcAddress(src, "SetFilePointer");
        p_CloseHandle = (CloseHandle_fn)(void *)GetProcAddress(src, "CloseHandle");
        p_SetFileCompletionNotificationModes =
            (SetFileCompletionNotificationModes_fn)(void *)GetProcAddress(
                src, "SetFileCompletionNotificationModes");
    }
    if (k32 && k32 != src) {
        /* Fallback for any entry not exported by kernelbase. */
        if (!p_CreateFileW) {
            p_CreateFileW = (CreateFileW_fn)(void *)GetProcAddress(k32, "CreateFileW");
        }
        if (!p_CreateFileA) {
            p_CreateFileA = (CreateFileA_fn)(void *)GetProcAddress(k32, "CreateFileA");
        }
        if (!p_ReadFile) {
            p_ReadFile = (ReadFile_fn)(void *)GetProcAddress(k32, "ReadFile");
        }
        if (!p_WriteFile) {
            p_WriteFile = (WriteFile_fn)(void *)GetProcAddress(k32, "WriteFile");
        }
        if (!p_SetFilePointerEx) {
            p_SetFilePointerEx =
                (SetFilePointerEx_fn)(void *)GetProcAddress(k32, "SetFilePointerEx");
        }
        if (!p_SetFilePointer) {
            p_SetFilePointer =
                (SetFilePointer_fn)(void *)GetProcAddress(k32, "SetFilePointer");
        }
        if (!p_CloseHandle) {
            p_CloseHandle = (CloseHandle_fn)(void *)GetProcAddress(k32, "CloseHandle");
        }
        if (!p_SetFileCompletionNotificationModes) {
            p_SetFileCompletionNotificationModes =
                (SetFileCompletionNotificationModes_fn)(void *)GetProcAddress(
                    k32, "SetFileCompletionNotificationModes");
        }
    }
    return TRUE;
}

static void raw_init(void)
{
    InitOnceExecuteOnce(&g_raw_once, raw_init_once, NULL, NULL);
}

/* Enable IOCP handle modes on a tracked handle: synchronous success queues no
 * completion packet (callers take the GetOverlappedResult fast path) and the
 * handle's event is never set (we use IOCP, not hEvent). Returns 1 if enabled.
 * If the OS/API is unavailable or rejects the mode we keep the normal path. */
static int enable_skip_on_success(HANDLE h)
{
    if (!p_SetFileCompletionNotificationModes || !h ||
        h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    return p_SetFileCompletionNotificationModes(
               h, (UCHAR)(FILE_SKIP_COMPLETION_PORT_ON_SUCCESS |
                          FILE_SKIP_SET_EVENT_ON_HANDLE))
               ? 1
               : 0;
}

/* ------------------------------------------------------------------ */
/* UTF-8 / wide helpers                                               */
/* ------------------------------------------------------------------ */

static wchar_t *utf8_to_wide_alloc(const char *s)
{
    if (!s) {
        return NULL;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    wchar_t *w = (wchar_t *)calloc((size_t)need + 2, sizeof(wchar_t));
    if (!w) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, need) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

/* ------------------------------------------------------------------ */
/* IOCP reactor and per-operation state                               */
/* ------------------------------------------------------------------ */

typedef struct cogo_fs_iocp_op cogo_fs_iocp_op;
typedef struct cogo_fs_iocp_call cogo_fs_iocp_call;

struct cogo_fs_iocp_op {
    OVERLAPPED ov;
    HANDLE h;
    cogo_fs_iocp_call *call; /* NULL: single-operation waiter */
    int idx;
    int state; /* batch only: 0 idle, 1 inflight, 2 done */

    /* Single-operation completion state, protected by wlock. */
    volatile LONG wlock;
    int done;
    atomic_int done_fast; /* lock-free mirror for the buffered spin wait */
    int counted;          /* reactor waiter registered for this pending op */
    int waiting;
    DWORD bytes;
    DWORD err;
    HANDLE done_ev;
    cogo_suspend_token tok;
    int has_tok;
};

struct cogo_fs_iocp_call {
    CRITICAL_SECTION lock;
    cogo_fs_iocp_file *f;
    HANDLE h;
    void **bufs;
    size_t *lens;
    uint64_t *offs;
    size_t *got;
    cogo_fs_iocp_op *ops;
    int n;
    int qd;
    int skip_success;
    int next;
    int inflight;
    int stopping;
    int first_err;
    int waiting;
    int has_tok;
    cogo_suspend_token tok;
    HANDLE wait_ev;
    atomic_int finished;
};

struct cogo_fs_iocp_file {
    HANDLE h;
    int unbuffered;
    int skip_success;
};

/* Buffered-at-cached-hit fast path: Windows returns ERROR_IO_PENDING for
 * OVERLAPPED ReadFile even when the data is hot in the file cache, and the
 * IOCP reactor completes it within a few microseconds. Poll the IOCP directly
 * for that completion instead of parking the coroutine (two OS context
 * switches). If the I/O is genuinely slow (cold page / disk) the budget expires
 * and the normal coroutine suspend + reactor wake path takes over.
 * Direct/unbuffered handles skip the poll entirely (they are expected to take
 * 10s of us). */
#define FS_IOCP_BUFFERED_SPIN_US 50

/* The file backend shares the process-wide IOCP hub (win_iocp_internal.c)
 * with netio_win and timer sets: one completion port, one reactor thread.
 * Waiter registration lives in the hub; this module only contributes its
 * counted waiters and packet handler. */

static LARGE_INTEGER g_qpc_freq;
static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;

/* Initialise the QPC frequency once (used by the buffered spin budget). */
static BOOL CALLBACK qpc_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    QueryPerformanceFrequency(&g_qpc_freq);
    return TRUE;
}

/* Tiny non-blocking spinlock for cogo_fs_iocp_op::wlock. It only covers a few
 * field updates and never calls a blocking API while held. */
static void spin_lock(volatile LONG *l)
{
    while (InterlockedCompareExchange(l, 1, 0) != 0) {
        YieldProcessor();
    }
}

/* Release cogo_fs_iocp_op::wlock. */
static void spin_unlock(volatile LONG *l)
{
    InterlockedExchange(l, 0);
}

/* Counted waiters keep the shared hub in GetQueuedCompletionStatus while a
 * suspended coroutine or blocking OS-thread caller needs its completion;
 * when the combined fs+net count reaches zero the hub parks on its control
 * event so inline-polling workers can reap completions without competing
 * with the reactor. */

/* Leave the waiter set. Must be called exactly once for every counted waiter
 * (single_complete clears op->counted; batch callers call it after wake). */
static void fs_waiter_exit(void)
{
    cogo_win_iocp_waiter_exit(COGO_WIN_IOCP_WAIT_FS);
}

/* Register the op as waiting for the hub reactor. Caller holds op->wlock and
 * has verified op->done == 0.  Enter kicks the hub itself on 0 -> 1. */
static void fs_waiter_enter_locked(cogo_fs_iocp_op *op)
{
    if (op->counted) {
        return;
    }
    op->counted = 1;
    cogo_win_iocp_waiter_enter(COGO_WIN_IOCP_WAIT_FS);
}

/* Complete a single-operation I/O. Called from the reactor thread or from an
 * inline-polling worker via dispatch_completion(); op must remain alive until
 * its owner has observed done (owner only frees after waking). Publishes
 * bytes/err/done, drops the reactor waiter registration, and wakes either the
 * coroutine token (cogo_wakeup_now) or the non-coroutine event. */
static void single_complete(cogo_fs_iocp_op *op, DWORD bytes, DWORD err)
{
    HANDLE ev = NULL;
    cogo_suspend_token tok = {0, 0};
    int notify = 0;
    int exit_waiter = 0;

    spin_lock(&op->wlock);
    op->bytes = bytes;
    op->err = err;
    op->done = 1;
    if (op->counted) {
        op->counted = 0;
        exit_waiter = 1;
    }
    if (op->waiting) {
        notify = 1;
        op->waiting = 0;
        ev = op->done_ev;
        if (op->has_tok) {
            tok = op->tok;
        }
    }
    spin_unlock(&op->wlock);
    atomic_store_explicit(&op->done_fast, 1, memory_order_release);
    if (exit_waiter) {
        fs_waiter_exit();
    }

    if (notify) {
        if (ev) {
            SetEvent(ev);
        }
        if (tok.task_id != 0) {
            cogo_wakeup_now(tok);
        }
    }
}

/* Mark a single-operation submission failed before it ever entered the IOCP.
 * No completion packet will arrive; used for immediate ReadFile/WriteFile
 * errors other than ERROR_IO_PENDING. Does not set done_fast because the
 * caller returns without waiting. */
static void single_fail(cogo_fs_iocp_op *op, DWORD err)
{
    spin_lock(&op->wlock);
    op->bytes = 0;
    op->err = err;
    op->done = 1;
    spin_unlock(&op->wlock);
}

static void batch_finish_locked(cogo_fs_iocp_call *c, int *notify)
{
    if (c->inflight == 0 && (c->next >= c->n || c->stopping)) {
        if (!atomic_load(&c->finished)) {
            atomic_store(&c->finished, 1);
            if (c->waiting) {
                c->waiting = 0;
                *notify = 1;
            }
        }
    }
}

static void batch_submit_locked(cogo_fs_iocp_call *c)
{
    while (c->inflight < c->qd && c->next < c->n && !c->stopping) {
        int idx = c->next;
        if (c->lens[idx] == 0) {
            c->got[idx] = 0;
            c->next++;
            continue;
        }
        cogo_fs_iocp_op *op = &c->ops[idx];
        memset(&op->ov, 0, sizeof(op->ov));
        op->h = c->h;
        op->call = c;
        op->idx = idx;
        op->state = 1;
        op->bytes = 0;
        op->err = 0;
        op->ov.Offset = (DWORD)(c->offs[idx] & 0xffffffffu);
        op->ov.OffsetHigh = (DWORD)(c->offs[idx] >> 32);
        BOOL ok = p_ReadFile(c->h, c->bufs[idx], (DWORD)c->lens[idx], NULL,
                             &op->ov);
        if (ok) {
            if (c->skip_success) {
                /* FILE_SKIP_COMPLETION_PORT_ON_SUCCESS: no packet is queued
                 * for a synchronous success, so reap it here. */
                DWORD bytes = 0;
                if (!GetOverlappedResult(c->h, &op->ov, &bytes, FALSE)) {
                    DWORD e = GetLastError();
                    op->state = 2;
                    if (!c->first_err) {
                        c->first_err = (int)e;
                    }
                    c->stopping = 1;
                    c->next++;
                    break;
                }
                op->state = 2;
                c->got[idx] = (size_t)bytes;
                c->next++;
                continue;
            }
        } else {
            DWORD e = GetLastError();
            if (e != ERROR_IO_PENDING) {
                op->state = 2;
                if (!c->first_err) {
                    c->first_err = (int)e;
                }
                c->stopping = 1;
                c->next++;
                break;
            }
        }
        c->inflight++;
        c->next++;
    }
}

static void batch_on_complete(cogo_fs_iocp_op *op, DWORD bytes, DWORD err)
{
    cogo_fs_iocp_call *c = op->call;
    int notify = 0;

    EnterCriticalSection(&c->lock);
    op->state = 2;
    c->inflight--;
    if (err) {
        if (!c->first_err) {
            c->first_err = (int)err;
        }
        c->stopping = 1;
    } else {
        c->got[op->idx] = (size_t)bytes;
    }
    batch_submit_locked(c);
    batch_finish_locked(c, &notify);
    LeaveCriticalSection(&c->lock);

    if (notify) {
        if (c->wait_ev) {
            SetEvent(c->wait_ev);
        }
        if (c->has_tok && c->tok.task_id != 0) {
            cogo_wakeup_now(c->tok);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Reactor                                                            */
/* ------------------------------------------------------------------ */

/* Route one IOCP completion packet to its owner: batch ops go through the
 * batch state machine (under c->lock), single ops complete directly. Called
 * from both the reactor thread and inline-polling workers; op->call is set
 * before submission and never cleared while the packet can be in flight. */
static void dispatch_completion(LPOVERLAPPED ovp, DWORD bytes, DWORD err)
{
    cogo_fs_iocp_op *op = CONTAINING_RECORD(ovp, cogo_fs_iocp_op, ov);
    if (op->call) {
        batch_on_complete(op, bytes, err);
    } else {
        single_complete(op, bytes, err);
    }
}

/* Buffered cached-hit fast path. Polls the IOCP with timeout 0 for at most
 * FS_IOCP_BUFFERED_SPIN_US, dispatching any packets it reaps (including other
 * ops' completions) through dispatch_completion().
 * Returns 1 when op completed within the budget (op->err/bytes valid).
 * Returns 0 on budget expiry with op possibly still pending: the caller must
 * then register the op with the reactor before suspending/waiting. Preserves
 * the caller's GetLastError across the polling syscalls. Must only be called
 * for a buffered handle whose op was already submitted. */
static int spin_wait_done(cogo_fs_iocp_op *op)
{
    if (!g_qpc_freq.QuadPart) {
        InitOnceExecuteOnce(&g_qpc_once, qpc_once_cb, NULL, NULL);
    }
    DWORD saved_err = GetLastError();
    LARGE_INTEGER start, now;
    QueryPerformanceCounter(&start);
    LONGLONG limit = (LONGLONG)((ULONGLONG)g_qpc_freq.QuadPart *
                                FS_IOCP_BUFFERED_SPIN_US / 1000000ULL);
    if (limit < 1) {
        limit = 1;
    }
    unsigned spins = 0;
    for (;;) {
        if (atomic_load_explicit(&op->done_fast, memory_order_acquire)) {
            SetLastError(saved_err);
            return 1;
        }
        /* Reap one completion through the shared hub.  It dispatches file
         * packets (including completions of other in-flight ops) and net
         * packets; a consumed WAKE sentinel means the reactor needs the port
         * back, so stop spinning and let the normal reactor wait take over. */
        int wake_seen = cogo_win_iocp_poll_inline();
        if (atomic_load_explicit(&op->done_fast, memory_order_acquire)) {
            SetLastError(saved_err);
            return 1;
        }
        if (wake_seen) {
            SetLastError(saved_err);
            return 0;
        }
        QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart >= limit) {
            SetLastError(saved_err);
            return 0;
        }
        YieldProcessor();
        if ((++spins & 0xff) == 0) {
            SwitchToThread();
        }
    }
}

/* Shared-hub packet handler for file completions (tagged FILE key).  May be
 * called on the hub reactor thread or on an inline-polling worker; dispatch_
 * completion's batch/single state machines are synchronized for both. */
static void fs_iocp_packet(ULONG_PTR key, DWORD bytes, LPOVERLAPPED ov,
                           BOOL ok, DWORD err)
{
    (void)key;
    if (!ov) {
        return;
    }
    dispatch_completion(ov, bytes, ok ? 0 : err);
}

/* Start the process-wide IOCP hub and register the file packet handler.
 * Idempotent; returns 0 or a negative Win32 error code.  The hub thread is
 * shared with netio_win and timer sets, so there is no file-specific thread
 * to stop later; see cogo_fs_iocp_stop(). */
int cogo_fs_iocp_start(void)
{
    raw_init();
    if (!p_ReadFile || !p_WriteFile || !p_CreateFileW || !p_CloseHandle) {
        return -(int)ERROR_CALL_NOT_IMPLEMENTED;
    }
    int rc = cogo_win_iocp_start();
    if (rc != 0) {
        return rc;
    }
    cogo_win_iocp_register_fs(fs_iocp_packet);
    return 0;
}

/* The IOCP port/thread are process-wide and shared with netio_win and timer
 * sets; they live until process exit (same lifetime rule as the POSIX netio
 * reactor).  The old per-file throwaway reactor was removed, so there is no
 * file thread to join here.  Callers must still obey the no-in-flight-ops
 * boundary documented in fs_iocp_win.h. */
void cogo_fs_iocp_stop(void)
{
    /* Intentionally empty: shared hub is process-lifetime. */
}

/* ------------------------------------------------------------------ */
/* Single-operation read/write at an explicit offset                  */
/* ------------------------------------------------------------------ */

static int iocp_read_handle(HANDLE h, void *buf, size_t len, uint64_t off,
                            size_t *got, int skip_success, int fast_spin)
{
    if (got) {
        *got = 0;
    }
    if (len > 0xffffffffu) {
        return -(int)ERROR_INVALID_PARAMETER;
    }
    if (len == 0) {
        return 0;
    }
    cogo_fs_iocp_op op;
    memset(&op, 0, sizeof(op));
    atomic_init(&op.done_fast, 0);
    op.h = h;
    op.has_tok = cogo_is_coroutine();
    if (op.has_tok) {
        op.tok = cogo_self_token();
    } else {
        op.done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!op.done_ev) {
            return -(int)GetLastError();
        }
    }

    op.ov.Offset = (DWORD)(off & 0xffffffffu);
    op.ov.OffsetHigh = (DWORD)(off >> 32);
    BOOL ok = p_ReadFile(h, buf, (DWORD)len, NULL, &op.ov);
    if (ok && skip_success) {
        /* Synchronous success on an IOCP handle with
         * FILE_SKIP_COMPLETION_PORT_ON_SUCCESS: no reactor packet will arrive,
         * so return immediately instead of suspending the coroutine. */
        DWORD bytes = 0;
        if (!GetOverlappedResult(h, &op.ov, &bytes, FALSE)) {
            DWORD e = GetLastError();
            if (op.done_ev) {
                CloseHandle(op.done_ev);
            }
            return -(int)e;
        }
        if (op.done_ev) {
            CloseHandle(op.done_ev);
        }
        if (got) {
            *got = (size_t)bytes;
        }
        return 0;
    }
    if (!ok) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            single_fail(&op, e);
            if (op.done_ev) {
                CloseHandle(op.done_ev);
            }
            return -(int)e;
        }
    }
    if (fast_spin && spin_wait_done(&op)) {
        if (op.done_ev) {
            CloseHandle(op.done_ev);
        }
        if (op.err) {
            return -(int)op.err;
        }
        if (got) {
            *got = (size_t)op.bytes;
        }
        return 0;
    }
    /* Spin missed (or direct handle): register the op as a reactor waiter
     * under op->wlock. Completion takes the same lock, so either it already
     * set done (we skip registration and the wait loop breaks immediately)
     * or it will see counted and clear the waiter exactly once. */
    spin_lock(&op.wlock);
    if (!op.done) {
        fs_waiter_enter_locked(&op);
    }
    spin_unlock(&op.wlock);

    if (op.has_tok) {
        int cancel_sent = 0;
        for (;;) {
            int done;
            spin_lock(&op.wlock);
            done = op.done;
            if (!done) {
                op.waiting = 1;
            }
            spin_unlock(&op.wlock);
            if (done) {
                break;
            }
            cogo_result sr = cogo_suspend_until(COGO_NO_DEADLINE, NULL);
            spin_lock(&op.wlock);
            done = op.done;
            spin_unlock(&op.wlock);
            if (done) {
                break;
            }
            if (!cancel_sent && (sr != COGO_OK || cogo_task_canceled())) {
                cancel_sent = 1;
                CancelIoEx(h, &op.ov);
            }
            if (cancel_sent || cogo_task_canceled()) {
                cogo_sleep_us(100);
            }
        }
        if (op.done_ev) {
            CloseHandle(op.done_ev);
        }
        if (op.err) {
            return -(int)op.err;
        }
        if (got) {
            *got = (size_t)op.bytes;
        }
        return 0;
    }

    /* Non-coroutine caller: block this OS thread until the reactor wakes it. */
    for (;;) {
        int done;
        spin_lock(&op.wlock);
        done = op.done;
        if (!done) {
            op.waiting = 1;
        }
        spin_unlock(&op.wlock);
        if (done) {
            break;
        }
        WaitForSingleObject(op.done_ev, INFINITE);
    }
    CloseHandle(op.done_ev);
    if (op.err) {
        return -(int)op.err;
    }
    if (got) {
        *got = (size_t)op.bytes;
    }
    return 0;
}

static int iocp_write_handle(HANDLE h, const void *buf, size_t len,
                             uint64_t off, size_t *got, int skip_success,
                             int fast_spin)
{
    if (got) {
        *got = 0;
    }
    if (len > 0xffffffffu) {
        return -(int)ERROR_INVALID_PARAMETER;
    }
    if (len == 0) {
        return 0;
    }
    cogo_fs_iocp_op op;
    memset(&op, 0, sizeof(op));
    atomic_init(&op.done_fast, 0);
    op.h = h;
    op.has_tok = cogo_is_coroutine();
    if (op.has_tok) {
        op.tok = cogo_self_token();
    } else {
        op.done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!op.done_ev) {
            return -(int)GetLastError();
        }
    }

    op.ov.Offset = (DWORD)(off & 0xffffffffu);
    op.ov.OffsetHigh = (DWORD)(off >> 32);
    BOOL ok = p_WriteFile(h, buf, (DWORD)len, NULL, &op.ov);
    if (ok && skip_success) {
        DWORD bytes = 0;
        if (!GetOverlappedResult(h, &op.ov, &bytes, FALSE)) {
            DWORD e = GetLastError();
            if (op.done_ev) {
                CloseHandle(op.done_ev);
            }
            return -(int)e;
        }
        if (op.done_ev) {
            CloseHandle(op.done_ev);
        }
        if (got) {
            *got = (size_t)bytes;
        }
        return 0;
    }
    if (!ok) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            single_fail(&op, e);
            if (op.done_ev) {
                CloseHandle(op.done_ev);
            }
            return -(int)e;
        }
    }
    if (fast_spin && spin_wait_done(&op)) {
        if (op.done_ev) {
            CloseHandle(op.done_ev);
        }
        if (op.err) {
            return -(int)op.err;
        }
        if (got) {
            *got = (size_t)op.bytes;
        }
        return 0;
    }
    /* Spin missed (or direct handle): register the op as a reactor waiter
     * under op->wlock. Completion takes the same lock, so either it already
     * set done (we skip registration and the wait loop breaks immediately)
     * or it will see counted and clear the waiter exactly once. */
    spin_lock(&op.wlock);
    if (!op.done) {
        fs_waiter_enter_locked(&op);
    }
    spin_unlock(&op.wlock);

    if (op.has_tok) {
        int cancel_sent = 0;
        for (;;) {
            int done;
            spin_lock(&op.wlock);
            done = op.done;
            if (!done) {
                op.waiting = 1;
            }
            spin_unlock(&op.wlock);
            if (done) {
                break;
            }
            cogo_result sr = cogo_suspend_until(COGO_NO_DEADLINE, NULL);
            spin_lock(&op.wlock);
            done = op.done;
            spin_unlock(&op.wlock);
            if (done) {
                break;
            }
            if (!cancel_sent && (sr != COGO_OK || cogo_task_canceled())) {
                cancel_sent = 1;
                CancelIoEx(h, &op.ov);
            }
            if (cancel_sent || cogo_task_canceled()) {
                cogo_sleep_us(100);
            }
        }
        if (op.done_ev) {
            CloseHandle(op.done_ev);
        }
        if (op.err) {
            return -(int)op.err;
        }
        if (got) {
            *got = (size_t)op.bytes;
        }
        return 0;
    }

    for (;;) {
        int done;
        spin_lock(&op.wlock);
        done = op.done;
        if (!done) {
            op.waiting = 1;
        }
        spin_unlock(&op.wlock);
        if (done) {
            break;
        }
        WaitForSingleObject(op.done_ev, INFINITE);
    }
    CloseHandle(op.done_ev);
    if (op.err) {
        return -(int)op.err;
    }
    if (got) {
        *got = (size_t)op.bytes;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Explicit file API                                                  */
/* ------------------------------------------------------------------ */

cogo_fs_iocp_file *cogo_fs_iocp_open(const char *utf8_path, int write, int create,
                           int unbuffered)
{
    raw_init();
    wchar_t *wpath = utf8_to_wide_alloc(utf8_path);
    if (!wpath) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    int rc = cogo_fs_iocp_start();
    if (rc != 0) {
        free(wpath);
        SetLastError((DWORD)(-rc));
        return NULL;
    }
    DWORD access = GENERIC_READ | (write ? GENERIC_WRITE : 0);
    DWORD flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED;
    if (unbuffered) {
        flags |= FILE_FLAG_NO_BUFFERING;
    }
    DWORD disp = create ? CREATE_ALWAYS : OPEN_EXISTING;
    HANDLE h = p_CreateFileW(wpath, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, disp, flags, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    HANDLE port = cogo_win_iocp_port();
    if (!port || !CreateIoCompletionPort(h, port, COGO_WIN_IOCP_KEY_FILE, 0)) {
        DWORD e = port ? GetLastError() : ERROR_INVALID_HANDLE;
        p_CloseHandle(h);
        SetLastError(e);
        return NULL;
    }
    cogo_fs_iocp_file *f = (cogo_fs_iocp_file *)calloc(1, sizeof(*f));
    if (!f) {
        p_CloseHandle(h);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    f->h = h;
    f->unbuffered = unbuffered;
    f->skip_success = enable_skip_on_success(h);
    return f;
}

void cogo_fs_iocp_close(cogo_fs_iocp_file *f)
{
    if (!f) {
        return;
    }
    raw_init();
    if (f->h && f->h != INVALID_HANDLE_VALUE) {
        p_CloseHandle(f->h);
    }
    free(f);
}

int cogo_fs_iocp_pread(cogo_fs_iocp_file *f, void *buf, size_t len, uint64_t off,
                  size_t *got)
{
    if (!f || !f->h || (len && !buf)) {
        return -(int)ERROR_INVALID_PARAMETER;
    }
    return iocp_read_handle(f->h, buf, len, off, got, f->skip_success,
                            !f->unbuffered);
}

int cogo_fs_iocp_pwrite(cogo_fs_iocp_file *f, const void *buf, size_t len, uint64_t off,
                   size_t *got)
{
    if (!f || !f->h || (len && !buf)) {
        return -(int)ERROR_INVALID_PARAMETER;
    }
    return iocp_write_handle(f->h, buf, len, off, got, f->skip_success,
                             !f->unbuffered);
}

int cogo_fs_iocp_pread_many(cogo_fs_iocp_file *f, void **bufs, size_t *lens,
                       uint64_t *offs, int n, int qd, size_t *got)
{
    if (!f || !f->h || !bufs || !lens || !offs || n <= 0) {
        return -(int)ERROR_INVALID_PARAMETER;
    }
    if (qd < 1) {
        qd = 1;
    }
    if (qd > n) {
        qd = n;
    }
    for (int i = 0; i < n; i++) {
        if (lens[i] > 0xffffffffu || (lens[i] && !bufs[i])) {
            return -(int)ERROR_INVALID_PARAMETER;
        }
    }

    size_t *gotv = got;
    int got_alloc = 0;
    if (!gotv) {
        gotv = (size_t *)calloc((size_t)n, sizeof(size_t));
        if (!gotv) {
            return -(int)ERROR_NOT_ENOUGH_MEMORY;
        }
        got_alloc = 1;
    } else {
        memset(gotv, 0, (size_t)n * sizeof(size_t));
    }
    cogo_fs_iocp_op *ops = (cogo_fs_iocp_op *)calloc((size_t)n, sizeof(*ops));
    if (!ops) {
        if (got_alloc) {
            free(gotv);
        }
        return -(int)ERROR_NOT_ENOUGH_MEMORY;
    }

    cogo_fs_iocp_call c;
    memset(&c, 0, sizeof(c));
    InitializeCriticalSection(&c.lock);
    c.f = f;
    c.h = f->h;
    c.bufs = bufs;
    c.lens = lens;
    c.offs = offs;
    c.got = gotv;
    c.ops = ops;
    c.n = n;
    c.qd = qd;
    c.skip_success = f->skip_success;
    c.has_tok = cogo_is_coroutine();
    if (c.has_tok) {
        c.tok = cogo_self_token();
    } else {
        c.wait_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!c.wait_ev) {
            DWORD e = GetLastError();
            DeleteCriticalSection(&c.lock);
            free(ops);
            if (got_alloc) {
                free(gotv);
            }
            return -(int)e;
        }
    }
    atomic_init(&c.finished, 0);

    EnterCriticalSection(&c.lock);
    batch_submit_locked(&c);
    int notify = 0;
    batch_finish_locked(&c, &notify);
    LeaveCriticalSection(&c.lock);
    (void)notify;

    /* Batch wait: keep the reactor in GQCS while this call waits. Count one
     * plain waiter (no op->counted, the batch owns many ops); released right
     * after the finish/wake loop below. */
    int plain_waiter = 0;
    if (!atomic_load(&c.finished)) {
        plain_waiter = 1;
        cogo_win_iocp_waiter_enter(COGO_WIN_IOCP_WAIT_FS);
        if (c.has_tok) {
            int cancel_sent = 0;
            for (;;) {
                EnterCriticalSection(&c.lock);
                int done = atomic_load(&c.finished);
                if (!done) {
                    c.waiting = 1;
                }
                LeaveCriticalSection(&c.lock);
                if (done) {
                    break;
                }
                cogo_result sr = cogo_suspend_until(COGO_NO_DEADLINE, NULL);
                EnterCriticalSection(&c.lock);
                done = atomic_load(&c.finished);
                LeaveCriticalSection(&c.lock);
                if (done) {
                    break;
                }
                if (!cancel_sent && (sr != COGO_OK || cogo_task_canceled())) {
                    cancel_sent = 1;
                    EnterCriticalSection(&c.lock);
                    c.stopping = 1;
                    for (int i = 0; i < n; i++) {
                        if (ops[i].state == 1) {
                            CancelIoEx(c.h, &ops[i].ov);
                        }
                    }
                    LeaveCriticalSection(&c.lock);
                }
                if (cancel_sent || cogo_task_canceled()) {
                    cogo_sleep_us(100);
                }
            }
        } else {
            for (;;) {
                EnterCriticalSection(&c.lock);
                int done = atomic_load(&c.finished);
                if (!done) {
                    c.waiting = 1;
                }
                LeaveCriticalSection(&c.lock);
                if (done) {
                    break;
                }
                WaitForSingleObject(c.wait_ev, INFINITE);
            }
        }
    }
    if (plain_waiter) {
        fs_waiter_exit();
    }

    int err = c.first_err;
    if (c.wait_ev) {
        CloseHandle(c.wait_ev);
    }
    DeleteCriticalSection(&c.lock);
    free(ops);
    if (got_alloc) {
        free(gotv);
    }
    return err ? -err : 0;
}

/* ------------------------------------------------------------------ */
/* Hook layer: tracked handles, IAT patching, Win32 file detours      */
/* ------------------------------------------------------------------ */

#define FS_IOCP_HOOK_HANDLES 1024
#define FS_IOCP_HOOK_PATCHES 4096
#define FS_IOCP_PREFIX_WCHARS 1024

typedef struct hook_handle {
    HANDLE h;
    uint64_t pos;
    int used;
    int skip_success;
    int unbuffered;
} hook_handle;

typedef struct hook_patch {
    void **slot;
    void *old;
} hook_patch;

static INIT_ONCE g_hook_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_hook_lock;
static hook_handle g_handles[FS_IOCP_HOOK_HANDLES];
static wchar_t g_prefix[FS_IOCP_PREFIX_WCHARS];
static int g_prefix_on;
static atomic_int g_hook_on;
static hook_patch g_patches[FS_IOCP_HOOK_PATCHES];
static int g_patch_count;

static HANDLE WINAPI hook_CreateFileW(LPCWSTR, DWORD, DWORD,
                                      LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                      HANDLE);
static HANDLE WINAPI hook_CreateFileA(LPCSTR, DWORD, DWORD,
                                      LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                      HANDLE);
static BOOL WINAPI hook_ReadFile(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL WINAPI hook_WriteFile(HANDLE, LPCVOID, DWORD, LPDWORD,
                                  LPOVERLAPPED);
static BOOL WINAPI hook_SetFilePointerEx(HANDLE, LARGE_INTEGER,
                                         PLARGE_INTEGER, DWORD);
static DWORD WINAPI hook_SetFilePointer(HANDLE, LONG, PLONG, DWORD);
static BOOL WINAPI hook_CloseHandle(HANDLE);

static BOOL CALLBACK hook_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_hook_lock);
    memset(g_handles, 0, sizeof(g_handles));
    memset(g_patches, 0, sizeof(g_patches));
    g_patch_count = 0;
    return TRUE;
}

static int hook_path_matches(const wchar_t *path)
{
    if (!path || !g_prefix_on) {
        return 0;
    }
    if (wcsncmp(path, L"\\\\.\\", 4) == 0) {
        return 0;
    }
    if (_wcsnicmp(path, L"\\\\?\\pipe\\", 8) == 0) {
        return 0;
    }
    if (g_prefix[0] == 0) {
        return 1;
    }
    size_t plen = wcslen(g_prefix);
    return _wcsnicmp(path, g_prefix, plen) == 0;
}

static int hook_track_add(HANDLE h, int skip_success, int unbuffered)
{
    int ok = 0;
    EnterCriticalSection(&g_hook_lock);
    for (int i = 0; i < FS_IOCP_HOOK_HANDLES; i++) {
        if (!g_handles[i].used) {
            g_handles[i].used = 1;
            g_handles[i].h = h;
            g_handles[i].pos = 0;
            g_handles[i].skip_success = skip_success;
            g_handles[i].unbuffered = unbuffered;
            ok = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_hook_lock);
    return ok;
}

static void hook_track_remove(HANDLE h)
{
    EnterCriticalSection(&g_hook_lock);
    for (int i = 0; i < FS_IOCP_HOOK_HANDLES; i++) {
        if (g_handles[i].used && g_handles[i].h == h) {
            g_handles[i].used = 0;
            break;
        }
    }
    LeaveCriticalSection(&g_hook_lock);
}

/* Reserve n bytes at the tracked sequential position. Returns 1 if tracked.
 * skip_success/unbuffered (optional) receive the handle's mode flags. */
static int hook_track_reserve(HANDLE h, uint64_t n, uint64_t *pos,
                              int *skip_success, int *unbuffered)
{
    int found = 0;
    EnterCriticalSection(&g_hook_lock);
    for (int i = 0; i < FS_IOCP_HOOK_HANDLES; i++) {
        if (g_handles[i].used && g_handles[i].h == h) {
            *pos = g_handles[i].pos;
            g_handles[i].pos += n;
            if (skip_success) {
                *skip_success = g_handles[i].skip_success;
            }
            if (unbuffered) {
                *unbuffered = g_handles[i].unbuffered;
            }
            found = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_hook_lock);
    return found;
}

/* Adjust the reserved range after a successful short read/write. */
static void hook_track_finish(HANDLE h, uint64_t pos, uint64_t n,
                              uint64_t done)
{
    if (done == n) {
        return;
    }
    EnterCriticalSection(&g_hook_lock);
    for (int i = 0; i < FS_IOCP_HOOK_HANDLES; i++) {
        if (g_handles[i].used && g_handles[i].h == h) {
            if (g_handles[i].pos == pos + n) {
                g_handles[i].pos = pos + done;
            }
            break;
        }
    }
    LeaveCriticalSection(&g_hook_lock);
}

static void hook_track_restore(HANDLE h, uint64_t pos, uint64_t n)
{
    EnterCriticalSection(&g_hook_lock);
    for (int i = 0; i < FS_IOCP_HOOK_HANDLES; i++) {
        if (g_handles[i].used && g_handles[i].h == h) {
            if (g_handles[i].pos == pos + n) {
                g_handles[i].pos = pos;
            }
            break;
        }
    }
    LeaveCriticalSection(&g_hook_lock);
}

static void hook_track_update_abs(HANDLE h, uint64_t pos)
{
    EnterCriticalSection(&g_hook_lock);
    for (int i = 0; i < FS_IOCP_HOOK_HANDLES; i++) {
        if (g_handles[i].used && g_handles[i].h == h) {
            g_handles[i].pos = pos;
            break;
        }
    }
    LeaveCriticalSection(&g_hook_lock);
}

static int hook_track_get_pos(HANDLE h, uint64_t *pos)
{
    int found = 0;
    EnterCriticalSection(&g_hook_lock);
    for (int i = 0; i < FS_IOCP_HOOK_HANDLES; i++) {
        if (g_handles[i].used && g_handles[i].h == h) {
            *pos = g_handles[i].pos;
            found = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_hook_lock);
    return found;
}

static HANDLE hook_finish_create(HANDLE h, DWORD flags)
{
    if (h == INVALID_HANDLE_VALUE) {
        return h;
    }
    int rc = cogo_fs_iocp_start();
    if (rc != 0) {
        DWORD e = (DWORD)(-rc);
        p_CloseHandle(h);
        SetLastError(e);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE port = cogo_win_iocp_port();
    if (!port || !CreateIoCompletionPort(h, port, COGO_WIN_IOCP_KEY_FILE, 0)) {
        DWORD e = port ? GetLastError() : ERROR_INVALID_HANDLE;
        p_CloseHandle(h);
        SetLastError(e);
        return INVALID_HANDLE_VALUE;
    }
    int skip_success = enable_skip_on_success(h);
    int unbuffered = (flags & FILE_FLAG_NO_BUFFERING) != 0;
    if (!hook_track_add(h, skip_success, unbuffered)) {
        p_CloseHandle(h);
        SetLastError(ERROR_TOO_MANY_OPEN_FILES);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

static HANDLE WINAPI hook_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess,
                                       DWORD dwShareMode,
                                       LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                                       DWORD dwCreationDisposition,
                                       DWORD dwFlagsAndAttributes,
                                       HANDLE hTemplateFile)
{
    if (!atomic_load(&g_hook_on) || !hook_path_matches(lpFileName)) {
        return p_CreateFileW(lpFileName, dwDesiredAccess, dwShareMode,
                             lpSecurityAttributes, dwCreationDisposition,
                             dwFlagsAndAttributes, hTemplateFile);
    }
    HANDLE h = p_CreateFileW(lpFileName, dwDesiredAccess, dwShareMode,
                             lpSecurityAttributes, dwCreationDisposition,
                             dwFlagsAndAttributes | FILE_FLAG_OVERLAPPED,
                             hTemplateFile);
    return hook_finish_create(h, dwFlagsAndAttributes);
}

static HANDLE WINAPI hook_CreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess,
                                       DWORD dwShareMode,
                                       LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                                       DWORD dwCreationDisposition,
                                       DWORD dwFlagsAndAttributes,
                                       HANDLE hTemplateFile)
{
    if (!atomic_load(&g_hook_on) || !lpFileName) {
        return p_CreateFileA(lpFileName, dwDesiredAccess, dwShareMode,
                             lpSecurityAttributes, dwCreationDisposition,
                             dwFlagsAndAttributes, hTemplateFile);
    }
    wchar_t wpath[FS_IOCP_PREFIX_WCHARS];
    int wn = MultiByteToWideChar(CP_ACP, 0, lpFileName, -1, wpath,
                                 FS_IOCP_PREFIX_WCHARS);
    if (wn <= 0 || !hook_path_matches(wpath)) {
        return p_CreateFileA(lpFileName, dwDesiredAccess, dwShareMode,
                             lpSecurityAttributes, dwCreationDisposition,
                             dwFlagsAndAttributes, hTemplateFile);
    }
    HANDLE h = p_CreateFileA(lpFileName, dwDesiredAccess, dwShareMode,
                             lpSecurityAttributes, dwCreationDisposition,
                             dwFlagsAndAttributes | FILE_FLAG_OVERLAPPED,
                             hTemplateFile);
    return hook_finish_create(h, dwFlagsAndAttributes);
}

static BOOL WINAPI hook_ReadFile(HANDLE hFile, LPVOID lpBuffer,
                                  DWORD nNumberOfBytesToRead,
                                  LPDWORD lpNumberOfBytesRead,
                                  LPOVERLAPPED lpOverlapped)
{
    if (!atomic_load(&g_hook_on) || lpOverlapped != NULL) {
        return p_ReadFile(hFile, lpBuffer, nNumberOfBytesToRead,
                          lpNumberOfBytesRead, lpOverlapped);
    }
    if (nNumberOfBytesToRead == 0) {
        return p_ReadFile(hFile, lpBuffer, 0, lpNumberOfBytesRead, NULL);
    }
    uint64_t pos = 0;
    int skip_success = 0;
    int unbuffered = 0;
    if (!hook_track_reserve(hFile, nNumberOfBytesToRead, &pos, &skip_success,
                            &unbuffered)) {
        return p_ReadFile(hFile, lpBuffer, nNumberOfBytesToRead,
                          lpNumberOfBytesRead, NULL);
    }
    size_t got = 0;
    int rc = iocp_read_handle(hFile, lpBuffer, nNumberOfBytesToRead, pos, &got,
                              skip_success, !unbuffered);
    if (rc != 0) {
        hook_track_restore(hFile, pos, nNumberOfBytesToRead);
        if (lpNumberOfBytesRead) {
            *lpNumberOfBytesRead = 0;
        }
        SetLastError((DWORD)(-rc));
        return FALSE;
    }
    hook_track_finish(hFile, pos, nNumberOfBytesToRead, got);
    if (lpNumberOfBytesRead) {
        *lpNumberOfBytesRead = (DWORD)got;
    }
    return TRUE;
}

static BOOL WINAPI hook_WriteFile(HANDLE hFile, LPCVOID lpBuffer,
                                   DWORD nNumberOfBytesToWrite,
                                   LPDWORD lpNumberOfBytesWritten,
                                   LPOVERLAPPED lpOverlapped)
{
    if (!atomic_load(&g_hook_on) || lpOverlapped != NULL) {
        return p_WriteFile(hFile, lpBuffer, nNumberOfBytesToWrite,
                           lpNumberOfBytesWritten, lpOverlapped);
    }
    if (nNumberOfBytesToWrite == 0) {
        return p_WriteFile(hFile, lpBuffer, 0, lpNumberOfBytesWritten, NULL);
    }
    uint64_t pos = 0;
    int skip_success = 0;
    int unbuffered = 0;
    if (!hook_track_reserve(hFile, nNumberOfBytesToWrite, &pos, &skip_success,
                            &unbuffered)) {
        return p_WriteFile(hFile, lpBuffer, nNumberOfBytesToWrite,
                           lpNumberOfBytesWritten, NULL);
    }
    size_t put = 0;
    int rc = iocp_write_handle(hFile, lpBuffer, nNumberOfBytesToWrite, pos,
                               &put, skip_success, !unbuffered);
    if (rc != 0) {
        hook_track_restore(hFile, pos, nNumberOfBytesToWrite);
        if (lpNumberOfBytesWritten) {
            *lpNumberOfBytesWritten = 0;
        }
        SetLastError((DWORD)(-rc));
        return FALSE;
    }
    hook_track_finish(hFile, pos, nNumberOfBytesToWrite, put);
    if (lpNumberOfBytesWritten) {
        *lpNumberOfBytesWritten = (DWORD)put;
    }
    return TRUE;
}

static BOOL WINAPI hook_SetFilePointerEx(HANDLE hFile, LARGE_INTEGER liDistanceToMove,
                                         PLARGE_INTEGER lpNewFilePointer,
                                         DWORD dwMoveMethod)
{
    BOOL ok = p_SetFilePointerEx(hFile, liDistanceToMove, lpNewFilePointer,
                                 dwMoveMethod);
    if (!ok || !atomic_load(&g_hook_on)) {
        return ok;
    }
    if (dwMoveMethod == FILE_BEGIN) {
        int64_t np = liDistanceToMove.QuadPart;
        if (lpNewFilePointer && lpNewFilePointer->QuadPart >= 0) {
            np = lpNewFilePointer->QuadPart;
        }
        if (np >= 0) {
            hook_track_update_abs(hFile, (uint64_t)np);
        }
        return ok;
    }
    uint64_t oldpos = 0;
    if (!hook_track_get_pos(hFile, &oldpos)) {
        return ok;
    }
    int64_t base = 0;
    if (dwMoveMethod == FILE_CURRENT) {
        base = (int64_t)oldpos;
    } else if (dwMoveMethod == FILE_END) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(hFile, &sz)) {
            return ok;
        }
        base = sz.QuadPart;
    } else {
        return ok;
    }
    int64_t np = base + liDistanceToMove.QuadPart;
    if (lpNewFilePointer && lpNewFilePointer->QuadPart >= 0) {
        np = lpNewFilePointer->QuadPart;
    }
    if (np >= 0) {
        hook_track_update_abs(hFile, (uint64_t)np);
    }
    return ok;
}

static DWORD WINAPI hook_SetFilePointer(HANDLE hFile, LONG lDistanceToMove,
                                        PLONG lpDistanceToMoveHigh,
                                        DWORD dwMoveMethod)
{
    DWORD r = p_SetFilePointer(hFile, lDistanceToMove, lpDistanceToMoveHigh,
                               dwMoveMethod);
    if (r == INVALID_SET_FILE_POINTER || !atomic_load(&g_hook_on)) {
        return r;
    }
    int64_t dist = (int64_t)lDistanceToMove;
    if (lpDistanceToMoveHigh) {
        uint64_t hi = (uint32_t)*(lpDistanceToMoveHigh);
        dist = (int64_t)((hi << 32) | (uint32_t)lDistanceToMove);
    }
    if (dwMoveMethod == FILE_BEGIN) {
        if (dist >= 0) {
            hook_track_update_abs(hFile, (uint64_t)dist);
        }
        return r;
    }
    uint64_t oldpos = 0;
    if (!hook_track_get_pos(hFile, &oldpos)) {
        return r;
    }
    int64_t base = 0;
    if (dwMoveMethod == FILE_CURRENT) {
        base = (int64_t)oldpos;
    } else if (dwMoveMethod == FILE_END) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(hFile, &sz)) {
            return r;
        }
        base = sz.QuadPart;
    } else {
        return r;
    }
    int64_t np = base + dist;
    if (np >= 0) {
        hook_track_update_abs(hFile, (uint64_t)np);
    }
    return r;
}

static BOOL WINAPI hook_CloseHandle(HANDLE hObject)
{
    hook_track_remove(hObject);
    return p_CloseHandle(hObject);
}

static void *hook_proc_for(const char *name)
{
    if (strcmp(name, "CreateFileW") == 0) {
        return (void *)hook_CreateFileW;
    }
    if (strcmp(name, "CreateFileA") == 0) {
        return (void *)hook_CreateFileA;
    }
    if (strcmp(name, "ReadFile") == 0) {
        return (void *)hook_ReadFile;
    }
    if (strcmp(name, "WriteFile") == 0) {
        return (void *)hook_WriteFile;
    }
    if (strcmp(name, "SetFilePointerEx") == 0) {
        return (void *)hook_SetFilePointerEx;
    }
    if (strcmp(name, "SetFilePointer") == 0) {
        return (void *)hook_SetFilePointer;
    }
    if (strcmp(name, "CloseHandle") == 0) {
        return (void *)hook_CloseHandle;
    }
    return NULL;
}

static int patch_module_imports(HMODULE mod)
{
    if (!mod) {
        return 0;
    }
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return 0;
    }
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return 0;
    }
    IMAGE_DATA_DIRECTORY *dir =
        &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir->VirtualAddress == 0 || dir->Size == 0) {
        return 0;
    }
    IMAGE_IMPORT_DESCRIPTOR *imp =
        (IMAGE_IMPORT_DESCRIPTOR *)(base + dir->VirtualAddress);
    for (; imp->Name != 0; imp++) {
        IMAGE_THUNK_DATA *orig =
            (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk
                                             ? imp->OriginalFirstThunk
                                             : imp->FirstThunk));
        IMAGE_THUNK_DATA *first =
            (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; orig->u1.AddressOfData != 0; orig++, first++) {
            if (IMAGE_SNAP_BY_ORDINAL(orig->u1.Ordinal)) {
                continue;
            }
            IMAGE_IMPORT_BY_NAME *ibn =
                (IMAGE_IMPORT_BY_NAME *)(base + orig->u1.AddressOfData);
            void *hook = hook_proc_for((const char *)ibn->Name);
            if (!hook) {
                continue;
            }
            void **slot = (void **)&first->u1.Function;
            if (*slot == hook) {
                continue;
            }
            DWORD oldprot = 0;
            if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE,
                                &oldprot)) {
                continue;
            }
            void *old = *slot;
            if (g_patch_count >= FS_IOCP_HOOK_PATCHES) {
                VirtualProtect(slot, sizeof(void *), oldprot, &oldprot);
                continue;
            }
            g_patches[g_patch_count].slot = slot;
            g_patches[g_patch_count].old = old;
            g_patch_count++;
            *slot = hook;
            VirtualProtect(slot, sizeof(void *), oldprot, &oldprot);
        }
    }
    return 0;
}

int cogo_fs_iocp_hook_install(const char *utf8_prefix)
{
    raw_init();
    if (!p_CreateFileW || !p_ReadFile || !p_WriteFile || !p_SetFilePointerEx ||
        !p_CloseHandle) {
        return -(int)ERROR_CALL_NOT_IMPLEMENTED;
    }
    InitOnceExecuteOnce(&g_hook_once, hook_once_cb, NULL, NULL);
    int rc = cogo_fs_iocp_start();
    if (rc != 0) {
        return rc;
    }

    wchar_t *wp = NULL;
    if (utf8_prefix) {
        wp = utf8_to_wide_alloc(utf8_prefix);
        if (!wp) {
            return -(int)ERROR_INVALID_PARAMETER;
        }
        size_t n = wcslen(wp);
        for (size_t i = 0; i < n; i++) {
            if (wp[i] == L'/') {
                wp[i] = L'\\';
            }
        }
        if (n > 0 && wp[n - 1] != L'\\' && n + 1 < FS_IOCP_PREFIX_WCHARS) {
            wp[n] = L'\\';
            wp[n + 1] = 0;
        }
        if (wcslen(wp) >= FS_IOCP_PREFIX_WCHARS) {
            free(wp);
            return -(int)ERROR_INVALID_PARAMETER;
        }
    }
    EnterCriticalSection(&g_hook_lock);
    if (wp) {
        wcsncpy(g_prefix, wp, FS_IOCP_PREFIX_WCHARS - 1);
        g_prefix[FS_IOCP_PREFIX_WCHARS - 1] = 0;
    } else {
        g_prefix[0] = 0;
    }
    g_prefix_on = 1;
    LeaveCriticalSection(&g_hook_lock);
    free(wp);

    HMODULE mods[1024];
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, (DWORD)sizeof(mods),
                            &needed)) {
        DWORD e = GetLastError();
        EnterCriticalSection(&g_hook_lock);
        g_prefix_on = 0;
        g_prefix[0] = 0;
        LeaveCriticalSection(&g_hook_lock);
        return -(int)e;
    }
    int count = (int)(needed / sizeof(HMODULE));
    if (count > 1024) {
        count = 1024;
    }
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    EnterCriticalSection(&g_hook_lock);
    g_patch_count = 0;
    for (int i = 0; i < count; i++) {
        /* Leave OS core modules alone: kernel32/kernelbase exports may route
         * through their own imports and patching them would recurse into our
         * hook instead of reaching the real implementation. */
        if (mods[i] == k32 || mods[i] == kb || mods[i] == nt) {
            continue;
        }
        patch_module_imports(mods[i]);
    }
    LeaveCriticalSection(&g_hook_lock);
    atomic_store(&g_hook_on, 1);
    return 0;
}

void cogo_fs_iocp_hook_uninstall(void)
{
    raw_init();
    if (!atomic_exchange(&g_hook_on, 0)) {
        return;
    }
    EnterCriticalSection(&g_hook_lock);
    for (int i = g_patch_count - 1; i >= 0; i--) {
        void **slot = g_patches[i].slot;
        if (!slot) {
            continue;
        }
        DWORD oldprot = 0;
        if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &oldprot)) {
            *slot = g_patches[i].old;
            VirtualProtect(slot, sizeof(void *), oldprot, &oldprot);
        }
    }
    g_patch_count = 0;
    g_prefix_on = 0;
    g_prefix[0] = 0;
    memset(g_handles, 0, sizeof(g_handles));
    LeaveCriticalSection(&g_hook_lock);
}
