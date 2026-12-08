/*
 * cogo/context.h - INTERNAL context-switch layer. Not part of the public API.
 *
 * Thin wrapper over the vendored Boost.Context fcontext assembly
 * (src/cogo/asm/, provenance in src/cogo/asm/README.md).
 *
 * Semantics (new Boost.Context, boost >= 1.56):
 *
 *   ctx = cogo_ctx_make(stack_top, stack_size, fn)
 *       Returns the initial handle of a context that will start at fn
 *       when first jumped to. stack_top = highest address of the stack.
 *
 *   t = cogo_ctx_jump(to, data)
 *       Suspends the caller and resumes `to`. The transfer a freshly
 *       started context receives as its single argument, and the transfer
 *       a suspended context sees as the return value of its own jump,
 *       are the same shape:
 *           t.fctx = the context of whoever jumped TO us, as suspended now
 *           t.data = the data they passed
 *
 *   A suspended context's handle CHANGES on every suspend (it is the stack
 *   position at suspend time). The handle to use for the next resume is
 *   always the t.fctx of the most recent transfer - never an older one.
 *
 *   If a context function RETURNS, the assembly's finish label calls
 *   _exit(0): a coroutine body leaves via cogo_ctx_jump, never by return.
 */
#ifndef COGO_CTX_H
#define COGO_CTX_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Layout is ABI: passed/returned in register pairs
 * (rdi:rsi args, rax:rdx return on x86_64 SysV; x0:x1 on arm64 AAPCS). */
typedef struct cogo_transfer { void *fctx; void *data; } cogo_transfer;

typedef void *cogo_fctx;

cogo_fctx cogo_ctx_make(void *stack_top, size_t stack_size,
                        void (*fn)(cogo_transfer));

cogo_transfer cogo_ctx_jump(cogo_fctx to, void *data, void *tsan_fiber);

/*
 * ThreadSanitizer fiber integration.  A bare fcontext jump swaps stacks
 * behind TSan's back: its shadow-stack unwinder walks frame pointers, and
 * across a jump that chain runs from the coroutine stack onto - or past -
 * the OS-thread stack it knows nothing about, dying inside StackDepot::Put
 * ("nested bug in the same thread") as soon as any interceptor snapshots a
 * stack in coroutine context (malloc / atomic tracking).  Announcing each
 * switch lets TSan attribute post-jump frames to the destination fiber
 * instead of trying to walk there.
 *
 * The handle MUST come from cogo_tsan_fiber_new() - a raw stack pointer
 * crashes TSan's trace part switching.  With no -fsanitize=thread these
 * are no-ops and the scheduler-side calls compile away (zero cost).
 */
#if defined(__SANITIZE_THREAD__)
#  define COGO_TSAN 1
#elif defined(__clang__) && defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define COGO_TSAN 1
#  endif
#endif

#if defined(COGO_TSAN)
void *cogo_tsan_fiber_new(void);
void  cogo_tsan_fiber_free(void *fiber);
void *cogo_tsan_fiber_current(void);
void  cogo_tsan_switch(void *fiber);
#else
#  define cogo_tsan_fiber_new()     ((void *)0)
#  define cogo_tsan_fiber_free(f)   ((void)(f))
#  define cogo_tsan_fiber_current() ((void *)0)
#  define cogo_tsan_switch(f)       ((void)(f))
#endif

#ifdef __cplusplus
}
#endif
#endif /* COGO_CTX_H */
