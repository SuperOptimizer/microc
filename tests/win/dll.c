/* dlopen and dlsym of Windows' DLLs, a function of ours that a DLL calls, and threads that a DLL made (windll.c) */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void *__win_callback(void *fn), *__win_function(void *fn);
static __thread int tl = 5;
static int calls, bad, dtors;
static pthread_key_t key;

static void gone(void *p) { __atomic_fetch_add(&dtors, 1, __ATOMIC_SEQ_CST); free(p); }
static unsigned long body(void *p)
{
    char *q = malloc(100);
    if (tl != 5) bad++;
    tl++;
    sprintf(q, "%g", *(double *)p);
    if (strcmp(q, "1.5")) bad++;
    free(q);
    if (pthread_getspecific(key)) bad++;
    pthread_setspecific(key, malloc(3));
    __atomic_fetch_add(&calls, 1, __ATOMIC_SEQ_CST);
    return 77;
}
static long many(int a, int b, int c, int d, long e, int f, int g, int h) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h; }
static int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

int main(void)
{
    /* there and back: our convention, Windows', ours, with values alive over the calls */
    long (*m)(int, int, int, int, long, int, int, int) = (void *)__win_function(__win_callback((void *)many));
    double acc = 0;
    long s = 0;
    for (int i = 0; i < 1000; i++) { acc += i * .5; s += m(i, 1, 2, 3, 4l << 33, 5, 6, 7) - i; }
    printf("many %ld %ld %g\n", m(1, 2, 3, 4, 5, 6, 7, 8), s, acc);

    void *crt = dlopen("msvcrt.dll", RTLD_NOW);
    void (*sort)(void *, size_t, size_t, void *) = (void *)dlsym(crt, "qsort");
    int v[50], ok = 1;
    for (int i = 0; i < 50; i++) v[i] = i * 37 % 50;
    sort(v, 50, sizeof *v, __win_callback((void *)cmp));
    for (int i = 0; i < 50; i++) ok &= v[i] == i;
    printf("a DLL's qsort with our comparison: %s\n", ok ? "ok" : "WRONG");

    void *k = dlopen("kernel32.dll", RTLD_NOW);
    long (*CreateThread)(void *, long, void *, void *, int, int *) = (void *)dlsym(k, "CreateThread");
    unsigned (*WaitForSingleObject)(long, unsigned) = (void *)dlsym(k, "WaitForSingleObject");
    int (*GetExitCodeThread)(long, unsigned *) = (void *)dlsym(k, "GetExitCodeThread");
    int (*CloseHandle)(long) = (void *)dlsym(k, "CloseHandle");
    double x = 1.5;
    unsigned code = 0;
    pthread_key_create(&key, gone);
    for (int r = 0; r < 25; r++) {
        long t[8];
        int id;
        for (int i = 0; i < 8; i++) t[i] = CreateThread(0, 65536, __win_callback((void *)body), &x, 0, &id);
        for (int i = 0; i < 8; i++) { WaitForSingleObject(t[i], ~0u); GetExitCodeThread(t[i], &code); CloseHandle(t[i]); if (code != 77) bad++; }
    }
    printf("threads of a DLL's: calls %d, bad %d, destructors %d\n", calls, bad, dtors);

    void *none = dlopen("nosuch.dll", RTLD_NOW);
    printf("%d %s\n", none != 0, dlerror());
    none = dlsym(k, "nosuch");
    printf("%d %s\n", none != 0, dlerror());
    fflush(stdout);
    int st = 0;
    if (!fork()) { unsigned (*pid)(void) = (void *)dlsym(k, "GetCurrentThreadId"); _exit(pid() ? 7 : 8); }
    wait(&st);
    printf("in a forked child: %d; dlclose %d\n", WEXITSTATUS(st), dlclose(k));
    return 0;
}
