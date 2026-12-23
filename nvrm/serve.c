/* serve.c - see share.h. One process has the card, and each client an address space, channels and errors of its own in it.
   What a client asked for is the server's, too: so a client that is killed leaves nothing behind that the card still
   writes to; its channels end first, then its memory goes. Clients trust each other: all have the whole BAR1. */
#define _GNU_SOURCE
#include "share.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

typedef gsp_u32 u32;
typedef gsp_u64 u64;
enum { MOST = 128, BIG = 2 << 20 };
struct piece { struct gsp_buf b; void *map; size_t size; };  /* b.size 0: free */
struct room { u64 at, size; };
struct client {
    int s, ended;                /* its socket; when its process ends that can be read (-1: only the socket's end is seen) */
    u32 pid;
    int n;
    struct gsp_gpu *u;           /* 0: not yet, or not any more */
    struct share_page *page;
    struct piece *piece;
    struct room *room;
    int npiece, nroom, piece_room, room_room;
};
static struct server {
    const char *card, *fw;
    void (*say)(void *at, const char *line);
    struct gsp_bus b;
    struct gsp *g;               /* 0: the card is not started */
    struct gsp_gpu *first;
    unsigned errors;             /* those that were told already */
    struct client c[MOST];
    int nc;
} sv;

static int no(char *why, const char *t) { return snprintf(why, 256, "%.255s", t), -1; }
static void line(const char *a, const char *b)
{
    char t[600];
    snprintf(t, sizeof t, "%s%s", a, b);
    if (sv.say) sv.say(0, t);
}
static int up(char *why)
{
    char no[256];
    if (sv.g) return 0;
    if (gsp_vfio_open(&sv.b, sv.card, why)) return -1;
    sv.b.say = sv.b.note = sv.say, sv.errors = 0;
    if ((sv.g = gsp_start(&sv.b, sv.fw, why))) {
        if ((sv.first = gsp_open_first(sv.g))) return 0;
        snprintf(why, 256, "%.255s", gsp_why(sv.g)), gsp_stop(sv.g, no), sv.g = 0;
    }
    return gsp_vfio_close(&sv.b), -1;
}
static void tell(struct client *c, int what, const struct gsp_rc *r, const char *why)
{
    if (!c->page || c->page->stopped >= (u32)what) return;
    if (!c->page->stopped) {
        if (r) c->page->rc = *r;
        snprintf(c->page->why, sizeof c->page->why, "%.255s", why);
    }
    __sync_synchronize(), c->page->stopped = (u32)what;
}
/* what the CPU has of its buffers here */
static void unmap(struct client *c)
{
    for (int i = 0; i < c->npiece; i++) if (c->piece[i].map) munmap(c->piece[i].map, c->piece[i].size);
    free(c->piece), c->piece = 0, c->npiece = c->piece_room = 0;
}
static void down(const char *why);
static void broken(void) /* the firmware does not do as it is told */
{
    char why[256];
    snprintf(why, sizeof why, "%.255s", gsp_why(sv.g));
    line("the card is stopped: ", why), down(why);
}
static void errors(void)
{
    char why[256];
    const struct gsp_rc *r;
    if (sv.g && gsp_poll(sv.g)) { broken(); return; }
    for (; sv.g && sv.errors < gsp_errors(sv.g); sv.errors++) {
        if (!(r = gsp_error(sv.g, sv.errors))) continue;
        share_why(r, why);
        for (int i = 0; i < sv.nc; i++) if (sv.c[i].u && gsp_is_ours(sv.c[i].u, r)) tell(&sv.c[i], 1, r, why);
    }
}
static int release(struct client *c) /* all that it has of the card. 0, or -1: the card has to be stopped */
{
    struct gsp_mem *m = c->u ? gsp_gpu_mem(c->u) : 0;
    if (!m) return unmap(c), 0;
    int bad = gsp_halt(c->u);
    for (int i = 0; i < c->npiece && !bad; i++) if (c->piece[i].b.size) bad = gsp_mem_free(m, &c->piece[i].b);
    if (!bad) bad = gsp_shut(c->u);
    return bad ? -1 : (c->u = 0, unmap(c), 0);
}
/* The card's end, in order or not: for all clients that there are. The next one starts it again. */
static void down(const char *why)
{
    char no[256];
    int bad = 0;
    if (!sv.g) return;
    for (int i = 0; i < sv.nc; i++) if (sv.c[i].u) tell(&sv.c[i], 2, 0, why), bad = bad || release(&sv.c[i]);
    if (!bad) gsp_shut(sv.first);
    if (gsp_stop(sv.g, no)) line("the card's end: ", no);
    gsp_vfio_close(&sv.b);
    for (int i = 0; i < sv.nc; i++) sv.c[i].u = 0, sv.c[i].nroom = 0, unmap(&sv.c[i]); /* (now it can reach none of it any more) */
    sv.g = 0, sv.first = 0;
}
static void leave(int i)
{
    struct client *c = &sv.c[i];
    if (release(c)) broken();
    for (int k = 0; k < c->nroom; k++) sv.b.room_back(sv.b.at, c->room[k].at, c->room[k].size); /* (it has unmapped them; or it was killed) */
    free(c->room);
    if (c->page) munmap(c->page, 4096);
    close(c->s);
    if (c->ended >= 0) close(c->ended);
    *c = sv.c[--sv.nc];
}

