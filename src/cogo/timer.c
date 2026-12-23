/* cogo/timer.c - timer sets, deadlines, pacers, and the suspension
 * plumbing built on them (sleep_*, suspend_until/for).
 *
 * One machine serves both faces the header promises:
 *   - PUBLIC entries run a callback AS A COROUTINE (cogo_timer_at/after);
 *   - WAKE entries wake a suspended coroutine (cogo_wakeup_now) - these are
 *     how suspend_until/for, sleep_*, and the pacer get their deadline.
 *
 * Driver: on Linux full-library builds each timer set creates a timerfd
 * registered on reactor 0 of the shared epoll reactor in netio.c; the
 * reactor callback drains the timerfd, dispatches due entries and re-arms
 * for the next heap top (no per-set thread). On Windows each timer set
 * registers a poll node with the process-wide IOCP hub
 * (win_iocp_internal.c, shared with file and socket completions); the hub
 * reactor dispatches due entries and folds the nearest deadline into its
 * GQCS/control-event timeout (no per-set thread). Core-only builds that do
 * not link netio.c/win_iocp_internal.c, and other platforms, fall back to
 * one dedicated thread per timer set parked in timed wait on the nearest
 * deadline (os.h). timer.h alone_thread(0) is still recorded but dispatch
 * shape is the same either way in v0.1; the flag is validated, and the
 * fallback thread remains available for every build.
 *
 * Lock ordering: ts->mu -> cogo_g_lock, one-way (dispatch calls
 * cogo_go / cogo_wakeup_now which take g_lock; nothing under g_lock ever
 * touches a timer set). Same shape as ch->mu -> g_lock in chan.c.
 *
 * The cond is set to CLOCK_MONOTONIC: deadlines are monotonic microseconds
 * (cogo_now_us), and a wall-clock step must not fire every timer early or
 * never.
 */
#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1 /* timerfd_* declarations */
#endif
#endif
#define _POSIX_C_SOURCE 200809L /* pthread_condattr_setclock */

#include "cogo/timer.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal.h"
#include "os.h"

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__BIONIC__)
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include "reactor_internal.h"
#define COGO_TIMER_SHARED_REACTOR 1
/* Weak so core-only builds/tests that do not link netio.c keep the
 * dedicated timer thread; full library builds resolve these to netio.c's
 * shared epoll reactor (reactor 0). */
extern int cogo_reactor_source_add(cogo_reactor_source *src)
    __attribute__((weak));
extern void cogo_reactor_source_del(cogo_reactor_source *src)
    __attribute__((weak));
#else
#define COGO_TIMER_SHARED_REACTOR 0
#endif

/* Windows: timer sets poll their heap top from the process-wide IOCP hub
 * reactor (win_iocp_internal.c); no per-set OS thread is created.  The
 * dedicated timer_thread below stays as the fallback when the hub cannot
 * start. */
#if defined(_WIN32)
#include "win_iocp_internal.h"
#define COGO_TIMER_IOCP_HUB 1
#else
#define COGO_TIMER_IOCP_HUB 0
#endif

/* ---------------------------------------------------------------- */
/* timer set: min-heap of entries + shared-reactor (or thread) driver */
/* ---------------------------------------------------------------- */

enum { TENTRY_PUBLIC = 0, TENTRY_WAKE = 1 };

typedef struct tentry {
    cogo_us at_us;
    uint64_t id;
    int kind;
    int canceled; /* lazy delete: skipped at dispatch, freed there */
    union {
        struct {
            cogo_timer_fn fn;
            void *ctx;
        } pub;
        cogo_suspend_token tok; /* WAKE: who to resume */
    } u;
} tentry;

struct cogo_timer_set {
    cogo_os_mu mu;
    cogo_os_cv cv; /* CLOCK_MONOTONIC */
    cogo_os_thread thread;
    int thread_alive;
    int stopping;
    int alone; /* recorded; see v0.1 note at the top */
    cogo_scheduler *sched; /* owning scheduler (NULL -> default) */
#if COGO_TIMER_SHARED_REACTOR
    int timerfd;       /* -1 until the shared reactor driver is armed */
    int shared_driver; /* 1 while rsrc is registered on reactor 0 */
    cogo_reactor_source rsrc;
#endif
#if COGO_TIMER_IOCP_HUB
    int hub_driver; /* 1 while hub_node is polled by the IOCP hub reactor */
    cogo_win_iocp_timer_node hub_node; /* immutable list link, never freed */
#endif

    uint64_t next_id; /* monotonic, never reused -> epoch stays 0 */
    size_t pending;   /* scheduled, not yet fired, not canceled */

    tentry **heap; /* min-heap by at_us */
    size_t heap_len, heap_cap;
};

/* Min-heap primitives, ordered by at_us (ts->mu held). */

static void heap_swap(tentry **h, size_t a, size_t b)
{
    tentry *t = h[a];
    h[a] = h[b];
    h[b] = t;
}

