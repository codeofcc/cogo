#include "context.h"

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
 */
#if defined(__x86_64__) || defined(__amd64__) || defined(__aarch64__)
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
#endif
    return jump_fcontext(to, data);
}
