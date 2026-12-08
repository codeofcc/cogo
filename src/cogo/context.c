#include "context.h"

/*
 * Two backends, one API (see context.h for the contract):
 *
 *   _WIN32 : Win32 Fibers. Zero asm; the kernel owns stacks and unwind
 *            info. Coroutines are PINNED to their creating OS thread.
 *   else   : vendored Boost.Context fcontext assembly (src/cogo/asm/).
 *            Handles are stack positions that change on every suspend.
 */

#if defined(_WIN32)

/* ------------------------------------------------------------------ */
/* Windows Fiber backend                                               */
/* ------------------------------------------------------------------ */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/*
 * Fiber bridge. SwitchToFiber carries no data, so the jump semantics
 * (from-handle + payload, both directions) ride on two per-thread slots
 * written immediately before the switch and read right after it.
 *
 * These are _Thread_local, and that is safe ONLY because a Windows fiber
 * never migrates between OS threads (SwitchToFiber is thread-bound). The
 * fcontext rule "no coroutine state in TLS" targets cross-thread
 * resumption - worker A suspends, worker B resumes - which cannot happen
 * on this backend. The scheduler must keep it that way: do not enable
 * cross-worker task migration on Windows without switching the bridge to
 * per-fiber storage (FLS) first.
 */
static _Thread_local void *tls_cur_fiber;  /* this thread's OS fiber */
static _Thread_local void *tls_from_fiber; /* who jumped to us */
static _Thread_local void *tls_from_data;  /* what they passed */

static VOID CALLBACK ctx_trampoline(PVOID arg)
{
    void (*fn)(cogo_transfer) = (void (*)(cogo_transfer))arg;
    cogo_transfer t;

    /* Written by the first jumper on this thread before SwitchToFiber. */
    t.fctx = tls_from_fiber;
    t.data = tls_from_data;
    fn(t);

    /* fn returned - same one-way exit contract as the asm finish label. */
    ExitProcess(0);
}

cogo_fctx cogo_ctx_make(void *stack_top, size_t stack_size,
                        void (*fn)(cogo_transfer))
{
    /* stack_top is ignored: the kernel allocates the fiber stack
     * (commit = stack_size, reserve = default). Caller-owned stacks are
     * a POSIX-backend concept. */
    (void)stack_top;

    if (!tls_cur_fiber) {
        /* Per-thread, once. If this thread is already a fiber the call
         * fails with ERROR_ALREADY_FIBER and tls_cur_fiber is already
         * set (or owned by code outside cogo, in which case the first
         * cogo_ctx_jump records us via its own bridge write). */
        void *f = ConvertThreadToFiber(NULL);
        if (f) {
            tls_cur_fiber = f;
        }
    }

    return (cogo_fctx)CreateFiberEx((SIZE_T)stack_size, 0,
                                    FIBER_FLAG_FLOAT_SWITCH,
                                    ctx_trampoline, (PVOID)fn);
}

cogo_transfer cogo_ctx_jump(cogo_fctx to, void *data, void *tsan_fiber)
{
    /* ThreadSanitizer has no Windows fiber support; the third argument
     * is consumed only by the POSIX build. */
    (void)tsan_fiber;

    if (!tls_cur_fiber) {
        /* A worker thread can reach its first jump without ever having
         * called cogo_ctx_make (it just picks a ready task off the run
         * queue). SwitchToFiber from a non-fiber thread is a hard
         * access violation, so convert here first - the exact same
         * one-time setup cogo_ctx_make does on submitter threads. */
        void *f = ConvertThreadToFiber(NULL);
        if (f) {
            tls_cur_fiber = f;
        }
        /* Conversion failing with ERROR_ALREADY_FIBER means the thread
         * is already a fiber but the slot is unset - only possible for
         * fibers created outside cogo, which never call jump. */

    }
    void *self = tls_cur_fiber;
    tls_from_fiber = self;
    tls_from_data = data;
    tls_cur_fiber = to;
    SwitchToFiber((LPVOID)to);

    /*
     * Resumed. Whoever switched back wrote its own handle + payload into
     * the bridge slots on this same thread before switching. The fiber
     * handle is stable (unlike the fcontext stack pointer), so the
     * frozen `self` local restores the current-fiber record exactly.
     */
    tls_cur_fiber = self;

    cogo_transfer t;
    t.fctx = tls_from_fiber;
    t.data = tls_from_data;
    return t;
}

