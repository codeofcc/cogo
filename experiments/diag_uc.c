/* TSan fiber API canon (D54889 test shape): ucontext switch */
#include <stdio.h>
#include <ucontext.h>
extern void *__tsan_get_current_fiber(void);
extern void *__tsan_create_fiber(unsigned flags);
extern void __tsan_destroy_fiber(void *fiber);
extern void __tsan_switch_to_fiber(void *fiber, unsigned flags);
static char stack[64*1024] __attribute__((aligned(16)));
static ucontext_t uc, orig_uc;
static void *fiber, *orig_fiber;
static int var;
static void func(void){ var = 1;
    __tsan_switch_to_fiber(orig_fiber, 1);
    swapcontext(&uc, &orig_uc);
    __tsan_switch_to_fiber(orig_fiber, 1);
    swapcontext(&uc, &orig_uc);
}
int main(void){
    orig_fiber = __tsan_get_current_fiber();
    fiber = __tsan_create_fiber(0);
    getcontext(&uc);
    uc.uc_stack.ss_sp = stack; uc.uc_stack.ss_size = sizeof(stack); uc.uc_link = 0;
    makecontext(&uc, func, 0);
    var = 2;
    __tsan_switch_to_fiber(fiber, 0);
    swapcontext(&orig_uc, &uc);
    __tsan_switch_to_fiber(fiber, 0);
    swapcontext(&orig_uc, &uc);
    __tsan_destroy_fiber(fiber);
    printf("PASS var=%d\n", var); return 0;}
