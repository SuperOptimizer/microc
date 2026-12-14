/* getenv in threads while another thread changes the environment: getenv takes no lock (stdlib.c), so what setenv,
   unsetenv and putenv do must never leave a reader a freed or moved array, nor hide a variable nobody touched. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define READERS 16
#define READS 200000
static volatile int stop;
static int bad;

static void *reader(void *arg)
{
    int i;
    (void)arg;
    for (i = 0; i < READS; i++) {
        const char *p = getenv("ENVT_KEEP"), *x = getenv("ENVT_FLIP");
        if (!p || strcmp(p, "kept") || (x && strcmp(x, "a") && strcmp(x, "bb")))
            __atomic_fetch_add(&bad, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

static void *writer(void *arg)
{
    char name[32];
    int i = 0;
    (void)arg;
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        snprintf(name, sizeof name, "ENVT_W%d", i % 50);
        if (i % 3 == 2)
            unsetenv(name);
        else
            setenv(name, "w", 1);
        setenv("ENVT_FLIP", i & 1 ? "a" : "bb", 1);
        if (i % 7 == 0)
            unsetenv("ENVT_FLIP");
        i++;
    }
    return 0;
}

int main(void)
{
    pthread_t r[READERS], w;
    int i;
    setenv("ENVT_KEEP", "kept", 1);
    pthread_create(&w, 0, writer, 0);
    for (i = 0; i < READERS; i++)
        pthread_create(&r[i], 0, reader, 0);
    for (i = 0; i < READERS; i++)
        pthread_join(r[i], 0);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(w, 0);
    if (bad || !getenv("ENVT_KEEP")) {
        printf("envthreads: %d bad reads\n", bad);
        return 1;
    }
    unsetenv("ENVT_KEEP");
    printf("envthreads: ok\n");
    return getenv("ENVT_KEEP") != 0;
}
