/* tls_lib.c linked into a static program though compiled for a shared object: __tls_get_addr in a program
   without a loader. */
#include <pthread.h>
#include <stdio.h>
#include "tls.h"
static void *run(void *arg)
{
    int k, n = (int)(long)arg;
    for (k = 0; k < n; k++) {
        lib_tls += 2;
        lib_bump_static();
    }
    return (void *)(long)(lib_get_tls() == 20 + 2 * n && lib_get_static() == 300 + 6 * n && lib_tls_addr() == &lib_tls);
}
int main(void)
{
    pthread_t t[4];
    void *r;
    int k, good = 0;
    for (k = 0; k < 4; k++)
        pthread_create(&t[k], 0, run, (void *)(long)(k + 1));
    for (k = 0; k < 4; k++) {
        pthread_join(t[k], &r);
        good += r != 0;
    }
    printf("%s %d\n", lib_tls == 20 && lib_get_static() == 300 ? "ok" : "bad", good);
    return 0;
}
