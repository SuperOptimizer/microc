/* Mappings of a Windows program: one longer than its file, reservations unmapped a part at a time or after a part was used,
   memory that was never touched written to a file, a pipe. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
#define LAZY (ANON | MAP_NORESERVE)
enum { K = 1024, M = 1024 * K };
static char *map(long n, int prot, int fl, int fd) { char *p = mmap(0, (size_t)n, prot, fl, fd, 0); return p == MAP_FAILED ? 0 : p; }
static int inside(const char *p, const char *a, long n) { return p >= a && p < a + n; }
static void *halves(void *a) { for (int i = 0; i < 16; i += 2) munmap((char *)a + i * 512 * K, 512 * K); return 0; }
static int again(char *at) /* whether what lay there was given back: the same place can be had */
{
    char *p = mmap(at, 64 * K, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != at) return 0;
    munmap(p, 64 * K);
    return 1;
}
int main(void)
{
    static char b[8 * M];
    setvbuf(stdout, 0, _IOLBF, 0);
    /* a file's mapping keeps the addresses behind the file's end */
    int fd = open("five", O_RDWR | O_CREAT | O_TRUNC, 0644), bad = 0;
    write(fd, "12345", 5);
    for (int kind = 0; kind < 3; kind++) {
        char *f = map(M, kind == 2 ? RW : PROT_READ, kind ? MAP_SHARED : MAP_PRIVATE, fd), *a[64];
        for (int i = 0; i < 64; i++) { a[i] = map(64 * K, RW, ANON, -1); memset(a[i], i + 1, 64 * K); bad += inside(a[i], f, M); }
        bad += memcmp(f, "12345\0", 6) != 0;
        bad += mprotect(f, M, PROT_READ) != 0;
        if (!fork()) _exit(memcmp(f, "12345\0", 6) || a[3][5] != 4); /* (all of it is there in a forked child) */
        int st; wait(&st); bad += st != 0;
        bad += munmap(f, M) != 0;
        for (int i = 0; i < 64; i++) { for (int k = 0; k < 64 * K; k += 4 * K) bad += a[i][k] != i + 1; munmap(a[i], 64 * K); }
        bad += !again(f) || !again(f + 512 * K);
    }
    printf("longer than the file: %d wrong\n", bad);
    char *f = map(M, PROT_READ, MAP_PRIVATE, fd), *z = mmap(f + 256 * K, 64 * K, RW, ANON | MAP_FIXED, -1, 0);
    bad = z != f + 256 * K || (z[5] = 1, mprotect(z, 64 * K, PROT_READ)) || z[5] != 1 || f[0] != '1';
    munmap(f, 256 * K); bad += z[5] != 1; munmap(f + 256 * K, 768 * K);
    printf("memory put behind its end: %d wrong, given back %d\n", bad, again(f) && again(z));
    /* given back whether touched or not, whole or in parts */
    bad = 0;
    for (int i = 0; i < 6000; i++) {
        char *p = map(8 * M, RW, LAZY, -1);
        if (!p) { bad = i + 1; break; }
        p[i % 8 * M] = 1;
        munmap(p, 8 * M);
    }
    printf("6000 times 8 MB, a part touched: failed at %d\n", bad);
    for (int i = 0; i < 3000 && !bad; i++) {
        char *p = map(64l << 30, PROT_NONE, LAZY, -1);
        if (!p || mprotect(p + i * (long)M, 4096, RW)) { bad = i + 1; break; }
        p[i * (long)M] = 1;
        munmap(p, 64ul << 30);
    }
    printf("3000 times 64 GB reserved, a page used: failed at %d\n", bad);
    for (int i = 0; i < 3000 && !bad; i++) { /* the middle of a reservation, as who wants it aligned does */
        char *p = map(64l << 30, i & 1 ? PROT_NONE : RW, LAZY, -1), *q = p + (16l << 30);
        if (!p || mprotect(q, M, RW)) { bad = i + 1; break; }
        *q = 1;
        munmap(p, 16ul << 30); munmap(q + M, (48ul << 30) - M);
        if (*q != 1) bad = i + 1;
        munmap(q, M);
    }
    printf("3000 times in three parts: failed at %d\n", bad);
    char *p = map(8 * M, PROT_NONE, ANON, -1);
    munmap(p, 4 * M);
    bad = mmap(p + M, M, RW, ANON | MAP_FIXED, -1, 0) != p + M;
    p[M] = 7;
    munmap(p + 4 * M, 4 * M);
    printf("used again before the rest went: %d, %d wrong\n", p[M], bad);
    munmap(p + M, M);
    printf("then all given back: %d\n", again(p));
    bad = 0;
    for (int i = 0; i < 200; i++) {
        char *q = map(8 * M, RW, i & 1 ? LAZY : ANON, -1);
        pthread_t t[2];
        q[0] = 1;
        for (int k = 0; k < 2; k++) pthread_create(&t[k], 0, halves, q + k * 512 * K);
        for (int k = 0; k < 2; k++) pthread_join(t[k], 0);
        bad += !again(q);
    }
    printf("unmapped by two threads: %d left\n", bad);
    p = map(M, RW, LAZY, -1); p[0] = 1;
    p = mremap(p, M, 3 * M, MREMAP_MAYMOVE); p[3 * M - 1] = 2;
    p = mremap(p, 3 * M, 2 * M, MREMAP_MAYMOVE);
    bad = p[0] != 1; munmap(p, 2 * M);
    printf("grown and shrunk: %d wrong, given back %d\n", bad, again(p));
    /* memory not touched yet is zeros, to Windows too */
    p = map(8 * M, RW, LAZY, -1);
    fd = open("zeros", O_RDWR | O_CREAT | O_TRUNC, 0644);
    p[M] = 3;
    printf("write %zd", write(fd, p, 2 * M));
    printf(" pwrite %zd", pwrite(fd, p + 4 * M, 4096, 2 * M));
    memset(b, 9, sizeof b);
    bad = pread(fd, b, sizeof b, 0) != 2 * M + 4096;
    for (int i = 0; i < 2 * M + 4096; i++) bad += b[i] != (i == M ? 3 : 0);
    int e[2];
    pipe(e);
    printf(" to a pipe %zd, %d wrong\n", write(e[1], p + 6 * M, 4096), bad);
    printf("from a pipe %zd %d", read(e[0], p + 7 * M, 8192), p[7 * M]);
    lseek(fd, M, SEEK_SET);
    printf(", from a file %zd %d\n", read(fd, p + 5 * M, 4096), p[5 * M]);
    errno = 0;
    p = map(M, PROT_NONE, ANON, -1);
    printf("from no memory %zd %d\n", write(fd, p, 10), errno == EFAULT);
    return 0;
}
