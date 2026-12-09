#include "context.h"

/*
 * One backend, one API (see context.h for the contract):
 *
 *   vendored Boost.Context fcontext assembly (src/cogo/asm/) on every
 *   platform - Linux, Android, macOS (ELF/Mach-O) and, since m9,
 *   Windows PE (arm64_aapcs_pe_armclang.S). Handles are stack positions
 *   that change on every suspend. This replaced the former Win32 Fiber
 *   backend: SwitchToFiber is thread-bound, so a task migrated between
 *   workers (global run queue) resumed on the wrong thread and double-ran
 *   the scheduler fiber (DEP crash on Windows ARM64, m8). fcontext is a
 *   pure register/stack restore with no thread binding - migration-safe
 *   on every OS, and measured 12.2 ns/switch on Windows ARM64 vs 42.2 for
 *   fibers. The PE asm additionally maintains the TEB stack range
 *   (StackBase/StackLimit/DeallocationStack) across switches, so Windows
 *   stack probing and SEH unwind stay correct on coroutine stacks.
 */

/* ------------------------------------------------------------------ */
/* fcontext backend (Linux / Android / macOS / Windows)                */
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
 * (ELF), arm64/x86_64 (Mach-O) and arm64 Windows PE. Symbol naming for
 * Mach-O is handled by the compiler's automatic leading underscore, so the
 * C declarations are the same for every target. The gate below maps the
 * compiler's arch macros to those files; new ports only need a matching .S
 * pair vendored into src/cogo/asm/ plus one branch here.
 */
#if defined(__x86_64__) || defined(__amd64__) || defined(_M_X64)
/* SysV ELF (Linux/BSD/Android x64) or Mach-O (macOS); same C symbol. */
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__aarch64__) || defined(_M_ARM64)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__i386__) || defined(_M_IX86)
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
#elif defined(__arm__) || defined(_M_ARM)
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