static void *more(void *p, int n, int *room, size_t size) /* room for one more; 0: none */
{
    if (n < *room) return p;
    void *q = realloc(p, (size_t)(2 * n + 16) * size);
    if (q) *room = 2 * n + 16;
    return q;
}
static struct piece *new_piece(struct client *c)
{
    for (int i = 0; i < c->npiece; i++) if (!c->piece[i].b.size) return &c->piece[i];
    struct piece *p = more(c->piece, c->npiece, &c->piece_room, sizeof *p);
    if (!p) return 0;
    c->piece = p, p += c->npiece++;
    return memset(p, 0, sizeof *p), p;
}
/* Memory for both: a file without a name, which the client maps, too. As far from a multiple of 2 MB as the client has it:
   then the card can have large pages. The file; or -1 */
static int host(struct piece *p, u64 size, u64 va)
{
    int f = memfd_create("nvrm", MFD_CLOEXEC);
    char *q = MAP_FAILED, *t;
    if (f >= 0 && !ftruncate(f, (off_t)size)) q = mmap(0, (size_t)size + BIG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (q != MAP_FAILED) {
        t = q + (((size_t)va - (size_t)q) & (BIG - 1));
        if (t > q) munmap(q, (size_t)(t - q));
        if (t < q + BIG) munmap(t + size, (size_t)(q + BIG - t));
        if (mmap(t, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, f, 0) != MAP_FAILED) return p->map = t, p->size = (size_t)size, f;
        munmap(t, (size_t)size);
    }
    if (f >= 0) close(f);
    return -1;
}
static int hello(struct client *c, struct ask *q, struct answer *a, struct own_card *card, int *fd, char *why)
{
    if (q->a != SHARE_VERSION) return snprintf(why, 256, "the card's server speaks version %u, not %llu", SHARE_VERSION, q->a), -1;
    if (c->u || c->page) return no(why, "twice");
    if (up(why)) return -1;
    if (!sv.b.file) return no(why, "the card cannot be shared");
    u64 at;
    int bad = 0;
    fd[FILE_VRAM] = sv.b.file(sv.b.at, GSP_FILE_VRAM, &a->a), fd[FILE_DOOR] = sv.b.file(sv.b.at, GSP_FILE_DOOR, &a->b);
    fd[FILE_BOX] = sv.b.file(sv.b.at, GSP_FILE_BOX, &at);
    if (fd[FILE_VRAM] < 0 || fd[FILE_DOOR] < 0) return no(why, "the card cannot be shared");
    if ((fd[FILE_PAGE] = memfd_create("nvrm", MFD_CLOEXEC)) < 0 || ftruncate(fd[FILE_PAGE], 4096)) bad = 1;
    else if ((c->page = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd[FILE_PAGE], 0)) == MAP_FAILED) c->page = 0, bad = 1;
    if (bad) return no(why, strerror(errno));
    if (!(c->u = gsp_open_beside(sv.first, c->n))) return no(why, gsp_why(sv.g));
    own_card_of(sv.g, c->u, &sv.b, card);
    return 0;
}
static int alloc(struct client *c, struct ask *q, struct answer *a, int *fd, char *why)
{
    struct gsp_mem *m = gsp_gpu_mem(c->u);
    struct piece *p = new_piece(c);
    int f = -1, bad;
    if (!p) return no(why, "no memory");
    if (q->a == GSP_HOST) {
        if (!q->b || q->b > 1ull << 46) return no(why, "no such size");
        q->b = (q->b + 4095) & ~4095ull;
        if ((f = host(p, q->b, q->c)) < 0) return snprintf(why, 256, "%llu KB of the computer's memory: %s", q->b >> 10, strerror(errno)), -1;
        bad = gsp_mem_lend(m, p->map, q->b, q->c, &p->b);
    } else bad = q->a != GSP_VRAM && q->a != GSP_VRAM_SEEN ? gsp_say(sv.g, 0, "no such kind") : gsp_mem_alloc(m, q->b, (int)q->a, q->c, &p->b);
    if (bad) {
        no(why, gsp_why(sv.g));
        if (p->map) munmap(p->map, p->size), close(f);
        return memset(p, 0, sizeof *p), -1;
    }
    a->a = (u64)(p - c->piece), a->b = p->b.size, a->c = q->a == GSP_VRAM_SEEN ? p->b.seg[0].at : 0;
    if (f >= 0) fd[0] = f;
    return 0;
}
static int lend(struct client *c, struct ask *q, const struct gsp_seg *seg, struct answer *a, char *why)
{
    struct piece *p = new_piece(c);
    struct gsp_seg one = {q->c, q->a};
    int n = (int)(q->n / sizeof *seg);
    if (!p) return no(why, "no memory");
    if (gsp_mem_reached(gsp_gpu_mem(c->u), q->c ? &one : seg, q->c ? 1 : n, q->b, &p->b)) return memset(p, 0, sizeof *p), no(why, gsp_why(sv.g));
    if (p->b.size != q->a) return gsp_mem_free(gsp_gpu_mem(c->u), &p->b), no(why, "other pieces than it says");
    a->a = (u64)(p - c->piece);
    return 0;
}
/* 0: done; 1: done, and it is the last; -1: refused, and why */
static int answer(struct client *c, struct ask *q, const void *in, struct answer *a, void *out, int *fd, char *why)
{
    struct gsp_ring r;
    if (q->op == ASK_BYE) return release(c) ? broken(), 0 : 0;
    if (q->op == ASK_HELLO) return a->n = sizeof(struct own_card), hello(c, q, a, out, fd, why);
    if (!c->u) return no(why, c->page && c->page->stopped ? c->page->why : "it has nothing yet, or not any more");
    struct gsp_mem *m = gsp_gpu_mem(c->u);
    switch (q->op) {
    case ASK_ALLOC: return alloc(c, q, a, fd, why);
    case ASK_ROOM: {
        struct room *t = more(c->room, c->nroom, &c->room_room, sizeof *t);
        if (!t) return no(why, "no memory");
        c->room = t;
        if (!sv.b.room) return 0;
        if (!q->a || (q->a | q->b) % 4096 || !(a->a = sv.b.room(sv.b.at, q->b, q->a))) return no(why, "no addresses for the card");
        t[c->nroom].at = a->a, t[c->nroom++].size = q->a;
        return 0;
    }
    case ASK_ROOM_BACK:
        for (int i = 0; i < c->nroom; i++) if (c->room[i].at == q->a && c->room[i].size == q->b)
            return sv.b.room_back(sv.b.at, q->a, q->b), c->room[i] = c->room[--c->nroom], 0;
        return no(why, "it does not have that");
    case ASK_LEND: return lend(c, q, in, a, why);
    case ASK_FREE:
        if (q->a >= (u64)c->npiece || !c->piece[q->a].b.size) return no(why, "it does not have that");
        if (gsp_mem_free(m, &c->piece[q->a].b)) return no(why, gsp_why(sv.g));
        if (c->piece[q->a].map) munmap(c->piece[q->a].map, c->piece[q->a].size);
        return memset(&c->piece[q->a], 0, sizeof *c->piece), 0;
    case ASK_RING:
        if (gsp_ring(c->u, (int)q->a, &r)) return no(why, gsp_why(sv.g));
        a->a = (u64)((volatile char *)r.ring - (volatile char *)sv.b.vram), a->b = (u64)((volatile char *)r.put - (volatile char *)sv.b.vram);
        return a->c = r.token, a->d = r.id | (u64)r.engine << 32, 0;
    case ASK_RUN: return gsp_run(c->u) ? no(why, gsp_why(sv.g)) : 0;
    case ASK_LEFT: return gsp_mem_left(m, &a->b, &a->a), 0;
    case ASK_PSTATE: {
        u32 p = 0;
        if (gsp_gpu_control(c->u, GSP_GET_PSTATE, &p, sizeof p)) return no(why, "it does not say");
        return a->a = p, 0;
    }
    case ASK_HOLDERS: {
        struct own_holder *h = out;
        for (int i = 0; i < sv.nc; i++) if (sv.c[i].u) h[a->n / sizeof *h].pid = sv.c[i].pid, h[a->n / sizeof *h].bytes = gsp_mem_held(gsp_gpu_mem(sv.c[i].u)), a->n += sizeof *h;
        return 0;
    }
    }
    return no(why, "no such question");
}
static int served(struct client *c) /* one question. -1: that is the end of it */
{
    static union { struct own_card card; struct own_holder h[MOST]; char why[256]; } out;
    struct ask q;
    struct answer a = {0};
    int fd[FILES] = {-1, -1, -1, -1}, n = 0, own;
    void *in = 0;
    if (share_recv(c->s, &q, sizeof q, 0, 0)) return -1;
    if (q.n && (q.n > 1u << 30 || !(in = malloc(q.n)) || share_recv(c->s, in, q.n, 0, 0))) return free(in), -1;
    memset(&out, 0, sizeof out);
    if (answer(c, &q, in, &a, &out, fd, out.why)) {
        memset(&a, 0, sizeof a), a.bad = 1, a.n = sizeof out.why;
        if (q.op != ASK_HELLO) for (int i = 0; i < FILES; i++) fd[i] = -1;
    }
    free(in);
    own = fd[0]; /* (the others stay open here) */
    if (!a.bad) while (n < FILES && fd[n] >= 0) n++;
    int bad = share_send(c->s, &a, sizeof a, &out, a.n, fd, n);
    if (own >= 0) close(own);
    errors(); /* (while that was done, the firmware may have said something; or it does not answer any more) */
    return bad;
}
static void came(int l)
{
    struct timeval t = {10, 0}; /* (whoever does not go on with a question must not keep the others waiting) */
    struct ucred who = {0};
    socklen_t n = sizeof who;
    int s = accept(l, 0, 0), used[MOST + 1] = {0}, i;
    if (s < 0) return;
    fcntl(s, F_SETFD, FD_CLOEXEC);
    if (sv.nc == MOST) { close(s); return; }
    struct client *c = &sv.c[sv.nc];
    memset(c, 0, sizeof *c), c->s = s;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t), setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
    getsockopt(s, SOL_SOCKET, SO_PEERCRED, &who, &n), c->pid = (u32)who.pid;
    c->ended = who.pid > 0 ? (int)syscall(434 /* pidfd_open */, who.pid, 0) : -1;
    for (i = 0; i < sv.nc; i++) used[sv.c[i].n] = 1;
    while (used[c->n]) c->n++;
    sv.nc++;
}
static int listener(const char *path, char *why)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    char dir[sizeof a.sun_path];
    snprintf(dir, sizeof dir, "%s", path), *strrchr(dir, '/') = 0;
    if ((size_t)snprintf(a.sun_path, sizeof a.sun_path, "%s.new", path) >= sizeof a.sun_path) return no(why, "NVRM_SERVE: too long a name");
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    mkdir(dir, 0755), unlink(a.sun_path); /* (we have the card: so nobody listens there any more) */
    mode_t was = umask(0177);        /* only the same user, or root */
    int bad = s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 64)
        || rename(a.sun_path, path); /* (who finds it there finds somebody who listens) */
    umask(was);
    if (!bad) return s;
    snprintf(why, 256, "%.150s: %s", path, strerror(errno));
    if (s >= 0) close(s);
    return -1;
}
int serve(const char *card, const char *fw, const volatile int *end, void (*say)(void *at, const char *line), char *why)
{
    char path[sizeof ((struct sockaddr_un *)0)->sun_path], name[16];
    int l, bad = 0;
    memset(&sv, 0, sizeof sv), sv.fw = fw, sv.say = say;
    if (gsp_vfio_name(card, name)) return no(why, "there is no such card that vfio has");
    if (share_path(name, path, sizeof path)) return no(why, "NVRM_SERVE is no directory for a socket");
    sv.card = name;
    if (up(why)) return -1;
    if ((l = listener(path, why)) < 0) return down(why), -1;
    line("the card is there for all: ", path);
    while (!*end && !bad) {
        struct pollfd p[1 + 2 * MOST];
        int n = sv.nc, quiet = !n;
        p[0] = (struct pollfd){l, POLLIN, 0};
        for (int i = 0; i < n; i++) p[1 + 2 * i] = (struct pollfd){sv.c[i].s, POLLIN, 0}, p[2 + 2 * i] = (struct pollfd){sv.c[i].ended, POLLIN, 0};
        /* the firmware's messages come without an interrupt: we look, if there is anybody whom they could concern */
        unsigned us = quiet ? 1000000 : 2000;
        if (sv.g && sv.b.tick) us = sv.b.tick(sv.b.at);
        int k = poll(p, (nfds_t)(1 + 2 * n), (int)(us / 1000));
        if (k < 0 && errno != EINTR) bad = no(why, strerror(errno));
        errors();
        if (k <= 0) continue;
        for (int i = n - 1; i >= 0; i--) /* (backwards: the last one takes the place of one that leaves) */
            if (p[2 + 2 * i].revents || (p[1 + 2 * i].revents && served(&sv.c[i]))) leave(i);
        if (p[0].revents) came(l);
    }
    unlink(path), close(l);
    down("the card's server was ended");
    while (sv.nc) leave(sv.nc - 1);
    return bad;
}
