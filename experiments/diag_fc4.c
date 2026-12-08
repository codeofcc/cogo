/* fcontext + TSan fiber API: 4 workers, 8 migrating task fibers */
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
#define NT 8
#define NW 4
typedef struct Task { void *fc; void *fiber; int rounds; int done; } Task;
static Task tasks[NT];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int remaining = NT;
static __thread void *worker_fiber;
static void tramp(cogo_transfer t){
    Task *self = (Task *)t.data;
    self->fc = t.fctx;
    for (int i = 0; i < self->rounds; i++) {
        char *p = malloc(64); p[0] = (char)i; free(p);
        __tsan_switch_to_fiber(worker_fiber, 0);
        cogo_transfer r = jump_fcontext(self->fc, self);
        self->fc = r.fctx;
    }
    pthread_mutex_lock(&mu);
    self->done = 1;
    remaining--;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    __tsan_switch_to_fiber(worker_fiber, 0);
    jump_fcontext(self->fc, self);
}
static void *worker(void *arg){
    (void)arg;
    worker_fiber = __tsan_get_current_fiber();
    for (;;) {
        pthread_mutex_lock(&mu);
        Task *t = NULL;
        while (!t) {
            for (int i = 0; i < NT; i++)
                if (!tasks[i].done && tasks[i].fc) { t = &tasks[i]; break; }
            if (t) break;
            if (!remaining) { pthread_mutex_unlock(&mu); return NULL; }
            pthread_cond_wait(&cv, &mu);
        }
        pthread_mutex_unlock(&mu);
        __tsan_switch_to_fiber(t->fiber, 0);
        cogo_transfer r = jump_fcontext(t->fc, t);
        t->fc = r.fctx;
    }
}
int main(void){
    for (int i = 0; i < NT; i++) {
        char *st = malloc(64*1024); memset(st, 0, 64*1024);
        tasks[i].rounds = 50 + i;
        tasks[i].fiber = __tsan_create_fiber(0);
        tasks[i].fc = make_fcontext(st + 64*1024, 64*1024, tramp);
    }
    pthread_t th[NW];
    for (int i = 0; i < NW; i++) pthread_create(&th[i], 0, worker, 0);
    for (int i = 0; i < NT; i++) pthread_join(th[i % NW], 0);
    for (int i = 0; i < NT; i++) __tsan_destroy_fiber(tasks[i].fiber);
    printf("PASS remaining=%d\n", remaining); return 0;}
