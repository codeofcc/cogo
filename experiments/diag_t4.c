/* TSan bisect 4: pacer lifecycle in coroutine, no tick */
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include "cogo/cogo.h"
#include "cogo/timer.h"
static atomic_int s_res = -1;
static cogo_result body(void *ctx){(void)ctx;
    cogo_pacer *p = cogo_pacer_new(25*1000);
    cogo_us d = cogo_pacer_due_us(p);
    cogo_result r = cogo_pacer_rebase(p);
    atomic_store(&s_res,(int)(r*100+(d>0))); return COGO_OK;}
int main(void){
    cogo_start(4,0,NULL);
    cogo_pacer *p0 = cogo_pacer_new(25*1000); /* created on main like smoke */
    cogo_go(body,p0);
    for(int i=0;i<3000&&atomic_load(&s_res)==-1;i++){struct timespec ts={0,1000000};nanosleep(&ts,NULL);}
    printf("res=%d\n",atomic_load(&s_res));
    cogo_pacer_destroy(p0);
    cogo_scheduler_stop(cogo_default_scheduler()); return 0;}
