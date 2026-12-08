/*
 * cogo/context.h - INTERNAL context-switch layer. Not part of the public API.
 *
 * Two backends behind one API:
 *
 *   POSIX (Linux/Android/macOS): thin wrapper over the vendored Boost.Context
 *   fcontext assembly (src/cogo/asm/, provenance in src/cogo/asm/README.md).
 *
 *   Windows (_WIN32): Win32 Fibers (CreateFiberEx/SwitchToFiber), zero asm.
 *   The kernel owns the stacks and the SEH unwind plumbing; the FIBER
 *   backend pins a coroutine to the OS thread that created it
 *   (SwitchToFiber is thread-bound) - cross-worker task migration must
 *   NOT be enabled on this backend until the scheduler enforces
 *   same-worker execution (see context.c for the TLS bridge rationale).
 *
 * Semantics (new Boost.Context, boost >= 1.56):
 *
 *   ctx = cogo_ctx_make(stack_top, stack_size, fn)
 *       Returns the initial handle of a context that will start at fn
 *       when first jumped to. stack_top = highest address of the stack.
 *       On Windows stack_top is ignored (the kernel allocates the stack);
 *       stack_size is passed to CreateFiberEx as the commit size.
 *
 *   t = cogo_ctx_jump(to, data)
 *       Suspends the caller and resumes `to`. The transfer a freshly
 *       started context receives as its single argument, and the transfer
 *       a suspended context sees as the return value of its own jump,
 *       are the same shape:
 *           t.fctx = the context of whoever jumped TO us, as suspended now
 *           t.data = the data they passed
 *       POSIX: the handle is a stack position and CHANGES on every suspend.
 *       Windows: the handle is a stable fiber handle. Both satisfy the
 *       one rule callers must follow: always resume with the t.fctx of the
 *       most recent transfer - never an older one.
 *
 *   If a context function RETURNS, the backend's finish path exits the
 *   process (asm finish label -> _exit(0) on POSIX; trampoline ->
 *   ExitProcess on Windows): a coroutine body leaves via cogo_ctx_jump,
 *   never by return.
 *
 *   cogo_ctx_destroy(h): release a context that will never be resumed
 *   again (finished or cancelled). POSIX: no-op (the caller frees the
 *   stack it malloc'd). Windows: DeleteFiber - legal only from a
 *   different fiber than h.
 */
#ifndef COGO_CTX_H
#define COGO_CTX_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Layout is ABI on the POSIX backend: passed/returned in register pairs
 * (rdi:rsi args, rax:rdx return on x86_64 SysV; x0:x1 on arm64 AAPCS).
 * On the Windows backend it is a plain C struct carried through the
 * per-thread bridge slots (see context.c). */
typedef struct cogo_transfer { void *fctx; void *data; } cogo_transfer;

typedef void *cogo_fctx;

cogo_fctx cogo_ctx_make(void *stack_top, size_t stack_size,
                        void (*fn)(cogo_transfer));

cogo_transfer cogo_ctx_jump(cogo_fctx to, void *data, void *tsan_fiber);

void cogo_ctx_destroy(cogo_fctx h);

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
