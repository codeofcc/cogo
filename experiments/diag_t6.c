/* TSan bisect 6: instrumented pacer tick - which branch, when */
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include "cogo/cogo.h"
#include "cogo/timer.h"
static atomic_int s_res = -1;
static cogo_result body(void *ctx){
    cogo_pacer *p = (cogo_pacer *)ctx;
    cogo_us due = cogo_pacer_due_us(p);
    cogo_us t0 = cogo_now_us();
    fprintf(stderr,"[b] enter now=%ld due=%ld lead=%ld\n",(long)t0,(long)due,(long)(due-t0));
    cogo_result r = cogo_pacer_tick(p, NULL);
    fprintf(stderr,"[a] tick r=%d dt=%ld\n",(int)r,(long)(cogo_now_us()-t0));
    atomic_store(&s_res,(int)r); return COGO_OK;}
int main(void){
    cogo_start(4,0,NULL);
    cogo_pacer *p = cogo_pacer_new(25*1000);
    cogo_go(body,p);
    for(int i=0;i<3000&&atomic_load(&s_res)==-1;i++){struct timespec ts={0,1000000};nanosleep(&ts,NULL);}
    printf("res=%d\n",atomic_load(&s_res));
    cogo_pacer_destroy(p);
    cogo_scheduler_stop(cogo_default_scheduler()); return 0;}
