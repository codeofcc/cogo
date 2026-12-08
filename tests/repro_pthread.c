/* minimal: static-linked pthread_create + mutex + cond on the board */
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int flag = 0;

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&m);
    flag = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&m);
    return NULL;
}

int main(void)
{
    pthread_t th;
    printf("before create\n");
    fflush(stdout);
    if (pthread_create(&th, NULL, worker, NULL) != 0) {
        printf("create failed\n");
        return 1;
    }
    pthread_mutex_lock(&m);
    while (!flag) {
        pthread_cond_wait(&cv, &m);
    }
    pthread_mutex_unlock(&m);
    pthread_join(th, NULL);
    printf("ok flag=%d\n", flag);
    return 0;
}
