/* share.c - see share.h: the way that messages go, for both sides. */
#define _GNU_SOURCE
#include "share.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

int share_path(const char *card, char *path, size_t size)
{
    const char *e = getenv("NVRM_SERVE");
    if (e && !strcmp(e, "0")) return -1;
    int n = snprintf(path, size, "%s/%s", e && *e ? e : "/run/nvrm", card);
    return n < 0 || (size_t)n >= size ? -1 : 0;
}
int share_send(int s, const void *head, size_t n, const void *more, size_t nmore, const int *fd, int nfd)
{
    union { struct cmsghdr h; char room[CMSG_SPACE(FILES * sizeof(int))]; } c;
    struct iovec v[2] = {{(void *)head, n}, {(void *)more, nmore}};
    struct msghdr m;
    memset(&c, 0, sizeof c), memset(&m, 0, sizeof m);
    if (nfd) {
        m.msg_control = &c, m.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
        struct cmsghdr *h = CMSG_FIRSTHDR(&m);
        h->cmsg_level = SOL_SOCKET, h->cmsg_type = SCM_RIGHTS, h->cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
        memcpy(CMSG_DATA(h), fd, (size_t)nfd * sizeof(int));
    }
    while (v[0].iov_len + v[1].iov_len) {
        m.msg_iov = v[0].iov_len ? v : v + 1, m.msg_iovlen = v[0].iov_len && v[1].iov_len ? 2 : 1;
        ssize_t k = sendmsg(s, &m, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        m.msg_control = 0, m.msg_controllen = 0; /* (they went with the first byte) */
        for (int i = 0; i < 2; i++) {
            size_t t = (size_t)k < v[i].iov_len ? (size_t)k : v[i].iov_len;
            v[i].iov_base = (char *)v[i].iov_base + t, v[i].iov_len -= t, k -= (ssize_t)t;
        }
    }
    return 0;
}
int share_recv(int s, void *p, size_t n, int *fd, int nfd)
{
    union { struct cmsghdr h; char room[CMSG_SPACE(FILES * sizeof(int))]; } c;
    int have = 0;
    for (int i = 0; i < nfd; i++) fd[i] = -1;
    while (n) {
        struct iovec v = {p, n};
        struct msghdr m;
        memset(&m, 0, sizeof m), m.msg_iov = &v, m.msg_iovlen = 1;
        if (nfd) m.msg_control = &c, m.msg_controllen = sizeof c;
        ssize_t k = recvmsg(s, &m, MSG_CMSG_CLOEXEC);
        if (k < 0 && errno == EINTR) continue;
        for (struct cmsghdr *h = k > 0 && nfd ? CMSG_FIRSTHDR(&m) : 0; h; h = CMSG_NXTHDR(&m, h)) {
            if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
            for (size_t i = 0; i < (h->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
                int f;
                memcpy(&f, CMSG_DATA(h) + i * sizeof f, sizeof f);
                if (have < nfd) fd[have++] = f;
                else close(f);
            }
        }
        if (k <= 0) {
            while (have) close(fd[--have]), fd[have] = -1;
            return -1;
        }
        p = (char *)p + k, n -= (size_t)k;
    }
    return 0;
}
void share_why(const struct gsp_rc *c, char *why)
{
    gsp_u64 at = (gsp_u64)c->at_hi << 32 | c->at_lo;
    if (c->type == 31) snprintf(why, 256, "error 31, nothing is mapped at 0x%llx (fault %u)", at, c->fault);
    else snprintf(why, 256, "error %u", c->type);
}
