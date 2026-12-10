/* test_main.c - runner state backing test.h (kept out of the header so each
 * unit file can include test.h and emit its own main() without duplicates). */
#include "test.h"

cogo_t_state cogo_t;

void cogo_t_case_begin(const char *name)
{
    cogo_t.cur_case = name;
    cogo_t.aborted  = 0;
    cogo_t.failed_at_case_start = cogo_t.failed_checks;
    printf("  [case] %s\n", name);
}

int cogo_t_case_end(void)
{
    cogo_t.run_cases++;
    /* A case whose T_CHECKs failed counts as a failed case even when it
     * ran to the end: otherwise check-only failures print a FAIL line but
     * leave failed=0 and exit 0, and the suite looks green (this hole hid
     * the mixed_soak and chan destroy failures from summary-line greps). */
    int checks_failed = cogo_t.failed_checks > cogo_t.failed_at_case_start;
    if (cogo_t.aborted) {
        cogo_t.failed_cases++;
        printf("    -> ABORTED\n");
    } else if (checks_failed) {
        cogo_t.failed_cases++;
        printf("    -> CHECKS FAILED\n");
    }
    return cogo_t.aborted;
}

void cogo_t_check(int cond, const char *expr, const char *file, int line)
{
    cogo_t.checks++;
    if (!cond) {
        cogo_t.failed_checks++;
        printf("    FAIL %s:%d: %s\n", file, line, expr);
    }
}

void cogo_t_check_eq(int cond, const char *expr, long long av, long long bv,
                     const char *file, int line)
{
    cogo_t.checks++;
    if (!cond) {
        cogo_t.failed_checks++;
        printf("    FAIL %s:%d: %s  (a=%lld, b=%lld)\n", file, line, expr, av,
               bv);
    }
}

void cogo_t_require_fail(const char *expr, const char *file, int line)
{
    (void)expr;
    (void)file;
    (void)line;
    cogo_t.aborted = 1;
    longjmp(cogo_t.cur_jmp, 1);
}

#if COGO_TEST_TRACE
#include "cogo/trace.h"

/* names for the probe table dump (index = trace.h enum order) */
static const char *const tp_names[COGO_TP_MAX] = {
    [TP_CHAN_PUSH_RING]          = "chan_push_ring",
    [TP_CHAN_PUSH_PARK]          = "chan_push_park",
    [TP_CHAN_PUSH_OS]            = "chan_push_os",
    [TP_CHAN_POP_RING]           = "chan_pop_ring",
    [TP_CHAN_POP_FAST_PARK]      = "chan_pop_fast_park",
    [TP_CHAN_POP_OS]             = "chan_pop_os",
    [TP_CHAN_CLOSE_DRAIN]        = "chan_close_drain",
    [TP_SPSC_PUSH_DIRECT]        = "spsc_push_direct",
    [TP_SPSC_PUSH_PARK]          = "spsc_push_park",
    [TP_SPSC_POP_DIRECT]         = "spsc_pop_direct",
    [TP_SPSC_POP_PARK]           = "spsc_pop_park",
    [TP_SCHED_WAKE_RUNNING]      = "sched_wake_running",
    [TP_SCHED_WAKE_SUSPENDING]   = "sched_wake_suspending",
    [TP_SCHED_WAKE_STEAL]        = "sched_wake_steal",
    [TP_SCHED_WORKER_IDLE]       = "sched_worker_idle",
    [TP_SYNC_MUTEX_FAST]         = "sync_mutex_fast",
    [TP_SYNC_MUTEX_CONTENDED]    = "sync_mutex_contended",
    [TP_TIMER_FIRE_EXPIRED]      = "timer_fire_expired",
    [TP_TIMER_CANCEL_HIT]        = "timer_cancel_hit",
    [TP_TIMER_CANCEL_MISS]       = "timer_cancel_miss",
    [TP_NETIO_READ_FAST]         = "netio_read_fast",
    [TP_NETIO_READ_WOULD_BLOCK]  = "netio_read_would_block",
    [TP_NETIO_WRITE_FAST]        = "netio_write_fast",
    [TP_NETIO_WRITE_WOULD_BLOCK] = "netio_write_would_block",
};

void cogo_t_trace_dump(void)
{
    unsigned i, hit = 0;
    FILE *f = fopen("cogo_tp.log", "w");
    printf("## COGO_TP dump -> cogo_tp.log\n");
    if (!f) return;
    for (i = 0; i < COGO_TP_MAX; i++) {
        if (cogo_tp[i]) {
            fprintf(f, "%-28s %lu\n",
                    tp_names[i] ? tp_names[i] : "unknown", cogo_tp[i]);
            hit++;
        }
    }
    if (!hit) fprintf(f, "(no probes hit)\n");
    fclose(f);
}
#else
void cogo_t_trace_dump(void)
{
}
#endif
