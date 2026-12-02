/* -fcheck-assume, here by the function attribute (check_assume, [[mcc::check_assume]]): an assumption is a test
   where it stands, and a false one writes FILE:LINE: assumption failed: EXPR to standard error and aborts. Each
   violation runs in a child whose standard error is read back; the functions without the attribute go on assuming. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#define NI __attribute__((noinline))
#if __STDC_VERSION__ >= 202311L
#define CHK [[mcc::check_assume]]
#define ASSUME(e) [[assume(e)]]
#else
#define CHK __attribute__((check_assume))
#define ASSUME(e) __builtin_assume(e)
#endif
CHK NI static int f(int x)
{
    ASSUME(x >= 0);
    return x / 8;
}
CHK NI static int g(int x, int w)
{
    ASSUME(w == 512 && x != 7);
    return x / w;
}
CHK NI static int h(int x)
{
    if (x > 1000)
        __builtin_unreachable();
    return x + 1;
}
CHK NI static long al(const long *p)
{
    const long *q = __builtin_assume_aligned(p, 32);
    return q[0];
}
static int calls;
NI static int count(void) { return ++calls; }
CHK NI static int notrun(int x)
{
    __builtin_assume(count() > 100); /* writes: neither run nor tested (a warning) */
    return x + calls;
}
NI static int plain(int x)
{
    ASSUME(x >= 0); /* not tested: no attribute */
    return x / 8;
}
static long arr[8] __attribute__((aligned(32))) = {41, 42};

static void try(int k)
{
    int fd[2], st = 0;
    char buf[256];
    ssize_t n, len = 0;
    pid_t pid;
    if (pipe(fd))
        exit(2);
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        int r = 0;
        dup2(fd[1], 2);
        close(fd[0]);
        close(fd[1]);
        signal(SIGABRT, SIG_DFL);
        if (k == 0)
            r = f(100) + g(5120, 512) + h(3) + (int)al(arr) + notrun(1);
        if (k == 1)
            r = f(-9);
        if (k == 2)
            r = g(7, 512);
        if (k == 3)
            r = h(2000);
        if (k == 4)
            r = (int)al(arr + 1);
        if (k == 5)
            r = g(8, 256);
        fprintf(stderr, "returned %d\n", r);
        _exit(0);
    }
    close(fd[1]);
    while ((n = read(fd[0], buf + len, sizeof buf - 1 - (size_t)len)) > 0)
        len += n;
    buf[len] = 0;
    close(fd[0]);
    waitpid(pid, &st, 0);
    {
        char *base = strstr(buf, "assume_chk.c"); /* (the file's name as the compiler was given it: without the directories) */
        printf("%d: %s%s", k, WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT ? "abort: " : WIFEXITED(st) ? "exit: " : "?: ", base ? base : buf);
    }
}

int main(void)
{
    int k;
    for (k = 0; k <= 5; k++)
        try(k);
    printf("%d\n", plain(64));
    return 0;
}
