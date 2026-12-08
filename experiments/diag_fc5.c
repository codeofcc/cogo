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
    int idx = (int)(long)arg;
    worker_fiber = __tsan_get_current_fiber();
    for (;;) {
        Task *t = NULL;
        for (int i = 0; i < NT; i++)
            if (!tasks[i].done && tasks[i].fc && (i % NW) == idx) { t = &tasks[i]; break; }
        if (!t) {
            int all = 1;
            for (int i = 0; i < NT; i++) if ((i % NW) == idx && !tasks[i].done) all = 0;
            if (all) return NULL;
            sched_yield();
            continue;
        }
        fprintf(stderr,"[w%d] resume task%d\n", idx, t - tasks);
        __tsan_switch_to_fiber(t->fiber, 0);
        cogo_transfer r = jump_fcontext(t->fc, t);
        t->fc = r.fctx;
        fprintf(stderr,"[w%d] back task%d\n", idx, t - tasks);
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
    for (int i = 0; i < NW; i++) pthread_create(&th[i], 0, worker, (void *)(long)i);
    for (int i = 0; i < NW; i++) pthread_join(th[i], 0);
    for (int i = 0; i < NT; i++) __tsan_destroy_fiber(tasks[i].fiber);
    printf("PASS remaining=%d\n", remaining); return 0;}