void cogo_ctx_destroy(cogo_fctx h)
{
    if (h) {
        DeleteFiber((LPVOID)h);
    }
}

#else

/* ------------------------------------------------------------------ */
/* POSIX fcontext backend (Linux / Android / macOS)                    */
/* ------------------------------------------------------------------ */

/*
 * The vendored asm exports hidden symbols named exactly make_fcontext /
 * jump_fcontext (boost ABI). The Mach-O variants define the same names with
 * the leading underscore Mach-O requires, which the C compiler emits
 * automatically - so these declarations serve both object formats and only
 * the BUILD chooses which .S files to compile.
 *
 * The declarations must match the asm exactly: transfer is two pointers,
 * passed and returned in register pairs (x86_64 SysV: rdi:rsi in,
 * rax:rdx out; arm64 AAPCS: x0:x1 both ways).
 *
 * Architecture gate. The vendored asm covers make+jump for: x86_64 SysV,
 * i386 SysV, arm64 AAPCS, arm32 AAPCS, riscv64, loongarch64, ppc64, ppc32
 * (ELF) and arm64/x86_64 (Mach-O). Symbol naming for Mach-O is handled by
 * the compiler's automatic leading underscore, so the C declarations are
 * the same for every target. The gate below maps the compiler's arch
 * macros to those files; new ports only need a matching .S pair vendored
 * into src/cogo/asm/ plus one branch here.
 */
#if defined(__x86_64__) || defined(__amd64__)
/* SysV ELF (Linux/BSD/Android x64) or Mach-O (macOS); same C symbol. */
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__aarch64__)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__i386__)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__arm__)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__riscv) && (__riscv_xlen == 64)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__loongarch64)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__powerpc64__)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__powerpc__) || defined(__ppc32__)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#else
#error "cogo: no context backend for this architecture (see docs/REJECTED.md)"
#endif

#if defined(COGO_TSAN)
extern void *__tsan_create_fiber(unsigned flags);
extern void __tsan_destroy_fiber(void *fiber);
extern void *__tsan_get_current_fiber(void);
extern void __tsan_switch_to_fiber(void *fiber, unsigned flags);

/*
 * TSan fiber plumbing (see context.h for the why).  The fiber handle is an
 * opaque TSan object from __tsan_create_fiber (coroutine stacks) or
 * __tsan_get_current_fiber (the OS-thread's implicit fiber - used for
 * worker threads so their lock metadata stays in one fiber).  Switching to
 * anything else (e.g. a bare stack pointer) crashes TSan's trace-part
 * switching.  Without -fsanitize=thread the header turns all of these
 * into compile-time no-ops.
 */
void *cogo_tsan_fiber_new(void)
{
    return __tsan_create_fiber(0);
}

void cogo_tsan_fiber_free(void *fiber)
{
    if (fiber) {
        __tsan_destroy_fiber(fiber);
    }
}

void *cogo_tsan_fiber_current(void)
{
    return __tsan_get_current_fiber();
}

void cogo_tsan_switch(void *fiber)
{
    __tsan_switch_to_fiber(fiber, 0);
}
#endif

cogo_fctx cogo_ctx_make(void *stack_top, size_t stack_size,
                        void (*fn)(cogo_transfer))
{
    return (cogo_fctx)make_fcontext(stack_top, stack_size, fn);
}

cogo_transfer cogo_ctx_jump(cogo_fctx to, void *data, void *tsan_fiber)
{
#if defined(COGO_TSAN)
    /*
     * The fiber switch must be IMMEDIATELY before the stack switch, with
     * no instrumented C call between them.  After switch_to_fiber TSan's
     * current thread is the target fiber, but the stack is still the
     * caller's; any func_entry/func_exit in that window runs on the old
     * stack under the new fiber's stack bounds and faults the
     * stack-bounds / unwind path (observed as SEGV inside __tsan_func_entry
     * in cogo_ctx_jump itself).  jump_fcontext is hand-written asm with no
     * instrumentation, so switch+jump back-to-back is the safe window.
     */
    __tsan_switch_to_fiber(tsan_fiber, 0);
#else
    (void)tsan_fiber;
#endif
    return jump_fcontext(to, data);
}

void cogo_ctx_destroy(cogo_fctx h)
{
    /* The handle IS the stack position; the caller frees the stack it
     * malloc'd. Nothing to release here. */
    (void)h;
}

#endif /* _WIN32 */
