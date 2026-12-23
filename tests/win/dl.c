/* A shared object of mcc --target=x86_64-windows -shared (dl_so.c) loaded into a Windows program: its constructor, what it
   calls in the C library, its thread-local objects in threads that were there before and in new ones, unloading. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <semaphore.h>
static int (*bump)(void);
static long *(*where)(void);
static sem_t go;
static void *th(void *a)
{
    long n = 0;
    if ((long)a & 1) sem_wait(&go);
    for (int i = 0; i < (long)a; i++) n = bump();
    *where() += n;
    return (void *)*where();
}
int main(void)
{
    pthread_t t[8];
    long s = 0;
    sem_init(&go, 0, 0);
    for (long i = 0; i < 8; i += 2) pthread_create(&t[i], 0, th, (void *)(i + 1)); /* (they wait for the object) */
    void *h = dlopen("./dl.so", RTLD_NOW);
    if (!h) return puts(dlerror()), 1;
    bump = (int (*)(void))dlsym(h, "bump"), where = (long *(*)(void))dlsym(h, "where");
    double (*f)(double) = (double (*)(double))dlsym(h, "f");
    int (*in)(void) = (int (*)(void))dlsym(h, "init_seen");
    printf("f %.3f, constructor %d\n", f(1), in());
    for (int i = 0; i < 8; i += 2) sem_post(&go);
    for (long i = 1; i < 8; i += 2) pthread_create(&t[i], 0, th, (void *)(i + 1));
    for (int i = 0; i < 8; i++) { void *r; pthread_join(t[i], &r); s += (long)r; }
    printf("threads %ld, here %d %ld\n", s, bump(), *where());
    printf("not there: %d\n", dlsym(h, "nothing") == 0);
    printf("closed %d\n", dlclose(h));
    printf("no file: %d\n", dlopen("./no.so", RTLD_NOW) == 0);
    return 0;
}
