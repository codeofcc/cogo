/* test.h - zero-dependency test runner for cogo (portable C11, MSVC-safe).
 *
 * Conventions:
 *   - Each unit file defines its cases with T_TEST(name) { body } and a
 *     registration table via T_MAIN_BEGIN/T_MAIN_END, which also emits main().
 *   - T_CHECK records a failure and continues; T_REQUIRE aborts the case via
 *     longjmp. Case-local state stays clean because each case runs in a fresh
 *     setjmp frame.
 *   - Machines read the last line:  ## TEST RESULT: cases=N failed=K checks=M
 */
#ifndef COGO_TESTLIB_H
#define COGO_TESTLIB_H

#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*cogo_t_fn)(void);

typedef struct {
    const char *name;
    cogo_t_fn   fn;
} cogo_t_case;

/* ---- global runner state (test framework owned) ---- */
typedef struct {
    int         run_cases;
    int         failed_cases;
    long        checks;
    long        failed_checks;
    long        failed_at_case_start; /* failed_checks when the case began */
    const char *cur_case;
    jmp_buf     cur_jmp;
    int         aborted; /* last REQUIRE aborted current case */
} cogo_t_state;

extern cogo_t_state cogo_t;

/* ---- case framework ---- */
void cogo_t_case_begin(const char *name);
/* returns 0 if the case should continue, 1 if it was aborted */
int  cogo_t_case_end(void);
void cogo_t_check(int cond, const char *expr, const char *file, int line);
void cogo_t_check_eq(int cond, const char *expr, long long av, long long bv,
                     const char *file, int line);
void cogo_t_require_fail(const char *expr, const char *file, int line);

#define T_TEST(name)                                                          \
    static void cogo_t_##name(void)

#define T_CHECK(cond)                                                         \
    cogo_t_check(!!(cond), #cond, __FILE__, __LINE__)
#define T_CHECK_EQ(a, b)                                                      \
    do {                                                                      \
        long long cogo_t_a_ = (long long)(a);                                 \
        long long cogo_t_b_ = (long long)(b);                                 \
        cogo_t_check_eq(cogo_t_a_ == cogo_t_b_, #a " == " #b, cogo_t_a_,      \
                        cogo_t_b_, __FILE__, __LINE__);                       \
    } while (0)
#define T_CHECK_NE(a, b)                                                      \
    do {                                                                      \
        long long cogo_t_a_ = (long long)(a);                                 \
        long long cogo_t_b_ = (long long)(b);                                 \
        cogo_t_check_eq(cogo_t_a_ != cogo_t_b_, #a " != " #b, cogo_t_a_,      \
                        cogo_t_b_, __FILE__, __LINE__);                       \
    } while (0)
#define T_CHECK_STREQ(a, b)                                                   \
    cogo_t_check(strcmp((a), (b)) == 0, #a " == " #b " (str)", __FILE__, __LINE__)
#define T_CHECK_NEAR(a, b, tol)                                               \
    cogo_t_check(((a) - (b)) < 0 ? ((b) - (a)) <= (tol) : ((a) - (b)) <= (tol),\
                 #a " ~= " #b, __FILE__, __LINE__)

/* Single-evaluation REQUIREs: the condition may be a side-effecting call
 * (cogo_go, cogo_scheduler_start...) - double evaluation would run it twice
 * (e.g. two coroutines enqueued, one leaked). Bind once, check once. */
#define T_REQUIRE(cond)                                                       \
    do {                                                                      \
        int cogo_t_v_ = !!(cond);                                             \
        cogo_t_check(cogo_t_v_, #cond, __FILE__, __LINE__);                   \
        if (!cogo_t_v_) cogo_t_require_fail(#cond, __FILE__, __LINE__);       \
    } while (0)
#define T_REQUIRE_EQ(a, b)                                                    \
    do {                                                                      \
        long long cogo_t_a_ = (long long)(a);                                 \
        long long cogo_t_b_ = (long long)(b);                                 \
        int cogo_t_v_ = (cogo_t_a_ == cogo_t_b_);                             \
        cogo_t_check(cogo_t_v_, #a " == " #b, __FILE__, __LINE__);            \
        if (!cogo_t_v_) cogo_t_require_fail(#a " == " #b, __FILE__, __LINE__);\
    } while (0)

/* ---- registration: table + main ---- */
void cogo_t_trace_dump(void);

typedef void (*cogo_t_fault_dispatch_fn)(const char *name);

#define T_MAIN_BEGIN                                                          \
    static const cogo_t_case cogo_t_table[] = {

#define T_CASE(name)                                                          \
        { #name, cogo_t_##name },

/* Fault-probe mode: `<exe> --fault-probe <name>` runs one raw-fault probe in
 * this (fresh) process and returns only if the probe did NOT crash. Windows
 * suites use this to emulate fork() (CreateProcess on self); POSIX suites
 * fork directly and pass a NULL dispatcher. */
#define T_MAIN_END_EX(fault_dispatch)                                         \
    };                                                                        \
    int main(int argc, char **argv)                                           \
    {                                                                         \
        size_t i;                                                             \
        const char *filter = NULL;                                            \
        if (argc > 2 && strcmp(argv[1], "--fault-probe") == 0) {              \
            cogo_t_fault_dispatch_fn cogo_t_fault_ = (fault_dispatch);        \
            if (cogo_t_fault_) cogo_t_fault_(argv[2]);                        \
            return 0;                                                         \
        }                                                                     \
        if (argc > 2 && strcmp(argv[1], "--filter") == 0) filter = argv[2];   \
        printf("== cogo unit: %d cases ==\n", (int)(sizeof cogo_t_table / sizeof cogo_t_table[0])); \
        for (i = 0; i < sizeof cogo_t_table / sizeof cogo_t_table[0]; i++) {  \
            if (filter && !strstr(cogo_t_table[i].name, filter)) continue;    \
            cogo_t_case_begin(cogo_t_table[i].name);                          \
            if (setjmp(cogo_t.cur_jmp) == 0) cogo_t_table[i].fn();            \
            cogo_t_case_end();                                                \
        }                                                                     \
        printf("## TEST RESULT: cases=%d failed=%d checks=%ld\n",             \
               cogo_t.run_cases, cogo_t.failed_cases, cogo_t.checks);         \
        cogo_t_trace_dump();                                                  \
        return cogo_t.failed_cases ? 1 : 0;                                   \
    }

#define T_MAIN_END T_MAIN_END_EX((cogo_t_fault_dispatch_fn)0)

#endif /* COGO_TESTLIB_H */
