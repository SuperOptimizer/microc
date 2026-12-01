/* Thread-local objects of the program, of a shared object it needs, and of one it loads with dlopen, each seen
   from several threads: every thread has its own copy with the initial value, also a thread that was started
   before the object was loaded. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "tls.h"

__thread int main_tls = 100;
static __thread char main_buf[32] = "main";
__thread long main_zero;
static __thread __attribute__((aligned(64))) long main_wide = 7;

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int stage, arrived;
static int (*dl_bump)(int);
static int *(*dl_addr)(void);
static int results[4][8];

static void wait_stage(int s)
{
    pthread_mutex_lock(&m);
    arrived++;
    pthread_cond_broadcast(&cv);
    while (stage < s)
        pthread_cond_wait(&cv, &m);
    pthread_mutex_unlock(&m);
}

static void *run(void *arg)
{
    int id = (int)(long)arg, k;
    int *r = results[id];
    for (k = 0; k <= id; k++) {
        main_tls++;
        lib_tls += 2;
        lib_bump_static();
    }
    main_zero += id;
    strcat(main_buf, "+");
    r[0] = main_tls;
    r[1] = lib_tls;
    r[2] = lib_get_static();
    r[3] = (int)main_zero + (int)main_wide + ((unsigned long)&main_wide % 64 == 0 ? 1000 : 0);
    r[4] = lib_get_tls() == lib_tls && lib_tls_addr() == &lib_tls;
    r[5] = (int)strlen(main_buf);
    wait_stage(1); /* until the main thread has loaded the third object */
    for (k = 0; k <= id; k++)
        r[6] = dl_bump(3);
    r[7] = *dl_addr() == r[6];
    return 0;
}

int main(void)
{
    pthread_t t[4];
    void *h;
    int k, j;
    for (k = 0; k < 4; k++)
        pthread_create(&t[k], 0, run, (void *)(long)k);
    pthread_mutex_lock(&m);
    while (arrived < 4)
        pthread_cond_wait(&cv, &m);
    pthread_mutex_unlock(&m);
    h = dlopen(TLS_DL, RTLD_NOW);
    if (!h) {
        printf("dlopen failed\n");
        return 1;
    }
    dl_bump = (int (*)(int))dlsym(h, "dl_bump");
    dl_addr = (int *(*)(void))dlsym(h, "dl_addr");
    printf("main before: dl %d\n", dl_bump(1));
    pthread_mutex_lock(&m);
    stage = 1;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&m);
    for (k = 0; k < 4; k++)
        pthread_join(t[k], 0);
    for (k = 0; k < 4; k++) {
        printf("thread %d:", k);
        for (j = 0; j < 8; j++)
            printf(" %d", results[k][j]);
        printf("\n");
    }
    printf("main: %d %d %d %ld %s dl %d\n", main_tls, lib_tls, lib_get_static(), main_zero, main_buf, dl_bump(0));
    {
        int *p = (int *)dlsym(h, "dl_tls");
        printf("dlsym of a thread-local object: %d\n", p && p == ((int *(*)(void))dlsym(h, "dl_tls_addr"))());
    }
    return 0;
}
