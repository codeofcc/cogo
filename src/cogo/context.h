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

cogo_transfer cogo_ctx_jump(cogo_fctx to, void *data);

#ifdef __cplusplus
}
#endif
#endif /* COGO_CTX_H */
