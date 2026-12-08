/* TSan bisect 1: suspend_until only (no pacer) */
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include "cogo/cogo.h"
#include "cogo/timer.h"
static atomic_int s_res = -1;
static cogo_result body(void *ctx){(void)ctx;
    cogo_result r = cogo_suspend_until(cogo_now_us()+25*1000, NULL);
    atomic_store(&s_res,(int)r); return COGO_OK;}
int main(void){
    cogo_start(4,0,NULL);
    cogo_go(body,NULL);
    for(int i=0;i<3000&&atomic_load(&s_res)==-1;i++){struct timespec ts={0,1000000};nanosleep(&ts,NULL);}
    printf("res=%d\n",atomic_load(&s_res));
    cogo_scheduler_stop(cogo_default_scheduler()); return 0;}
