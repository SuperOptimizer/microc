/* Signals in a Windows program: from exceptions, from the program itself, from timers, between processes and threads. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
static sigjmp_buf jb;
static void *volatile where;
static volatile int count, last;
static void jump(int s, siginfo_t *i, void *u) { (void)u; where = i->si_addr; siglongjmp(jb, s); }
static void note(int s) { count++; last = s; }
static int deep(int n) { char b[4096]; memset(b, n, sizeof b); return n < 0 ? 0 : deep(n + 1) + b[100]; }
static void *sleeper(void *a) { (void)a; errno = 0; const int r = usleep(5000000); return (void *)(long)(r < 0 && errno == EINTR); }
static void on(int s, void (*f)(int, siginfo_t *, void *), int fl)
{
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = f, a.sa_flags = SA_SIGINFO | fl;
    sigaction(s, &a, 0);
}
static int status(void (*f)(void))
{
    int st;
    const pid_t p = fork();
    if (!p) { f(); _exit(9); }
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) ? WTERMSIG(st) : -WEXITSTATUS(st);
}
static void segv(void) { signal(SIGSEGV, SIG_DFL); *(volatile int *)16 = 1; }
static void term(void) { raise(SIGTERM); }
static void ab(void) { abort(); }
/* PR_SET_PDEATHSIG through an execve; a group's kill reaches what a dead leader left */
static int alive(const char *f) 
{
    const int d = open(f, O_RDONLY);
    const long a = lseek(d, 0, SEEK_END);
    usleep(400000);
    const int r = lseek(d, 0, SEEK_END) != a;
    close(d);
    return r;
}
static void ticker(const char *f)
{
    char cmd[200];
    snprintf(cmd, sizeof cmd, "i=0; while [ $i -lt 100 ]; do i=$((i + 1)); echo x >> %s; sleep 0.05; done", f);
    execl("/bin/sh", "sh", "-c", cmd, (char *)0);
    _exit(127);
}
static void families(void)
{
    int st;
    pid_t p = fork();
    if (!p) {
        if (!fork()) { prctl(PR_SET_PDEATHSIG, SIGKILL); ticker("pd.txt"); }
        for (;;) pause();
    }
    while (access("pd.txt", F_OK)) usleep(20000);
    printf("the grandchild runs: %d\n", alive("pd.txt"));
    kill(p, SIGKILL);
    waitpid(p, &st, 0);
    usleep(300000);
    printf("after its parent's end: %d\n", alive("pd.txt"));
    if (!(p = fork())) {
        setpgid(0, 0);
        if (!fork()) ticker("pg.txt");
        while (access("pg.txt", F_OK)) usleep(20000);
        _exit(0);
    }
    waitpid(p, &st, 0);
    printf("left behind: %d, ", alive("pg.txt"));
    printf("killed %d, ", kill(-p, SIGKILL));
    usleep(300000);
    printf("then %d\n", alive("pg.txt"));
}
int main(void)
{
    setvbuf(stdout, 0, _IOLBF, 0);
    static char alt[65536];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
    int s;
    on(SIGSEGV, jump, 0), on(SIGFPE, jump, 0), on(SIGILL, jump, 0);
    if (!(s = sigsetjmp(jb, 1))) *(volatile int *)0x1234 = 1;
    printf("segv %d at %p\n", s == SIGSEGV, where);
    if (!(s = sigsetjmp(jb, 1))) { volatile int z = 0; z = 1 / z; }
    printf("fpe %d\n", s == SIGFPE);
    if (!(s = sigsetjmp(jb, 1))) __asm__("ud2");
    printf("ill %d\n", s == SIGILL);
    char *p = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!(s = sigsetjmp(jb, 1))) p[5] = 1;
    printf("read-only page %d at +%ld\n", s == SIGSEGV, (long)((char *)where - p));
    syscall(131, &ss, 0); /* sigaltstack */
    on(SIGSEGV, jump, SA_ONSTACK);
    if (!(s = sigsetjmp(jb, 1))) deep(0);
    printf("stack overflow %d\n", s == SIGSEGV);
    signal(SIGUSR1, note);
    raise(SIGUSR1); kill(getpid(), SIGUSR1);
    printf("raised %d\n", count);
    sigset_t set, old;
    sigemptyset(&set); sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    count = 0; raise(SIGUSR1); s = count;
    sigprocmask(SIG_SETMASK, &old, 0);
    printf("blocked %d then %d\n", s, count);
    struct sigaction a = {0};
    a.sa_handler = note;
    sigaction(SIGALRM, &a, 0);
    struct itimerval it = {{0, 0}, {0, 50000}};
    setitimer(ITIMER_REAL, &it, 0);
    errno = 0; s = pause();
    printf("alarm %d %d %d\n", s, errno == EINTR, last == SIGALRM);
    count = 0; setitimer(ITIMER_REAL, &it, 0);
    for (volatile long i = 0; !count; i++) {} /* (it must arrive in a loop without a call) */
    printf("alarm in a loop %d\n", count);
    int fd[2];
    char c;
    pipe(fd);
    setitimer(ITIMER_REAL, &it, 0);
    errno = 0; s = (int)read(fd[0], &c, 1);
    printf("read of a pipe %d %d\n", s, errno == EINTR);
    signal(SIGPIPE, SIG_IGN); close(fd[0]);
    errno = 0; s = (int)write(fd[1], "x", 1);
    printf("broken pipe %d %d\n", s, errno == EPIPE);
    pthread_t t;
    void *r;
    pthread_create(&t, 0, sleeper, 0); usleep(50000); pthread_kill(t, SIGUSR1); pthread_join(t, &r);
    printf("to a thread %ld\n", (long)r);
    pid_t k = fork();
    if (!k) { signal(SIGTERM, SIG_DFL); for (;;) pause(); }
    usleep(50000); kill(k, SIGTERM); waitpid(k, &s, 0);
    printf("child ended by %d\n", WIFSIGNALED(s) ? WTERMSIG(s) : -1);
    count = 0;
    k = fork();
    if (!k) { signal(SIGUSR2, note); while (!count) usleep(1000); _exit(last == SIGUSR2 ? 7 : 8); }
    usleep(100000); kill(k, SIGUSR2); waitpid(k, &s, 0);
    printf("child handled it: %d\n", WEXITSTATUS(s));
    k = fork();
    if (!k) { for (volatile long i = 0;; i++) {} }
    usleep(20000); kill(k, SIGKILL); waitpid(k, &s, 0);
    printf("killed %d\n", WTERMSIG(s));
    printf("deaths %d %d %d\n", status(segv), status(term), status(ab));
    printf("no such process %d\n", kill(k, 0) == -1 && errno == ESRCH);
    unlink("pd.txt"); unlink("pg.txt");
    families();
    return 0;
}
