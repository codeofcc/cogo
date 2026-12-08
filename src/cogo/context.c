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

cogo_fctx cogo_ctx_make(void *stack_top, size_t stack_size,
                        void (*fn)(cogo_transfer))
{
    return (cogo_fctx)make_fcontext(stack_top, stack_size, fn);
}

cogo_transfer cogo_ctx_jump(cogo_fctx to, void *data)
{
    return jump_fcontext(to, data);
}
