/* Memory that Windows will not promise (its limit: RAM and page file; here a job's, for this program alone): a touch waits for some
   to be given back, and a program that gets none dies saying so (winmem.c, winsig.c). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
enum { M = 1 << 20 };
static char *map(long n) { char *p = mmap(0, (size_t)n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); return p == MAP_FAILED ? 0 : p; }
static int limit(long n) /* at most n bytes promised to this program */
{
    void *k = dlopen("kernel32.dll", RTLD_NOW);
    long (*job)(long, long) = (void *)dlsym(k, "CreateJobObjectW"), (*me)(void) = (void *)dlsym(k, "GetCurrentProcess");
    int (*set)(long, int, void *, int) = (void *)dlsym(k, "SetInformationJobObject"), (*add)(long, long) = (void *)dlsym(k, "AssignProcessToJobObject");
    struct { long times[2]; unsigned flags; long ws[2]; unsigned n; long aff; unsigned prio, sched; long io[6], process, all, peak[2]; } x = {.flags = 0x100, .process = n};
    const long j = job(0, 0);
    return set(j, 9, &x, sizeof x) && add(j, me());
}
static void *give(void *p) { usleep(1500000); munmap(p, 600l * M); return 0; }
int main(int c, char **v)
{
    int e[2], st;
    if (c > 1) {
        if (!limit(1024l * M)) _exit(3);
        char *p = map(600l * M), *q = map(800l * M), *r;
        if (!p || !q) _exit(4);
        memset(p, 1, 600l * M);
        pthread_t t;
        pthread_create(&t, 0, give, p);
        long bad = 0;
        for (long i = 0; i < 800l * M; i += 4096) bad += q[i] != 0, q[i] = 2;
        pthread_join(t, 0);
        printf("given back in time: %ld wrong\n", bad), fflush(stdout);
        if (!(r = map(800l * M))) _exit(5);
        for (long i = 0; i < 800l * M; i += 4096) r[i] = 3;
        _exit(6);
    }
    pipe(e);
    if (!fork()) { /* (a program of its own: what the library itself says goes to the standard error Windows gave it at its start) */
        dup2(e[1], 2), close(e[0]), close(e[1]);
        execl(v[0], v[0], "touch", (char *)0);
        _exit(7);
    }
    close(e[1]);
    char b[2048];
    long n = 0, g;
    while (n < (long)sizeof b - 1 && (g = read(e[0], b + n, sizeof b - 1 - (size_t)n)) > 0) n += g;
    b[n] = 0;
    wait(&st);
    const char *w = strstr(b, "waiting for memory"), *k = strstr(b, "killed by SIGSEGV"), *o = strstr(b, "out of memory: Windows has promised ");
    printf("not given back: signal %d, status %d; said that it waits %d, once %d, how it ended %d, why %d\n", WIFSIGNALED(st) ? WTERMSIG(st) : 0,
           WIFEXITED(st) ? WEXITSTATUS(st) : 0, w != 0, w && !strstr(w + 1, "waiting for memory"), k != 0, o > k);
}
