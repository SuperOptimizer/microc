/* Sockets, poll and names in a Windows program: a server and clients in threads and in another process. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static struct sockaddr_in at;
static void *client(void *a)
{
    const long id = (long)a;
    static char big[8][300000];
    char *b = big[id & 7];
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    size_t got = 0;
    if (connect(s, (struct sockaddr *)&at, sizeof at)) return (void *)1;
    memset(b, (int)id, 300000);
    for (size_t k = 0; k < 300000;) { const ssize_t n = send(s, b + k, 300000 - k, 0); if (n <= 0) return (void *)2; k += (size_t)n; }
    shutdown(s, SHUT_WR);
    long sum = 0, want = 0;
    char r[4096];
    ssize_t n;
    while ((n = recv(s, r, sizeof r, 0)) > 0) for (ssize_t i = 0; i < n; i++) sum += r[i], got++;
    want = 300000 * (id + 1);
    close(s);
    return (void *)(long)(got == 300000 && sum == want ? 0 : 3);
}
static void *serve(void *a)
{
    const int s = (int)(long)a;
    char b[8192];
    static __thread char all[300000];
    size_t k = 0;
    ssize_t n;
    while ((n = read(s, b, sizeof b)) > 0) for (ssize_t i = 0; i < n; i++) all[k++] = (char)(b[i] + 1);
    for (size_t d = 0; d < k; d += (size_t)n) if ((n = write(s, all + d, k - d)) <= 0) break;
    close(s);
    return 0;
}
/* an accept that another thread ends by shutdown */
static void *stop(void *a) { usleep(50000); return (void *)(long)shutdown((int)(long)a, SHUT_RDWR); }
int main(void)
{
    setvbuf(stdout, 0, _IOLBF, 0);
    int l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    socklen_t al = sizeof at;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    at.sin_family = AF_INET; at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    printf("bind %d listen %d\n", bind(l, (struct sockaddr *)&at, sizeof at), listen(l, 16));
    getsockname(l, (struct sockaddr *)&at, &al);
    printf("port %d\n", ntohs(at.sin_port) > 0);
    struct pollfd p = {l, POLLIN, 0};
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int none = poll(&p, 1, 100);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    printf("poll %d after its time %d\n", none, ms >= 90 && ms < 2000);
    pthread_t c[8], s[8];
    for (long i = 0; i < 8; i++) pthread_create(&c[i], 0, client, (void *)i);
    for (int i = 0; i < 8; i++) {
        poll(&p, 1, -1);
        const int f = accept(l, 0, 0);
        setsockopt(f, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_create(&s[i], 0, serve, (void *)(long)f);
    }
    long bad = 0;
    void *r;
    for (int i = 0; i < 8; i++) pthread_join(c[i], &r), bad += r != 0, pthread_join(s[i], 0);
    printf("8 clients, %ld wrong\n", bad);
    int u[2];
    char b[32] = "";
    printf("socketpair %d\n", socketpair(AF_UNIX, SOCK_STREAM, 0, u));
    const pid_t k = fork();
    if (!k) { close(u[0]); read(u[1], b, 4); b[0]++; write(u[1], b, 4); _exit(0); }
    close(u[1]); write(u[0], "abc", 4); read(u[0], b, 4); waitpid(k, 0, 0);
    printf("from a child %s, then the end %zd\n", b, read(u[0], b, 4));
    struct timeval tv = {0, 50000};
    setsockopt(l, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    errno = 0;
    const int d = socket(AF_INET, SOCK_DGRAM, 0);
    setsockopt(d, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    const ssize_t n = recv(d, b, 1, 0);
    printf("receive's limit %zd %d\n", n, errno == EAGAIN || errno == EINVAL);
    {
        const int m = socket(AF_INET, SOCK_STREAM, 0);
        void *sr = 0;
        listen(m, 4);
        pthread_create(&c[0], 0, stop, (void *)(long)m);
        errno = 0;
        const int f = accept(m, 0, 0), e = errno;
        pthread_join(c[0], &sr);
        printf("shutdown %ld ends accept %d %d\n", (long)sr, f, e == EINVAL);
        close(m);
    }
    close(l);
    const int q = socket(AF_INET, SOCK_STREAM, 0);
    errno = 0;
    printf("refused %d %d\n", connect(q, (struct sockaddr *)&at, sizeof at), errno == ECONNREFUSED);
    struct addrinfo h = {0}, *ai = 0;
    h.ai_family = AF_INET; h.ai_socktype = SOCK_STREAM;
    printf("localhost %d", getaddrinfo("localhost", "80", &h, &ai));
    printf(" %s\n", ai ? inet_ntoa(((struct sockaddr_in *)ai->ai_addr)->sin_addr) : "none");
    return 0;
}