/* Min-heap sift on at_us: bubble i up toward the root. */
static void heap_sift_up(tentry **h, size_t i)
{
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (h[i]->at_us >= h[p]->at_us) {
            break;
        }
        heap_swap(h, i, p);
        i = p;
    }
}

/* Min-heap sift on at_us: push node i down, picking the smaller child. */
static void heap_sift_down(tentry **h, size_t n, size_t i)
{
    for (;;) {
        size_t l = 2 * i + 1, r = 2 * i + 2, m = i;
        if (l < n && h[l]->at_us < h[m]->at_us) {
            m = l;
        }
        if (r < n && h[r]->at_us < h[m]->at_us) {
            m = r;
        }
        if (m == i) {
            break;
        }
        heap_swap(h, i, m);
        i = m;
    }
}

/* Free every pending entry and reset the heap (ts->mu held). Used on
 * set_stop: pending timers are cancelled, never fired after stop. */
static void ts_free_all_locked(cogo_timer_set *ts)
{
    for (size_t i = 0; i < ts->heap_len; i++) {
        free(ts->heap[i]);
    }
    ts->heap_len = 0;
    ts->pending = 0;
}

/* Absolute CLOCK_MONOTONIC timespec from monotonic microseconds. */
static void abs_timespec_us(cogo_us us, struct timespec *out)
{
    /* Negative absolute deadlines are past times; clamp so timedwait never
     * sees a negative tv_nsec (EINVAL -> timer thread busy-loop). */
    if (us < 0) {
        us = 0;
    }
    out->tv_sec = (time_t)(us / 1000000);
    out->tv_nsec = (long)((us % 1000000) * 1000);
}

#if COGO_TIMER_SHARED_REACTOR
/*
 * Arm the shared reactor's timerfd for the current heap top (or disarm it
 * when the heap is empty).  Caller holds ts->mu.  Deadlines are monotonic
 * microseconds; timerfd takes a relative monotonic interval, so a due or
 * past deadline arms 1ns rather than 0 (0 would disarm the timer).
 */
