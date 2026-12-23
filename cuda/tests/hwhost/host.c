/* The driver calls functions of ours: cuLaunchHostFunc, cuStreamAddCallback, a graph's host node, what cuGetProcAddress finds -
   on threads of the driver's, which must find thread-local objects, malloc and stdio as our own threads do. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static __thread int tl = 5;
static int calls, bad, here;
static pthread_t first;
static void fn(void *p)
{
    char *q = malloc(100);
    if (tl < 5) bad++;
    tl++;
    sprintf(q, "%g", *(double *)p);
    if (strcmp(q, "1.5")) bad++;
    free(q);
    if (pthread_equal(pthread_self(), first)) here++;
    __atomic_fetch_add(&calls, 1, __ATOMIC_SEQ_CST);
}
static void cb(void *stream, int status, void *p) { (void)stream; if (status) bad++; fn(p); }

#define F(r, n, args) r (*n) args = (r (*) args)dlsym(h, #n); if (!n) { printf("FAIL: no " #n "\n"); return 1; }
int main(void)
{
    void *h = dlopen("libcuda.so.1", RTLD_NOW), *ctx, *g, *n, *e, *p = 0;
    double x = 1.5;
    int i, r, st = -1;
    if (!h) { printf("SKIP: %s\n", dlerror()); return 0; }
    F(int, cuInit, (unsigned))
    F(int, cuDevicePrimaryCtxRetain, (void **, int))
    F(int, cuCtxSetCurrent, (void *))
    F(int, cuCtxSynchronize, (void))
    F(int, cuLaunchHostFunc, (void *, void (*)(void *), void *))
    F(int, cuStreamAddCallback, (void *, void (*)(void *, int, void *), void *, unsigned))
    F(int, cuGraphCreate, (void **, unsigned))
    F(int, cuGraphAddHostNode, (void **, void *, const void *, size_t, const void *))
    F(int, cuGraphHostNodeGetParams, (void *, void *))
    F(int, cuGraphInstantiateWithFlags, (void **, void *, unsigned long long))
    F(int, cuGraphLaunch, (void *, void *))
    F(int, cuGetProcAddress_v2, (const char *, void **, int, unsigned long long, int *))
    first = pthread_self();
    r = cuInit(0);
    if (r == 100) { printf("SKIP: no device\n"); return 0; }
    r |= cuDevicePrimaryCtxRetain(&ctx, 0);
    r |= cuCtxSetCurrent(ctx);
    for (i = 0; i < 64; i++) r |= i & 1 ? cuLaunchHostFunc(0, fn, &x) : cuStreamAddCallback(0, cb, &x, 0);
    r |= cuCtxSynchronize();
    printf("host functions and callbacks: error %d, %d calls, %d bad, %d on this thread\n", r, calls, bad, here);
    struct { void *fn, *data; } hn = {(void *)fn, &x}, back = {0, 0};
    r = cuGraphCreate(&g, 0) | cuGraphAddHostNode(&n, g, 0, 0, &hn) | cuGraphHostNodeGetParams(n, &back) | cuGraphInstantiateWithFlags(&e, g, 0);
    for (i = 0; i < 10; i++) r |= cuGraphLaunch(e, 0);
    r |= cuCtxSynchronize();
    printf("a graph's host node: error %d, %d calls, %d bad, asked back %d\n", r, calls, bad, back.fn == (void *)fn && back.data == &x);
    r = cuGetProcAddress_v2("cuLaunchHostFunc", &p, 12000, 0, &st);
    if (p) r |= ((int (*)(void *, void (*)(void *), void *))p)(0, fn, &x) | cuCtxSynchronize();
    printf("cuGetProcAddress's: error %d, %d, %d calls\n", r, st, calls);
    puts(calls == 75 && !bad && !here && !r ? "ok" : "FAIL");
    return 0;
}
