/* TSan fiber API with fcontext (boost asm) instead of ucontext */
#include <stdio.h>
#include <stddef.h>
typedef struct { void *fctx; void *data; } cogo_transfer;
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
extern void *__tsan_get_current_fiber(void);
extern void *__tsan_create_fiber(unsigned flags);
extern void __tsan_destroy_fiber(void *fiber);
extern void __tsan_switch_to_fiber(void *fiber, unsigned flags);
static char stack[64*1024] __attribute__((aligned(16)));
static void *fiber, *orig_fiber;
static int var;
static void tramp(cogo_transfer t){
    (void)t;
    var = 1;
    __tsan_switch_to_fiber(orig_fiber, 1);
    jump_fcontext(t.fctx, 0);          /* back to main */
    /* unreachable-ish: second bounce */
}
int main(void){
    orig_fiber = __tsan_get_current_fiber();
    fiber = __tsan_create_fiber(0);
    void *fc = make_fcontext(stack + sizeof(stack), sizeof(stack), tramp);
    var = 2;
    __tsan_switch_to_fiber(fiber, 0);
    cogo_transfer t = jump_fcontext(fc, 0);
    __tsan_destroy_fiber(fiber);
    printf("PASS var=%d\n", var); return 0;}
