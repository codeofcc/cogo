/* TSan bisect 2: pacer disabled tick (no suspend) + enabled tick with big interval (no suspend) */
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include "cogo/cogo.h"
#include "cogo/timer.h"
static atomic_int s_res = -1;
static cogo_result body(void *ctx){(void)ctx;
    cogo_pacer *p = cogo_pacer_new(0);
    cogo_us b=7; cogo_result r1 = cogo_pacer_tick(p,&b);
    cogo_pacer_destroy(p);
    atomic_store(&s_res,(int)(r1*100+b)); return COGO_OK;}
int main(void){
    cogo_start(4,0,NULL);
    cogo_go(body,NULL);
    for(int i=0;i<3000&&atomic_load(&s_res)==-1;i++){struct timespec ts={0,1000000};nanosleep(&ts,NULL);}
    printf("res=%d\n",atomic_load(&s_res));
    cogo_scheduler_stop(cogo_default_scheduler()); return 0;}
