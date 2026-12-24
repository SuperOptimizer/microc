/* Files of a Windows program: names Windows would refuse or cut, files open while renamed and removed, many readers of
   one descriptor, locks between processes, mappings shared by them, what /proc says. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static int fd;
static void *reader(void *a)
{
    unsigned x = (unsigned)(long)a * 7919 + 1;
    long bad = 0;
    int b[256];
    for (int i = 0; i < 2000; i++) {
        x = x * 1103515245 + 12345;
        const long at = x % (4 << 20);
        if (pread(fd, b, sizeof b, at * 4) < 4 || b[0] != (int)(at * 3)) bad++;
    }
    return (void *)bad;
}
static char *text(const char *p)
{
    static char b[1 << 16];
    const int f = open(p, O_RDONLY);
    const ssize_t n = f < 0 ? 0 : read(f, b, sizeof b - 1);
    b[n < 0 ? 0 : n] = 0;
    if (f >= 0) close(f);
    return b;
}
int main(void)
{
    setvbuf(stdout, 0, _IOLBF, 0);
    char p[2048] = "long", b[256];
    struct stat st;
    mkdir(p, 0755);
    for (int i = 0; i < 12; i++) { strcat(p, "/a_directory_whose_name_is_long_enough"); if (mkdir(p, 0755) && errno != EEXIST) break; }
    strcat(p, "/file: with*odd?\"names\"|.");
    fd = open(p, O_RDWR | O_CREAT, 0644);
    printf("a path of %d, made %d\n", (int)strlen(p) > 400, fd >= 0);
    write(fd, "hello", 5); close(fd);
    *strrchr(p, '/') = 0;
    DIR *d = opendir(p);
    for (struct dirent *e; (e = readdir(d));) if (e->d_name[0] != '.') printf("entry <%s>\n", e->d_name);
    closedir(d);
    fd = open("a", O_RDWR | O_CREAT | O_TRUNC, 0644);
    write(fd, "first", 5);
    int g = open("b", O_RDWR | O_CREAT | O_TRUNC, 0644);
    write(g, "second", 6);
    printf("renamed over an open file %d\n", rename("b", "a"));
    printf("the old one still reads %zd, the name gives %s\n", pread(fd, b, 9, 0), text("a"));
    printf("removed while open %d, gone %d\n", unlink("a"), access("a", F_OK));
    printf("still written %zd\n", pwrite(g, "x", 1, 0));
    close(fd); close(g);
    close(open("new", O_RDWR | O_CREAT, 0644)); close(open("ro", O_RDWR | O_CREAT, 0644)); chmod("ro", 0444);
    printf("renamed over a read-only file %d, from one %d\n", rename("new", "ro"), (chmod("ro", 0444), rename("ro", "new")));
    chmod("new", 0644);
    unlink("ap");
    fd = open("ap", O_RDWR | O_CREAT | O_APPEND, 0644);
    write(fd, "one", 3); lseek(fd, 0, SEEK_SET); write(fd, "two", 3);
    printf("appended %s\n", text("ap"));
    symlink("ap", "ln");
    lstat("ln", &st);
    b[readlink("ln", b, sizeof b - 1)] = 0;
    printf("link %d to %.2s reads %s\n", S_ISLNK(st.st_mode), b, text("ln"));
    /* many readers of one descriptor: its position stays */
    static int v[4 << 20];
    for (int i = 0; i < 4 << 20; i++) v[i] = i * 3;
    fd = open("data", O_RDWR | O_CREAT | O_TRUNC, 0644);
    printf("written %zd\n", write(fd, v, sizeof v));
    lseek(fd, 77, SEEK_SET);
    pthread_t t[16];
    long bad = 0;
    void *r;
    for (long i = 0; i < 16; i++) pthread_create(&t[i], 0, reader, (void *)i);
    for (int i = 0; i < 16; i++) pthread_join(t[i], &r), bad += (long)r;
    printf("16 readers, %ld wrong, position %ld\n", bad, (long)lseek(fd, 0, SEEK_CUR));
    /* a lock another process holds */
    int go[2], ok[2];
    pipe(go); pipe(ok);
    pid_t k = fork();
    if (!k) { const int f = open("lock", O_RDWR | O_CREAT, 0644); flock(f, LOCK_EX); write(ok[1], "l", 1); read(go[0], b, 1); _exit(0); }
    read(ok[0], b, 1);
    g = open("lock", O_RDWR | O_CREAT, 0644);
    errno = 0;
    const int held = flock(g, LOCK_EX | LOCK_NB), e = errno;
    write(go[1], "g", 1);
    printf("held %d %d, free when its holder ended %d\n", held, e == EWOULDBLOCK, flock(g, LOCK_EX));
    waitpid(k, 0, 0);
    /* memory shared with a child: anonymous, by name, of a file */
    int *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    const int s = open("/dev/shm/mcc-win-test", O_RDWR | O_CREAT, 0600);
    ftruncate(s, 8192);
    int *q = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, s, 0), *w = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int mf = memfd_create("x", 0);
    ftruncate(mf, 4096);
    int *y = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mf, 0);
    if (!(k = fork())) { m[3] = 5; q[1000] = 6; w[2] = 7; y[1] = 8; v[1] = 9; _exit(0); }
    waitpid(k, 0, 0);
    int x = 0;
    pread(fd, &x, 4, 8);
    printf("shared %d %d %d %d, private %d\n", m[3], q[1000], x, y[1], v[1]);
    unlink("/dev/shm/mcc-win-test");
    /* /proc */
    const ssize_t n = readlink("/proc/self/exe", b, sizeof b - 1);
    b[n < 0 ? 0 : n] = 0;
    printf("exe %d\n", access(b, X_OK));
    printf("status %d meminfo %d", strstr(text("/proc/self/status"), "VmRSS:") != 0, strstr(text("/proc/meminfo"), "MemAvailable:") != 0);
    printf(" cpuinfo %d maps %d\n", strstr(text("/proc/cpuinfo"), " avx2 ") != 0, strstr(text("/proc/self/maps"), "r-xp") != 0);
    printf("authorities %d\n", strstr(text("/etc/ssl/certs/ca-certificates.crt"), "-----BEGIN CERTIFICATE-----\nMII") != 0);
    printf("cpus %d\n", sysconf(_SC_NPROCESSORS_ONLN) > 0);
    return 0;
}
