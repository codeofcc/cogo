/*
 * cogo/trace.h - white-box path probes for the test suite.
 *
 * COGO_TP(id) marks "this code path was instantiated" by bumping a counter.
 * Product builds (default) expand it to nothing: zero cost, zero output, no
 * diagnostics in the library - the m13 "no diag in library" policy is about
 * product-build output; this header compiles away entirely unless the test
 * build defines COGO_TEST_TRACE=1.
 *
 * The test side (tests/unit) reads cogo_tp[] to assert that a specific
 * branch actually ran, and dumps the array to a log file at exit. Plain
 * function calls + plain counters: no compiler instrumentation runtime, so
 * nothing to conflict with fcontext stack switching.
 */
#ifndef COGO_TRACE_H
#define COGO_TRACE_H

#if COGO_TEST_TRACE

#include <stddef.h>

#define COGO_TP_MAX 64

extern unsigned long cogo_tp[COGO_TP_MAX];

/* bump a probe; usable on any stack (coroutine or worker) */
#define COGO_TP(id) ((void)(cogo_tp[id]++))

/* probe ids - keep in sync with tests/unit/unit_trace.h */
enum {
    TP_CHAN_PUSH_RING = 0,   /* push: element buffered in ring */
    TP_CHAN_PUSH_PARK,       /* push: parked on full ring (chan_push_park) */
    TP_CHAN_PUSH_OS,         /* push: delivered to OS-thread popq (chan_push_os) */
    TP_CHAN_POP_RING,        /* pop: element taken from ring buffer */
    TP_CHAN_POP_FAST_PARK,   /* pop: parked, later delivered (fast path) */
    TP_CHAN_POP_OS,          /* pop: OS-thread path registered popq */
    TP_CHAN_CLOSE_DRAIN,     /* close: buffered elements discarded (count=0) */
    TP_SPSC_PUSH_DIRECT,     /* spsc: writer handed off directly to reader */
    TP_SPSC_PUSH_PARK,       /* spsc: writer parked on full buffer */
    TP_SPSC_POP_DIRECT,      /* spsc: reader took element directly */
    TP_SPSC_POP_PARK,        /* spsc: reader parked on empty buffer */
    TP_SCHED_WAKE_RUNNING,   /* wakeup: target observed RUNNING -> dropped (one-shot contract) */
    TP_SCHED_WAKE_SUSPENDING,/* wakeup: target in SUSPENDING -> token consumed */
    TP_SCHED_WAKE_STEAL,     /* worker stole a task from another queue */
    TP_SCHED_WORKER_IDLE,    /* worker went idle (no runnable tasks) */
    TP_SYNC_MUTEX_FAST,      /* mutex acquired uncontended */
    TP_SYNC_MUTEX_CONTENDED, /* mutex acquisition contended */
    TP_TIMER_FIRE_EXPIRED,   /* timer callback fired on expiry */
    TP_TIMER_CANCEL_HIT,     /* cancel removed a pending timer */
    TP_TIMER_CANCEL_MISS,    /* cancel: id not found (already fired/epoch stale) */
    TP_NETIO_READ_FAST,      /* net read: data already available */
    TP_NETIO_READ_WOULD_BLOCK, /* net read: EAGAIN, parked in poller */
    TP_NETIO_WRITE_FAST,     /* net write: buffer drained immediately */
    TP_NETIO_WRITE_WOULD_BLOCK, /* net write: EAGAIN, parked in poller */
    COGO_TP_MAX_IDS
};

#else /* !COGO_TEST_TRACE */

#define COGO_TP(id) ((void)0)

#endif /* COGO_TEST_TRACE */

#endif /* COGO_TRACE_H */
