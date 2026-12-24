/* What a Windows program shares with those it starts: locks of files, that belong to the open file and not to who took
   them; files that Windows has not; and pipes, one end waiting. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static const char *self;
static int ended(pid_t p) { int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int run(const char *what, int fd) /* this program anew, or a fork of it, with fd as 9 */
{
    pid_t p;
    char *v[] = {(char *)self, (char *)what, 0};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (fd >= 0) posix_spawn_file_actions_adddup2(&fa, fd, 9);
    return posix_spawn(&p, self, &fa, 0, v, environ) ? 99 : ended(p);
}
static int lock(int fd, int op) { return flock(fd, op | LOCK_NB) ? errno == EWOULDBLOCK ? 1 : 2 : 0; }
static int other(int op) { const int f = open("lk", O_RDWR | O_CREAT, 0644), r = lock(f, op); close(f); return r; }
static int sh(const char *c) { return WEXITSTATUS(system(c)); }
static int p[2];
static void *waits(void *n)
{
    static char b[1 << 20];
    return (void *)read(p[0], b, (size_t)n);
}
int main(int c, char **v)
{
    char b[4096];
    self = "/proc/self/exe";
    if (c > 1) {
        if (!strcmp(v[1], "ex")) return lock(9, LOCK_EX);
        if (!strcmp(v[1], "sh")) return lock(9, LOCK_SH);
        if (!strcmp(v[1], "un")) return lock(9, LOCK_UN);
        if (!strcmp(v[1], "other")) return other(LOCK_EX);
        if (!strcmp(v[1], "hold")) { lock(9, LOCK_EX); write(1, "h", 1); read(0, b, 1); return 0; }
        if (!strcmp(v[1], "full")) return write(9, b, 1) == -1 && errno == ENOSPC ? 7 : 1;
        const ssize_t n = read(9, b, 16); /* read */
        struct stat st;
        return n != 16 ? 1 : fstat(9, &st) ? 2 : lseek(9, 0, SEEK_CUR) != atoi(v[1]) ? 3 : 0;
    }
    setvbuf(stdout, 0, _IOLBF, 0);
    unlink("order"); unlink("n");
    int f = open("lk", O_RDWR | O_CREAT, 0644);
    printf("taken by a program that ended: %d, held against another open file %d, another process %d\n", run("ex", f), other(LOCK_EX), run("other", -1));
    printf("the same open file has it: %d %d\n", lock(f, LOCK_EX), run("ex", f));
    printf("turned into a shared one: %d, shared %d, not exclusive %d\n", run("sh", f), other(LOCK_SH), other(LOCK_EX));
    printf("given up by a child: %d, free %d\n", run("un", f), other(LOCK_EX));
    pid_t k = fork();
    if (!k) _exit(lock(f, LOCK_EX));
    printf("by a forked child: %d, held %d\n", ended(k), other(LOCK_SH));
    printf("given up here %d, free %d\n", lock(f, LOCK_UN), other(LOCK_EX));
    lock(f, LOCK_EX);
    printf("taken here, given up by a child: %d, free %d\n", run("un", f), other(LOCK_EX));
    lock(f, LOCK_EX); close(f);
    printf("closed: free %d\n", other(LOCK_EX));
    /* the holder is killed; one that has the open file too keeps the lock */
    int in[2], out[2];
    pipe2(in, O_CLOEXEC); pipe2(out, O_CLOEXEC);
    f = open("lk", O_RDWR | O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0); posix_spawn_file_actions_adddup2(&fa, out[1], 1); posix_spawn_file_actions_adddup2(&fa, f, 9);
    char *hv[] = {(char *)self, "hold", 0};
    posix_spawn(&k, self, &fa, 0, hv, environ); read(out[0], b, 1);
    close(f);
    printf("held by the child alone: %d", other(LOCK_EX));
    kill(k, SIGKILL); ended(k);
    printf(", killed: free %d\n", other(LOCK_EX));
    /* as scripts have it */
    printf("sh: %d", sh("exec 9> lk; flock -n 9 || exit 3; sh -c 'exec 8> lk; flock -n 8'; [ $? = 1 ]"));
    printf(" %d", sh("exec 9>> lk; flock -n 9 || exit 3; flock -n lk true && exit 4; flock -u 9; flock -n lk true"));
    printf(" %d", sh("( flock 9; sleep 0.3; echo a >> order ) 9> lk & sleep 0.1; ( flock 9; echo b >> order ) 9> lk; wait; [ \"$(tr -d '\\n' < order)\" = ab ]"));
    printf(" %d\n", sh("i=0; while [ $i -lt 12 ]; do ( flock 9; n=$(cat n 2> /dev/null || echo 0); echo $((n + 1)) > n ) 9> lk & i=$((i + 1)); done; wait; [ $(cat n) = 12 ]"));
    /* files that Windows has not go on to a program */
    const char *const names[] = {"/proc/meminfo", "/etc/passwd", "/proc/cpuinfo", "/dev/zero", "/dev/urandom"};
    for (int i = 0; i < 5; i++) {
        f = open(names[i], O_RDONLY);
        read(f, b, 5);
        printf("%s %d", names[i], run(i < 3 ? "21" : "0", f));
        printf(" and on at %ld\n", (long)lseek(f, 0, SEEK_CUR)); /* (the position is the open file's) */
        close(f);
    }
    f = open("/dev/full", O_WRONLY);
    printf("/dev/full %d\n", run("full", f));
    printf("another's program: %d\n", sh("findstr.exe root: < /etc/passwd > found || findstr.exe : < /etc/passwd > found; [ -s found ]"));
    /* a reader that waits leaves room */
    static const long sizes[] = {100, 65536, 1 << 20};
    for (int i = 0; i < 3; i++) {
        pthread_t t;
        void *got;
        pipe(p);
        fcntl(p[1], F_SETFL, O_NONBLOCK);
        pthread_create(&t, 0, waits, (void *)sizes[i]);
        usleep(100000);
        struct pollfd q = {p[1], POLLOUT, 0};
        const int r = poll(&q, 1, 1000);
        const ssize_t w = write(p[1], "hi", 2);
        close(p[1]);
        pthread_join(t, &got);
        printf("a read of %ld waits: poll %d, write %zd, read %ld\n", sizes[i], r, w, (long)got);
        close(p[0]);
    }
    pipe2(p, O_NONBLOCK);
    static char big[1 << 17];
    ssize_t w = write(p[1], big, sizeof big), n, sum = 0;
    printf("full after %zd, then %zd", w, write(p[1], big, 1));
    while ((n = read(p[0], big, sizeof big)) > 0) sum += n;
    printf(", read %zd, then %zd %d\n", sum, n, errno == EAGAIN);
    return 0;
}
