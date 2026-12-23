/*
 * reactor_internal.h - internal source registration for the shared POSIX
 * epoll reactor owned by netio.c.
 *
 * The reactor is process-wide and lives for the process lifetime (like the
 * existing net reactor threads).  Internal modules (io_uring FILE backend,
 * timer sets) register an fd whose callback runs on reactor 0's thread
 * outside the netio fd-table lock.
 *
 * Lifetime: a callback already copied by epoll_wait may still run after
 * cogo_reactor_source_del() returns, so callbacks must tolerate a
 * closing/stopped state (same rule as cogo_fd_watch_del).  The reactor
 * reads src->cb and src->arg without any lock when the event is handled;
 * therefore src memory and its cb/arg fields must stay alive and must not
 * be rewritten or zeroed while a stale event could still be processed
 * (keep them immutable after the first add; stop paths must not memset the
 * source struct).  Only fd/events/registered are changed by add/del.
 *
 * Boundaries:
 *   - cogo_reactor_source_add(src): src->fd >= 0, src->cb != NULL;
 *     src->events is a raw epoll mask (EPOLLIN etc.).  Starts the reactor
 *     if needed and adds fd to reactor 0.  Returns 0 or -errno.
 *   - cogo_reactor_source_del(src): idempotent; removes fd from reactor 0
 *     if it was registered.
 *   - cogo_reactor_ensure_running(): start the reactor if needed; 0 or -1
 *     (only used on POSIX/epoll platforms; timer.c references these symbols
 *     weakly so core builds without netio.c keep the dedicated-timer-thread
 *     fallback).
 */
#ifndef COGO_REACTOR_INTERNAL_H
#define COGO_REACTOR_INTERNAL_H

#include <stdint.h>

typedef void (*cogo_reactor_cb)(void *arg);

typedef struct cogo_reactor_source {
    int fd;
    uint32_t events; /* epoll mask */
    cogo_reactor_cb cb;
    void *arg;
    int registered;
} cogo_reactor_source;

int cogo_reactor_ensure_running(void);
int cogo_reactor_source_add(cogo_reactor_source *src);
void cogo_reactor_source_del(cogo_reactor_source *src);

#endif /* COGO_REACTOR_INTERNAL_H */