static void timer_shared_arm_locked(cogo_timer_set *ts)
{
    if (!ts->shared_driver || ts->timerfd < 0) {
        return;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    if (!ts->stopping && ts->heap_len > 0) {
        cogo_us now = cogo_now_us();
        cogo_us d = (ts->heap[0]->at_us > now) ? ts->heap[0]->at_us - now : 0;
        if (d <= 0) {
            its.it_value.tv_nsec = 1;
        } else {
            its.it_value.tv_sec = (time_t)(d / 1000000);
            its.it_value.tv_nsec = (long)((d % 1000000) * 1000);
        }
    }
    (void)timerfd_settime(ts->timerfd, 0, &its, NULL);
}
#endif

/* Wake the current driver after the heap top may have changed.  Shared
 * mode re-arms timerfd; thread mode broadcasts the condvar. */
static void ts_rearm_locked(cogo_timer_set *ts)
{
#if COGO_TIMER_IOCP_HUB
    if (ts->hub_driver) {
        cogo_win_iocp_kick();
        return;
    }
#endif
#if COGO_TIMER_SHARED_REACTOR
    if (ts->shared_driver) {
        timer_shared_arm_locked(ts);
        return;
    }
#endif
    cogo_os_cv_bcast(&ts->cv);
}

/* Dispatch every due entry.  Stays under ts->mu on purpose (except the
 * PUBLIC cogo_go_with publish, matching the original timer thread): the
 * pop + wake must be atomic with respect to cancel() so that
 * suspend_until can trust cancel()'s 1/0 as "timer fired or not".
 * ts->mu -> g_lock is a one-way order (see top). */
static void ts_dispatch_due_locked(cogo_timer_set *ts)
{
    cogo_us now = cogo_now_us();
    while (ts->heap_len > 0 && ts->heap[0]->at_us <= now) {
        tentry *e = ts->heap[0];
        ts->heap[0] = ts->heap[ts->heap_len - 1];
        ts->heap_len--;
        heap_sift_down(ts->heap, ts->heap_len, 0);

        if (e->canceled) {
            free(e);
            continue;
        }
        ts->pending--;
        if (e->kind == TENTRY_PUBLIC) {
            cogo_os_mu_unlock(&ts->mu);
            cogo_go_opts opts;
            memset(&opts, 0, sizeof(opts));
            opts.scheduler = ts->sched;
            cogo_go_with(&opts, e->u.pub.fn, e->u.pub.ctx);
            free(e);
            cogo_os_mu_lock(&ts->mu);
            if (ts->stopping) {
                break;
            }
        } else {
            cogo_wakeup_now(e->u.tok); /* guaranteed delivery */
            free(e);
        }
        now = cogo_now_us();
    }
}

/* Dedicated timer thread body (alone-thread fallback): wait on the cv until
 * the earliest at_us, dispatch due entries as coroutines, exit when
 * stopping. Freed heap entries on the way out. */
static void *timer_thread(void *arg)
{
    cogo_timer_set *ts = (cogo_timer_set *)arg;
    cogo_os_mu_lock(&ts->mu);
    for (;;) {
        if (ts->stopping) {
            break;
        }
        if (ts->heap_len == 0) {
            cogo_os_cv_wait(&ts->cv, &ts->mu);
            continue;
        }

#if defined(_WIN32)
        /* Native path: relative-ms timed wait (see os.h). r=0 -> signaled
         * (recheck heap top: a nearer deadline may have been inserted),
         * r=ETIMEDOUT -> dispatch due entries. Both continue below. */
        cogo_us now0 = cogo_now_us();
        unsigned long long ms =
            (ts->heap[0]->at_us > now0) ? (ts->heap[0]->at_us - now0) / 1000 + 1 : 0;
        if (ms > 0x7FFFFFFFULL) {
            ms = 0x7FFFFFFFULL;
        }
        int r = cogo_os_cv_wait_for(&ts->cv, &ts->mu, (long)ms);
        if (r != 0) {
            r = ETIMEDOUT;
        }
#else
        struct timespec deadline;
        abs_timespec_us(ts->heap[0]->at_us, &deadline);
        int r = pthread_cond_timedwait(&ts->cv, &ts->mu, &deadline);
#endif
        if (ts->stopping) {
            break;
        }
        if (r != ETIMEDOUT && r != 0) {
            continue; /* spurious: re-read the heap top */
        }
        ts_dispatch_due_locked(ts);
    }
    ts_free_all_locked(ts);
    cogo_os_mu_unlock(&ts->mu);
    return NULL;
}

#if COGO_TIMER_SHARED_REACTOR
/* Shared-reactor callback: timerfd readability on reactor 0.  Drains the
 * expiration count, dispatches due entries, re-arms for the next top. */
static void timer_shared_cb(void *arg)
{
    cogo_timer_set *ts = (cogo_timer_set *)arg;
    cogo_os_mu_lock(&ts->mu);
    if (ts->stopping || !ts->shared_driver || ts->timerfd < 0) {
        cogo_os_mu_unlock(&ts->mu);
        return;
    }
    for (;;) {
        uint64_t exp = 0;
        ssize_t r = read(ts->timerfd, &exp, sizeof(exp));
        if (r == (ssize_t)sizeof(exp)) {
            continue;
        }
        if (r < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    ts_dispatch_due_locked(ts);
    if (!ts->stopping) {
        timer_shared_arm_locked(ts);
    }
    cogo_os_mu_unlock(&ts->mu);
}
#endif

#if COGO_TIMER_IOCP_HUB
/* IOCP-hub callback for one timer set: runs on the shared hub reactor thread.
 * Dispatches due entries and reports the wait until the next heap top so the
 * reactor's GQCS/control-event timeout wakes precisely for this set.  The set
 * must stay alive for the process lifetime because hub_node remains linked
 * after cogo_timer_set_stop() (stop clears hub_driver so this becomes a
 * no-op).  Caller (hub) holds no timer locks; ts->mu -> g_lock order holds
 * because ts_dispatch_due_locked is the same dispatch path as the thread. */
static void timer_hub_poll(void *arg, unsigned long long *next_wait_ms)
{
    cogo_timer_set *ts = (cogo_timer_set *)arg;
    cogo_os_mu_lock(&ts->mu);
    if (ts->hub_driver && !ts->stopping) {
        ts_dispatch_due_locked(ts);
        if (!ts->stopping && ts->heap_len > 0) {
            cogo_us now = cogo_now_us();
            cogo_us top = ts->heap[0]->at_us;
            unsigned long long ms;
            if (top <= now) {
                ms = 0;
            } else {
                uint64_t d = (uint64_t)top - (uint64_t)now;
                ms = d / 1000 + ((d % 1000) ? 1 : 0);
            }
            if (ms > 0x7FFFFFFFULL) {
                ms = 0x7FFFFFFFULL;
            }
            if (ms < *next_wait_ms) {
                *next_wait_ms = ms;
            }
        }
    }
    cogo_os_mu_unlock(&ts->mu);
}
#endif

/* cv with CLOCK_MONOTONIC so an NTP/step never moves a timer wait. */
static void condattr_monotonic(cogo_os_cv *cv)
{
#if defined(_WIN32)
    /* Native CONDITION_VARIABLE: clock-agnostic (waiters supply relative
     * ms), no attr plumbing needed. */
    InitializeConditionVariable(cv);
#else
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(cv, &ca);
    pthread_condattr_destroy(&ca);
#endif
}

/* Allocate + init a timer set (g_lock held). */
static cogo_timer_set *ts_create_locked(cogo_scheduler *sched)
{
    cogo_timer_set *ts = calloc(1, sizeof(*ts));
    if (!ts) {
        return NULL;
    }
    ts->sched = sched;
    cogo_os_mu_init(&ts->mu);
    condattr_monotonic(&ts->cv);
#if COGO_TIMER_SHARED_REACTOR
    ts->timerfd = -1;
#endif
    return ts;
}

/* Start a timer driver if not alive (ts->mu held); 0 ok, -1 on failure.
 * Windows builds prefer the process-wide IOCP hub poll node (no dedicated
 * thread); Linux/full-library builds prefer the shared reactor's timerfd
 * (no dedicated thread); core-only builds without the hub/netio.c, and other
 * platforms, fall back to the dedicated timer thread. */
static int ts_spawn_thread_locked(cogo_timer_set *ts)
{
    if (ts->thread_alive) {
        return 0;
    }
#if COGO_TIMER_IOCP_HUB
    if (ts->hub_driver) {
        return 0;
    }
    if (cogo_win_iocp_start() == 0) {
        ts->hub_driver = 1;
        cogo_win_iocp_timer_register(&ts->hub_node, ts, timer_hub_poll);
        return 0;
    }
#endif
#if COGO_TIMER_SHARED_REACTOR
    if (ts->shared_driver) {
        return 0;
    }
    if (cogo_reactor_source_add != NULL && cogo_reactor_source_del != NULL) {
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (fd >= 0) {
            memset(&ts->rsrc, 0, sizeof(ts->rsrc));
            ts->rsrc.fd = fd;
            ts->rsrc.events = EPOLLIN;
            ts->rsrc.cb = timer_shared_cb;
            ts->rsrc.arg = ts;
            if (cogo_reactor_source_add(&ts->rsrc) == 0) {
                ts->timerfd = fd;
                ts->shared_driver = 1;
                return 0;
            }
            close(fd);
        }
    }
#endif
    if (cogo_os_thread_create(&ts->thread, timer_thread, ts) != 0) {
        return -1;
    }
    ts->thread_alive = 1;
    return 0;
}

COGO_EXPORT cogo_timer_set *cogo_scheduler_timer(cogo_scheduler *s)
{
    if (!s) {
        return NULL;
    }
    /* s->timer_set goes NULL -> value exactly once; guard the race with
     * a process-wide mutex (creation is rare, the fast path is a read). */
    static cogo_os_mu once_mu = COGO_OS_MU_INIT;
    cogo_os_mu_lock(&once_mu);
    if (!s->timer_set) {
        cogo_timer_set *ts = ts_create_locked(s);
        if (ts && ts_spawn_thread_locked(ts) == 0) {
            s->timer_set = ts;
        } else {
            free(ts);
        }
    }
    cogo_os_mu_unlock(&once_mu);
    return (cogo_timer_set *)s->timer_set;
}

COGO_EXPORT cogo_timer_set *cogo_default_timer(void)
{
    return cogo_scheduler_timer(cogo_default_scheduler());
}

COGO_EXPORT cogo_result cogo_timer_set_alone_thread(cogo_timer_set *ts, int alone)
{
    if (!ts || (alone != 0 && alone != 1)) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&ts->mu);
    ts->alone = alone; /* recorded; dispatch shape is the timerfd driver on
                        * Linux shared-reactor builds, or the fallback
                        * dedicated thread - see top comment */
    cogo_os_mu_unlock(&ts->mu);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_timer_set_stop(cogo_timer_set *ts)
{
    if (!ts) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&ts->mu);
    int alive = ts->thread_alive;
#if COGO_TIMER_IOCP_HUB
    int hub = ts->hub_driver;
    ts->hub_driver = 0;
#endif
#if COGO_TIMER_SHARED_REACTOR
    int shared = ts->shared_driver;
    int shared_fd = ts->timerfd;
    ts->shared_driver = 0;
    ts->timerfd = -1;
#endif
    ts->stopping = 1;
    /* Cancel every pending entry; for WAKE entries (coroutine deadline
     * waits) also deliver the wake now, otherwise a coroutine parked in
     * suspend_until on this set would sleep forever after stop() joined
     * the timer thread.  ts->mu -> g_lock is the legal order. */
    for (size_t i = 0; i < ts->heap_len; i++) {
        tentry *e = ts->heap[i];
        if (e->canceled) {
            continue;
        }
        e->canceled = 1;
        if (ts->pending > 0) {
            ts->pending--;
        }
        if (e->kind == TENTRY_WAKE) {
            cogo_wakeup_now(e->u.tok);
        }
    }
    cogo_os_cv_bcast(&ts->cv);
    cogo_os_mu_unlock(&ts->mu);

#if COGO_TIMER_IOCP_HUB
    if (hub) {
        /* The node stays linked in the hub's process-lifetime timer list;
         * timer_hub_poll sees hub_driver == 0 and ignores the set.  Wake the
         * reactor so it drops this set's deadline from its next wait.  The
         * timer set itself must remain allocated (owned by its scheduler). */
        cogo_win_iocp_kick();
    }
#endif
#if COGO_TIMER_SHARED_REACTOR
    if (shared) {
        cogo_reactor_source_del(&ts->rsrc);
        /* Keep rsrc.cb/arg intact: the reactor may still be holding a
         * stale epoll event that reads them after source_del. */
        if (shared_fd >= 0) {
            close(shared_fd);
        }
    }
#endif
    if (alive) {
        cogo_os_thread_join(ts->thread);
        ts->thread_alive = 0;
    }
    /* The thread frees the heap on its way out; free again defensively for
     * the never-started case (ts_free_all_locked is idempotent). */
    cogo_os_mu_lock(&ts->mu);
    ts_free_all_locked(ts);
    cogo_os_mu_unlock(&ts->mu);
    return COGO_OK;
}

/* ---------------------------------------------------------------- */
/* scheduling                                                        */
/* ---------------------------------------------------------------- */

/* Shared body of at/after/after_ms and the internal wake arms: allocate an
 * entry, heap-insert, {0,0} on OOM or a stopped set (cogo_last_error says
 * which). `tok` != zero-token makes it a self-wake arm for suspend_until. */
static cogo_timer_id timer_add(cogo_timer_set *ts, cogo_us at_us, int kind,
                               cogo_timer_fn fn, void *ctx,
                               cogo_suspend_token tok)
{
    cogo_timer_id bad = {0, 0};
    tentry *e = calloc(1, sizeof(*e));
    if (!e) {
        cogo_set_last_error("timer: out of memory");
        return bad;
    }
    /* Negative absolute times are in the past: fire as soon as possible
     * (timer.h contract) rather than feeding a negative tv_nsec to the
     * timedwait. */
    if (at_us < 0) {
        at_us = 0;
    }
    e->at_us = at_us;
    e->kind = kind;
    if (kind == TENTRY_PUBLIC) {
        e->u.pub.fn = fn;
        e->u.pub.ctx = ctx;
    } else {
        e->u.tok = tok;
    }

    cogo_os_mu_lock(&ts->mu);
    if (ts->stopping) {
        cogo_os_mu_unlock(&ts->mu);
        free(e);
        cogo_set_last_error("timer set is stopped");
        return bad;
    }
    if (ts_spawn_thread_locked(ts) != 0) {
        cogo_os_mu_unlock(&ts->mu);
        free(e);
        cogo_set_last_error("timer: cannot start dispatch thread");
        return bad;
    }
    e->id = ++ts->next_id;
    if (ts->heap_len == ts->heap_cap) {
        size_t nc = ts->heap_cap ? ts->heap_cap * 2 : 64;
        tentry **nh = realloc(ts->heap, nc * sizeof(*nh));
        if (!nh) {
            cogo_os_mu_unlock(&ts->mu);
            free(e);
            cogo_set_last_error("timer: out of memory");
            return bad;
        }
        ts->heap = nh;
        ts->heap_cap = nc;
    }
    int was_top = ts->heap_len == 0 || at_us < ts->heap[0]->at_us;
    ts->heap[ts->heap_len++] = e;
    heap_sift_up(ts->heap, ts->heap_len - 1);
    ts->pending++;
    if (was_top) {
        ts_rearm_locked(ts); /* wake the driver to the new top */
    }
    uint64_t id = e->id;
    cogo_os_mu_unlock(&ts->mu);

    cogo_timer_id out = {id, 0};
    return out;
}

COGO_EXPORT cogo_timer_id cogo_timer_at(cogo_timer_set *ts, cogo_us at_us,
                                        cogo_timer_fn fn, void *ctx)
{
    if (!ts || !fn) {
        cogo_set_last_error("timer_at: bad arguments");
        return (cogo_timer_id){0, 0};
    }
    return timer_add(ts, at_us, TENTRY_PUBLIC, fn, ctx, (cogo_suspend_token){0, 0});
}

COGO_EXPORT cogo_timer_id cogo_timer_after(cogo_timer_set *ts, cogo_us delay_us,
                                           cogo_timer_fn fn, void *ctx)
{
    if (!ts || !fn) {
        cogo_set_last_error("timer_after: bad arguments");
        return (cogo_timer_id){0, 0};
    }
    cogo_us now = cogo_now_us();
    cogo_us at = cogo_deadline_add_us(now, delay_us);
    return timer_add(ts, at, TENTRY_PUBLIC, fn, ctx, (cogo_suspend_token){0, 0});
}

COGO_EXPORT cogo_timer_id cogo_timer_after_ms(cogo_timer_set *ts, cogo_ms delay_ms,
                                              cogo_timer_fn fn, void *ctx)
{
    if (delay_ms < 0) {
        cogo_set_last_error("timer_after_ms: negative delay");
        return (cogo_timer_id){0, 0};
    }
    cogo_us delay_us = (delay_ms > COGO_US_MAX / 1000)
                           ? COGO_US_MAX : (cogo_us)delay_ms * 1000;
    return cogo_timer_after(ts, delay_us, fn, ctx);
}

COGO_EXPORT int cogo_timer_cancel(cogo_timer_set *ts, cogo_timer_id id)
{
    if (!ts || id.id == 0) {
        return 0;
    }
    cogo_os_mu_lock(&ts->mu);
    for (size_t i = 0; i < ts->heap_len; i++) {
        if (ts->heap[i]->id == id.id && !ts->heap[i]->canceled) {
            ts->heap[i]->canceled = 1;
            ts->pending--;
            if (i == 0) {
                ts_rearm_locked(ts);
            }
            cogo_os_mu_unlock(&ts->mu);
            return 1; /* cancelled before it started running */
        }
    }
    cogo_os_mu_unlock(&ts->mu);
    return 0; /* already fired (or fired-and-freed), stale id */
}

COGO_EXPORT int cogo_timer_reschedule(cogo_timer_set *ts, cogo_timer_id id,
                                      cogo_us new_at_us)
{
    if (!ts || id.id == 0) {
        return 0;
    }
    cogo_os_mu_lock(&ts->mu);
    for (size_t i = 0; i < ts->heap_len; i++) {
        tentry *e = ts->heap[i];
        if (e->id == id.id && !e->canceled) {
            int was_top = (i == 0);
            e->at_us = new_at_us;
            heap_sift_up(ts->heap, i);
            /* find where it went if it moved up; otherwise sift down */
            size_t j = 0;
            while (j < ts->heap_len && ts->heap[j] != e) {
                j++;
            }
            heap_sift_down(ts->heap, ts->heap_len, j);
            if (ts->heap[0] == e || was_top) {
                ts_rearm_locked(ts);
            }
            cogo_os_mu_unlock(&ts->mu);
            return 1;
        }
    }
    cogo_os_mu_unlock(&ts->mu);
    return 0;
}

COGO_EXPORT size_t cogo_timer_pending(cogo_timer_set *ts)
{
    if (!ts) {
        return 0;
    }
    cogo_os_mu_lock(&ts->mu);
    size_t n = ts->pending;
    cogo_os_mu_unlock(&ts->mu);
    return n;
}

/* ---------------------------------------------------------------- */
/* suspension plumbing: suspend_until/for, sleep_*                   */
/* ---------------------------------------------------------------- */

/* Arm a WAKE entry on the default timer for the CURRENT coroutine and
 * return its id ({0,0} = no default timer / insert failed). The entry
 * wakes the caller at deadline_us unless removed first; pair with
 * cogo_timer_cancel and classify fired/not-fired. Publish-before-suspend
 * (sync invariant 2): call BEFORE parking so the deadline can never miss
 * the park. Coroutine context only. */
cogo_timer_id cogo_timer_arm_wake(cogo_us deadline_us)
{
    cogo_timer_set *ts = cogo_default_timer();
    if (!ts) {
        return (cogo_timer_id){0, 0};
    }
    cogo_suspend_token self = cogo_self_token();
    return timer_add(ts, deadline_us, TENTRY_WAKE, NULL, NULL, self);
}

cogo_result cogo_suspend_until(cogo_us deadline_us, cogo_suspend_token *out)
{
    if (!cogo_in_coroutine()) {
        cogo_set_last_error("suspend_until outside a coroutine");
        return COGO_EPERM;
    }
    cogo_timer_set *ts = cogo_default_timer();
    if (!ts) {
        return COGO_ENOMEM;
    }
    if (deadline_us == COGO_NO_DEADLINE) {
        /* Publish-before-suspend (sync invariant 2): the waker must be
         * able to read *out while we are parked - cogo_suspend()'s own
         * return value only exists at RESUME time. */
        if (out) {
            *out = cogo_self_token();
        }
        cogo_suspend_token t = cogo_suspend();
        (void)t;
        return COGO_OK;
    }

    /* Publish-before-suspend (sync invariant 2): the WAKE entry carries
     * our token into the shared heap BEFORE we suspend, so the deadline
     * can never miss us. *out is likewise published BEFORE suspending:
     * an external waker reads it while we are parked (cogo_suspend()
     * only returns a token at RESUME time). */
    cogo_timer_id tid = cogo_timer_arm_wake(deadline_us);
    if (tid.id == 0) {
        return COGO_ERROR;
    }
    if (out) {
        *out = cogo_self_token();
    }

    cogo_suspend_token t = cogo_suspend();
    (void)t;

    /* timer_set_stop cancels pending entries and wakes their waiters: a
     * stopped set is a terminal cancellation, not a deadline expiry. */
    cogo_os_mu_lock(&ts->mu);
    int stopped = ts->stopping;
    cogo_os_mu_unlock(&ts->mu);
    if (stopped) {
        return COGO_ECANCELED;
    }

    /* 1 = the entry was still in the heap = the deadline did NOT fire;
     * we were woken by someone else. 0 = it fired (or was mid-dispatch),
     * which is what woke us: the deadline arrived with no wakeup. A
     * wakeup racing the dispatch to the exact microsecond is reported
     * as ETIMEDOUT - the deadline did arrive, so the answer is true. */
    int fired_away = cogo_timer_cancel(ts, tid);
    return fired_away ? COGO_OK : COGO_ETIMEDOUT;
}

cogo_result cogo_suspend_for(cogo_us duration_us, cogo_suspend_token *out)
{
    if (duration_us == COGO_NO_DEADLINE) {
        return cogo_suspend_until(COGO_NO_DEADLINE, out);
    }
    if (duration_us <= 0) {
        if (out) {
            *out = (cogo_suspend_token){0, 0};
        }
        return cogo_yield();
    }
    cogo_us now = cogo_now_us();
    cogo_us at = cogo_deadline_add_us(now, duration_us);
    return cogo_suspend_until(at, out);
}

/* OS-thread sleep: busy loop of cogo_os_sleep_us until the (saturating)
 * target. Used by cogo_sleep_us OUTSIDE a coroutine - a plain thread has
 * nothing to suspend. */
static cogo_result sleep_plain(cogo_us us)
{
    cogo_us now = cogo_now_us();
    cogo_us target = cogo_deadline_add_us(now, us);
    for (;;) {
        cogo_us rest = target - cogo_now_us();
        if ((int64_t)rest <= 0) {
            return COGO_OK;
        }
        cogo_os_sleep_us(rest);
    }
}

COGO_EXPORT cogo_result cogo_sleep_us(cogo_us us)
{
    if (us <= 0) {
        return cogo_yield();           /* cogo.h: us <= 0 behaves like yield */
    }
    if (cogo_in_coroutine()) {
        cogo_result r = cogo_suspend_for(us, NULL);
        /* A cancel while parked is a canceled wait, not a completed sleep
         * (libc nanosleep hook needs this to return EINTR/rem). */
        if (r == COGO_OK && cogo_task_canceled()) {
            return COGO_ECANCELED;
        }
        /* Reaching the deadline is success for a sleep. */
        return (r == COGO_ETIMEDOUT) ? COGO_OK : r;
    }
    return sleep_plain(us);
}

COGO_EXPORT cogo_result cogo_sleep_ms(cogo_ms ms)
{
    if (ms <= 0) {
        return cogo_yield();
    }
    cogo_us us = (ms > COGO_US_MAX / 1000) ? COGO_US_MAX
                                           : (cogo_us)ms * 1000;
    return cogo_sleep_us(us);
}

/* ---------------------------------------------------------------- */
/* deadlines                                                         */
/* ---------------------------------------------------------------- */

/* fd -> deadline registry, consumed by the libc hook layer. v0.1 only
 * records the association; the hook milestone makes hooked recv/poll
 * honour it. 4096 fds covers every descriptor layout this library is
 * aimed at; beyond that the call is EINVAL. */
#define COGO_FD_TABLE_MAX 4096

static cogo_os_mu s_fd_mu = COGO_OS_MU_INIT;
static cogo_deadline *s_fd_dl[COGO_FD_TABLE_MAX];

struct cogo_deadline {
    cogo_os_mu mu;
    cogo_us at_us; /* COGO_NO_DEADLINE = cancellation-only */
    int canceled;
};

COGO_EXPORT cogo_deadline *cogo_deadline_new(cogo_us at_us)
{
    cogo_deadline *dl = calloc(1, sizeof(*dl));
    if (!dl) {
        return NULL;
    }
    cogo_os_mu_init(&dl->mu);
    dl->at_us = at_us;
    return dl;
}

/* Expired = canceled, or a real at_us that has passed (mu held).
 * NO_DEADLINE (== "no timeout") never expires by the clock. */
static int dl_expired_locked(cogo_deadline *dl, cogo_us now)
{
    if (dl->canceled) {
        return 1;
    }
    return dl->at_us != COGO_NO_DEADLINE && now >= dl->at_us;
}

COGO_EXPORT cogo_result cogo_deadline_free(cogo_deadline *dl)
{
    if (!dl) {
        return COGO_EINVAL;
    }
    /* Detach from any fds first, so a hooked fd never dereferences a
     * freed deadline. */
    cogo_os_mu_lock(&s_fd_mu);
    for (int fd = 0; fd < COGO_FD_TABLE_MAX; fd++) {
        if (s_fd_dl[fd] == dl) {
            s_fd_dl[fd] = NULL;
        }
    }
    cogo_os_mu_unlock(&s_fd_mu);
    cogo_os_mu_destroy(&dl->mu);
    free(dl);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_deadline_reset(cogo_deadline *dl, cogo_us at_us)
{
    if (!dl) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&dl->mu);
    int expired = dl_expired_locked(dl, cogo_now_us());
    if (!expired) {
        dl->at_us = at_us;
    }
    cogo_os_mu_unlock(&dl->mu);
    return expired ? COGO_ETIMEDOUT : COGO_OK;
}

COGO_EXPORT cogo_result cogo_deadline_cancel(cogo_deadline *dl)
{
    if (!dl) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&dl->mu);
    int was = dl->canceled;
    dl->canceled = 1;
    cogo_os_mu_unlock(&dl->mu);
    /* Waiters attached through the hook layer are woken there; the v0.1
     * object only records the state (see top of the deadline section). */
    return was ? COGO_ENOENT : COGO_OK;
}

COGO_EXPORT int cogo_deadline_expired(cogo_deadline *dl)
{
    if (!dl) {
        return 1;
    }
    cogo_os_mu_lock(&dl->mu);
    int e = dl_expired_locked(dl, cogo_now_us());
    cogo_os_mu_unlock(&dl->mu);
    return e;
}

COGO_EXPORT cogo_result cogo_fd_set_deadline(int fd, cogo_deadline *dl)
{
    if (fd < 0 || fd >= COGO_FD_TABLE_MAX) {
        return COGO_EINVAL;
    }
    cogo_os_mu_lock(&s_fd_mu);
    s_fd_dl[fd] = dl; /* NULL detaches */
    cogo_os_mu_unlock(&s_fd_mu);
    return COGO_OK;
}

/* ---------------------------------------------------------------- */
/* pacing                                                            */
/* ---------------------------------------------------------------- */

struct cogo_pacer {
    cogo_us interval_us; /* 0 = disabled */
    cogo_us next_due;    /* COGO_NO_DEADLINE when not scheduled */
};

COGO_EXPORT cogo_pacer *cogo_pacer_new(cogo_us interval_us)
{
    cogo_pacer *p = calloc(1, sizeof(*p));
    if (!p) {
        return NULL;
    }
    p->interval_us = (interval_us > 0) ? interval_us : 0;
    p->next_due = p->interval_us
                      ? cogo_deadline_add_us(cogo_now_us(), p->interval_us)
                      : COGO_NO_DEADLINE;
    return p;
}

COGO_EXPORT cogo_result cogo_pacer_destroy(cogo_pacer *p)
{
    if (!p) {
        return COGO_EINVAL;
    }
    free(p);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_pacer_set_interval(cogo_pacer *p, cogo_us interval_us)
{
    if (!p) {
        return COGO_EINVAL;
    }
    /* Takes effect on the next tick; the committed next_due is not
     * rewritten here (contract). */
    p->interval_us = (interval_us > 0) ? interval_us : 0;
    if (p->interval_us == 0) {
        p->next_due = COGO_NO_DEADLINE;
    } else if (p->next_due == COGO_NO_DEADLINE) {
        p->next_due = cogo_deadline_add_us(cogo_now_us(), p->interval_us);
    }
    return COGO_OK;
}

COGO_EXPORT cogo_us cogo_pacer_due_us(cogo_pacer *p)
{
    return p ? p->next_due : COGO_NO_DEADLINE;
}

/* The bookkeeping tick and sleep share: advance the schedule by one
 * interval, rebasing instead of bursting when we slipped. */
static cogo_us pacer_commit(cogo_pacer *p, cogo_us now, cogo_us due)
{
    cogo_us behind = (now > due) ? now - due : 0;
    p->next_due = behind ? cogo_deadline_add_us(now, p->interval_us)
                         : cogo_deadline_add_us(due, p->interval_us);
    return behind;
}

COGO_EXPORT cogo_result cogo_pacer_tick(cogo_pacer *p, cogo_us *behind_us_out)
{
    if (!p) {
        return COGO_EINVAL;
    }
    if (p->interval_us == 0 || p->next_due == COGO_NO_DEADLINE) {
        if (behind_us_out) {
            *behind_us_out = 0;
        }
        return COGO_OK; /* pacing disabled: every tick is immediate */
    }

    cogo_us due = p->next_due;
    cogo_us now = cogo_now_us();
    if (now < due) {
        cogo_result r = cogo_suspend_until(due, NULL);
        /* ETIMEDOUT = we reached the tick (normal). Any other wake is
         * not the schedule: report it as cancellation per contract. */
        if (r == COGO_ETIMEDOUT) {
            r = COGO_OK;
        } else if (r == COGO_OK) {
            r = COGO_ECANCELED;
        }
        if (r != COGO_OK) {
            return r;
        }
        now = cogo_now_us();
    }
    cogo_us behind = pacer_commit(p, now, due);
    if (behind_us_out) {
        *behind_us_out = behind;
    }
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_pacer_advance(cogo_pacer *p)
{
    if (!p) {
        return COGO_EINVAL;
    }
    if (p->interval_us == 0 || p->next_due == COGO_NO_DEADLINE) {
        return COGO_OK;
    }
    cogo_us due = p->next_due;
    cogo_us now = cogo_now_us();
    pacer_commit(p, now, due);
    return COGO_OK;
}

COGO_EXPORT cogo_result cogo_pacer_rebase(cogo_pacer *p)
{
    if (!p) {
        return COGO_EINVAL;
    }
    if (p->interval_us) {
        p->next_due = cogo_now_us();
    }
    return COGO_OK;
}
