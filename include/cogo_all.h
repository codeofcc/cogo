/*
 * cogo.h - umbrella header. Include this; it is the whole public API.
 *
 * Minimal usage:
 *
 *     #include <cogo/cogo.h>
 *
 *     static cogo_result worker(void *ctx) {
 *         int n = *(int *)ctx;
 *         cogo_sleep_ms(100);
 *         printf("worker %d done\n", n);
 *         return COGO_OK;
 *     }
 *
 *     int main(void) {
 *         cogo_start(0, 0, NULL);              // cores, no growth
 *         int ids[4] = {0,1,2,3};
 *         cogo_waitgroup wg = COGO_WAITGROUP_INIT;
 *         for (int i = 0; i < 4; i++)
 *             cogo_waitgroup_go(&wg, worker, &ids[i]);
 *         cogo_waitgroup_wait(&wg);            // ids[] is still alive here
 *         cogo_shutdown();
 *         return 0;
 *     }
 */
#ifndef COGO_H
#define COGO_H

#include "cogo/config.h"
#include "cogo/cogo.h"
#include "cogo/sync.h"
#include "cogo/timer.h"

#if COGO_ENABLE_NETIO
#include "cogo/netio.h"
#endif

#endif /* COGO_H */
