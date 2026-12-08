/* fcontext + TSan fiber API inside a pthread worker + malloc stack */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { void *fctx; void *data; } cogo_transfer;
extern void *make_fcontext(void *sp, size_t size, void (*fn)(cogo_transfer));
extern cogo_transfer jump_fcontext(void *to, void *data);
extern void *__tsan_get_current_fiber(void);
extern void *__tsan_create_fiber(unsigned flags);
extern void __tsan_destroy_fiber(void *fiber);
extern void __tsan_switch_to_fiber(void *fiber, unsigned flags);
static void *task_fiber, *worker_fiber;
static int var, nrounds = 100;
static void *stack_ptr;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static void tramp(cogo_transfer t){
    (void)t;
    for (int i = 0; i < nrounds; i++) {
        pthread_mutex_lock(&mu);
        char *p = malloc(64); p[0] = (char)i; free(p);   /* malloc in coroutine */
        var++;
        pthread_mutex_unlock(&mu);
        __tsan_switch_to_fiber(worker_fiber, 0);
        jump_fcontext(t.fctx, 0);
    }
    __tsan_switch_to_fiber(worker_fiber, 0);
    jump_fcontext(t.fctx, 0);
}
static void *worker(void *arg){
    (void)arg;
    worker_fiber = __tsan_get_current_fiber();
    void *fc = make_fcontext((char *)stack_ptr + 64*1024, 64*1024, tramp);
    for (int i = 0; i < nrounds; i++) {
        pthread_mutex_lock(&mu);
        pthread_mutex_unlock(&mu);      /* scheduler shape: unlock BEFORE jump */
        __tsan_switch_to_fiber(task_fiber, 0);
        cogo_transfer t = jump_fcontext(fc, 0);
        fc = t.fctx;
    }
    return NULL;
}
int main(void){
    task_fiber = __tsan_create_fiber(0);
    stack_ptr = malloc(64*1024); memset(stack_ptr, 0, 64*1024);
    pthread_t th; pthread_create(&th, 0, worker, 0);
    pthread_join(th, 0);
    __tsan_destroy_fiber(task_fiber);
    free(stack_ptr);
    printf("PASS var=%d\n", var); return 0;}
