/* TSan bisect 3: pacer tick with 8MB coroutine stacks (cogo_init options) */
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include "cogo/cogo.h"
#include "cogo/config.h"
#include "cogo/timer.h"
static atomic_int s_res = -1;
static cogo_result body(void *ctx){
    cogo_pacer *p = (cogo_pacer *)ctx;
    cogo_result r = cogo_pacer_tick(p, NULL);
    atomic_store(&s_res,(int)r); return COGO_OK;}
int main(void){
    cogo_options opt; cogo_options_init(&opt);
    opt.stack_size = 8u*1024u*1024u;
    cogo_init(&opt);
    cogo_start(4,0,NULL);
    cogo_pacer *p = cogo_pacer_new(25*1000);
    cogo_go(body,p);
    for(int i=0;i<3000&&atomic_load(&s_res)==-1;i++){struct timespec ts={0,1000000};nanosleep(&ts,NULL);}
    printf("res=%d\n",atomic_load(&s_res));
    cogo_scheduler_stop(cogo_default_scheduler()); return 0;}
