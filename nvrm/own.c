/* own.c - see own.h. */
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
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef gsp_u64 u64;
typedef gsp_u32 u32;
struct own_mem { struct gsp_buf b; struct own_mem *next, **from; void *map; size_t size; u64 which, iova; void *lent; /* (the last three: a server's) */ };
struct own {
    struct gsp_bus bus;
    struct gsp *g;
    struct gsp_gpu *u;
    struct own_mem *mem;
    struct own *next;
    int lock;
    int over; /* it was stopped */
    /* through a server (share.h): */
    int s, file[FILES];
    struct share_page *page;
    volatile u32 *door;
    u64 vram_at;
    struct own_card card;
};
static struct own *all; /* this process's; under the lock of the list */
static int all_lock;
static pid_t whose;

/* (not pthread's: its header wants <sched.h>, and sassy, which nvrmtool is built with, has a file of that name) */
static int try_lock(int *l) { return !__sync_lock_test_and_set(l, 1); }
static void lock(int *l) { while (!try_lock(l)) usleep(20); }
static void unlock(int *l) { __sync_lock_release(l); }
static int said(struct own *o, char *why) { return snprintf(why, 256, "%.255s", gsp_why(o->g)), -1; }
static int enter(struct own *o, char *why)
{
    lock(&o->lock);
    if (!o->over) return 0;
    unlock(&o->lock);
    return snprintf(why, 256, "the card was stopped"), -1;
}
static int leave(struct own *o, int r) { return unlock(&o->lock), r; }

/* ---- through a server ---- */
/* A question (and n bytes more) and its answer; out: at most `room` bytes of what comes with it. 0; or -1 and why */
static int ask(struct own *o, u32 op, u64 a, u64 b, u64 c, const void *in, u32 n, struct answer *r, void *out, u32 room, int *fd, int nfd, char *why)
{
    struct ask q = {op, n, a, b, c};
    char t[256] = "";
    if (share_send(o->s, &q, sizeof q, in, n, 0, 0) || share_recv(o->s, r, sizeof *r, fd, nfd)
        || (r->bad ? r->n != sizeof t || share_recv(o->s, t, sizeof t, 0, 0) : r->n > room || share_recv(o->s, out, r->n, 0, 0))) {
        shutdown(o->s, SHUT_RDWR); /* (an answer that comes late would be taken for another's) */
        return snprintf(why, 256, "the card's server does not answer: it has ended?"), -1;
    }
    return r->bad ? snprintf(why, 256, "%.255s", t), -1 : 0;
}
#define ASK(o, op, a, b, c, r, why) ask(o, op, a, b, c, 0, 0, r, 0, 0, 0, 0, why)
static void part(struct own *o) /* the files and what is mapped of them */
{
    for (int i = 0; i < FILES; i++) if (o->file[i] >= 0) close(o->file[i]);
    if (o->s >= 0) close(o->s);
    o->s = -1;
}
static void *view(int f, u64 at, size_t n)
{
    void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_SHARED, f, (off_t)at);
    if (p == MAP_FAILED) return 0;
    madvise(p, n, MADV_DONTFORK);
    return p;
}
static int join(struct own *o, const char *name, char *why) /* 0: it is a server's; 1: there is none; -1 and why */
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    struct timeval t = {60, 0}; /* (the card may have to be started) */
    struct answer r;
    if (share_path(name, a.sun_path, sizeof a.sun_path) || access(a.sun_path, F_OK)) return 1;
    if ((o->s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 || connect(o->s, (struct sockaddr *)&a, sizeof a)) {
        int e = errno;
        part(o);
        return e == ECONNREFUSED || e == ENOENT ? 1 : (snprintf(why, 256, "the card's server at %.150s: %s", a.sun_path, strerror(e)), -1);
    }
    setsockopt(o->s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    int bad = ask(o, ASK_HELLO, SHARE_VERSION, 0, 0, 0, 0, &r, &o->card, sizeof o->card, o->file, FILES, why);
    if (!bad && (r.n != sizeof o->card || o->file[FILE_DOOR] < 0)) bad = -1, snprintf(why, 256, "the card's server says something else");
    if (!bad && (!(o->page = view(o->file[FILE_PAGE], 0, 4096)) || !(o->door = view(o->file[FILE_DOOR], r.b, 4096)))) bad = -1, snprintf(why, 256, "the doorbell: %s", strerror(errno));
    o->vram_at = r.a;
    if (!bad) return 0;
    if (o->page) munmap(o->page, 4096);
    return part(o), -1;
}
static int get(struct own *o, struct own_mem *m, int kind, u64 size, u64 va, char *why) /* own_alloc */
{
    struct answer r;
    void *at = (void *)(size_t)va;
    char no[256];
    int f = -1, e = 0;
    if (ask(o, ASK_ALLOC, (u64)kind, size, va, 0, 0, &r, 0, 0, &f, 1, why)) return -1;
    m->which = r.a;
    if (kind == GSP_VRAM) return 0;
    void *p = mmap(at, (size_t)r.b, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, kind == GSP_HOST ? f : o->file[FILE_VRAM], (off_t)(kind == GSP_HOST ? 0 : o->vram_at + r.c));
    if (p == MAP_FAILED) e = errno;
    if (f >= 0) close(f);
    if (p == at) return madvise(p, (size_t)r.b, MADV_DONTFORK), m->map = p, m->size = (size_t)r.b, 0;
    if (p != MAP_FAILED) munmap(p, (size_t)r.b);
    ASK(o, ASK_FREE, m->which, 0, 0, &r, no);
    return snprintf(why, 256, "memory at 0x%llx: %s", va, e ? strerror(e) : "something is there"), -1;
}
static void unlend(struct own *o, struct own_mem *m) /* the card does not use it any more */
{
    if (!m->lent) return;
    if (m->iova) gsp_vfio_unmap(o->file[FILE_BOX], m->lent, m->size, m->iova);
    else gsp_vfio_nowhere(m->lent, m->size);
}
static int offer(struct own *o, struct own_mem *m, void *p, u64 size, char *why) /* own_lend */
{
    struct answer r;
    char no[256];
    int bad;
    if (!size || (size | (size_t)p) % 4096) return snprintf(why, 256, "no whole pages"), -1;
    do { /* (1: there is something of a client's that was killed: another place, then; that one stays taken) */
        if (ASK(o, ASK_ROOM, size, (size_t)p, 0, &r, why)) return -1;
        bad = r.a ? gsp_vfio_map(o->file[FILE_BOX], p, size, r.a, why) : 0;
    } while (bad > 0);
    m->iova = r.a, m->size = (size_t)size;
    if (m->iova) {
        if (!bad) m->lent = p, bad = ASK(o, ASK_LEND, size, (size_t)p, m->iova, &r, why);
    } else {
        size_t n = (size_t)(size / 4096), k = 0;
        u64 *page = malloc(n * sizeof *page);
        struct gsp_seg *g = malloc(n * sizeof *g);
        bad = !page || !g ? snprintf(why, 256, "no memory"), -1 : gsp_vfio_where(p, size, page, why);
        if (!bad) {
            m->lent = p;
            for (size_t i = 0; i < n; i++)
                if (k && g[k - 1].at + g[k - 1].size == page[i]) g[k - 1].size += 4096;
                else g[k++] = (struct gsp_seg){page[i], 4096};
            bad = ask(o, ASK_LEND, size, (size_t)p, 0, g, (u32)(k * sizeof *g), &r, 0, 0, 0, 0, why);
        }
        free(page), free(g);
    }
    if (!bad) return m->which = r.a, 0;
    unlend(o, m);
    if (m->iova) ASK(o, ASK_ROOM_BACK, m->iova, size, 0, &r, no);
    return -1;
}
static int put_back(struct own *o, struct own_mem *m, char *why) /* own_free */
{
    struct answer r;
    char no[256];
    if (ASK(o, ASK_FREE, m->which, 0, 0, &r, why)) return -1;
    unlend(o, m);
    if (m->iova) ASK(o, ASK_ROOM_BACK, m->iova, m->size, 0, &r, no);
    return 0;
}
static int bye(struct own *o, char *why)
{
    struct answer r;
    o->over = 1;
    return ASK(o, ASK_BYE, 0, 0, 0, &r, why);
}
static int ring(struct own *o, int what, struct gsp_ring *g, char *why) /* own_ring; what is mapped for it stays until the program's end */
{
    struct answer r;
    if (ASK(o, ASK_RING, (u64)what, 0, 0, &r, why)) return -1;
    u64 at = r.a & ~4095ull, end = (r.a + GSP_RING * 8 + 4095) & ~4095ull;
    char *p = view(o->file[FILE_VRAM], o->vram_at + at, (size_t)(end - at)), *q = view(o->file[FILE_VRAM], o->vram_at + (r.b & ~4095ull), 4096);
    if (!p || !q) return snprintf(why, 256, "a ring: %s", strerror(errno)), -1;
    g->ring = (volatile u64 *)(p + (r.a - at)), g->put = (volatile u32 *)(q + (r.b & 4095)), g->token = (u32)r.c, g->id = (u32)r.d, g->engine = (u32)(r.d >> 32);
    return 0;
}
int own_shared(struct own *o) { return o->s >= 0; }
int own_holders(struct own *o, struct own_holder *h, int most)
{
    struct answer r;
    char why[256];
    if (enter(o, why)) return 0;
    if (o->s >= 0) return leave(o, ask(o, ASK_HOLDERS, 0, 0, 0, 0, 0, &r, h, (u32)most * (u32)sizeof *h, 0, 0, why) ? 0 : (int)(r.n / sizeof *h));
    if (most > 0) h->pid = (u32)getpid(), h->bytes = gsp_mem_held(gsp_gpu_mem(o->u));
    return leave(o, most > 0);
}

int own_count(void) { return gsp_vfio_count(); }
int own_wanted(void)
{
    const char *e = getenv("NVRM_GSP");
    return e && *e ? atoi(e) != 0 : access("/dev/nvidiactl", F_OK) && own_count() > 0;
}

/* The channels and the firmware end, and the card no longer reaches memory. */
static int stop(struct own *o, char *why)
{
    if (o->s >= 0) return bye(o, why);
    o->over = 1;
    if (o->u) gsp_halt(o->u); /* (if it cannot, the firmware's end does it, or the card's reset) */
    return gsp_stop(o->g, why);
}
/* A program that ends without own_close: the card must not go on with memory that is somebody else's then. What other
   threads look at stays where it is. */
static void at_exit(void)
{
    char why[256];
    if (whose != getpid()) return;
    lock(&all_lock);
    for (struct own *o = all; o; o = o->next) {
        lock(&o->lock);
        if (!o->over && stop(o, why)) fprintf(stderr, "nvrm: the card's end: %s\n", why);
        unlock(&o->lock);
    }
    unlock(&all_lock);
}
static void tell(void *at, const char *line) { (void)at, fprintf(stderr, "nvrm: the card: %s\n", line); }

struct own *own_open(int n, char *why)
{
    static int registered;
    const char *fw = getenv("NVRM_FW"), *v = getenv("NVRM_VERBOSE");
    char addr[16], no[256], name[16];
    int alone = 1;
    struct own *o = calloc(1, sizeof *o);
    if (!o) return snprintf(why, 256, "no memory"), (struct own *)0;
    snprintf(addr, sizeof addr, "#%d", n), o->s = -1;
    for (int i = 0; i < FILES; i++) o->file[i] = -1;
    if (!gsp_vfio_name(addr, name) && (alone = join(o, name, why)) < 0) return free(o), (struct own *)0;
    if (!alone) goto have;
    if (gsp_vfio_open(&o->bus, addr, why)) return free(o), (struct own *)0;
    if (v && atoi(v)) o->bus.say = o->bus.note = tell;
    if (!(o->g = gsp_start(&o->bus, fw && *fw ? fw : "/lib/firmware/nvidia", why))) return gsp_vfio_close(&o->bus), free(o), (struct own *)0;
    if (!(o->u = gsp_open_bare(o->g))) {
        said(o, why), gsp_stop(o->g, no), gsp_vfio_close(&o->bus), free(o);
        return 0;
    }
    own_card_of(o->g, o->u, &o->bus, &o->card);
have:
    lock(&all_lock);
    o->next = all, all = o, whose = getpid();
    if (!registered) registered = 1, atexit(at_exit);
    unlock(&all_lock);
    return o;
}
static void drop(struct own_mem *m) /* what the CPU has of it */
{
    if (m->map) munmap(m->map, m->size);
    if ((*m->from = m->next)) m->next->from = m->from;
    free(m);
}
void own_close(struct own *o)
{
    char why[256];
    struct own **p = &all;
    lock(&all_lock);
    while (*p && *p != o) p = &(*p)->next;
    if (*p) *p = o->next;
    unlock(&all_lock);
    lock(&o->lock);
    if (o->s >= 0) {
        if (bye(o, why)) fprintf(stderr, "nvrm: %s\n", why);
        while (o->mem) unlend(o, o->mem), drop(o->mem);
        munmap(o->page, 4096), munmap((void *)o->door, 4096);
        part(o), unlock(&o->lock), free(o);
        return;
    }
    /* nothing runs any more; then the memory; then the rest of it */
    int bad = gsp_halt(o->u);
    while (o->mem && !bad) if (!(bad = gsp_mem_free(gsp_gpu_mem(o->u), &o->mem->b))) drop(o->mem);
    if (!bad) bad = gsp_shut(o->u);
    if (bad) fprintf(stderr, "nvrm: the card's end: %s\n", gsp_why(o->g));
    if (gsp_stop(o->g, why)) fprintf(stderr, "nvrm: the card's end: %s\n", why);
    gsp_vfio_close(&o->bus);
    while (o->mem) drop(o->mem); /* (firmware that did not answer: now it can reach none of it any more) */
    unlock(&o->lock), free(o);
}
void own_forget(void)
{
    /* (another thread of the parent's may have had a lock: that is nobody's here) */
    all_lock = 0;
    for (struct own *o = all; o; o = o->next) if (o->s >= 0) part(o); else gsp_vfio_forget(&o->bus);
    all = 0;
}

void own_card(struct own *o, struct own_card *c) { *c = o->card; }
void own_card_of(struct gsp *g, struct gsp_gpu *u, const struct gsp_bus *b, struct own_card *c)
{
    const struct gsp_static *s = gsp_info(g);
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%.63s", s->name), memcpy(c->uuid, s->gid, 16);
    snprintf(c->chip, sizeof c->chip, "%s", gsp_chip(g)), snprintf(c->version, sizeof c->version, "%s", gsp_version(g));
    c->shape = *gsp_gpu_shape(u), c->bus_width = s->bus_width, c->l2 = s->l2_size;
    c->domain = b->domain, c->bus = b->bus, c->dev = b->dev, c->seen = b->vram_size;
}
void own_left(struct own *o, u64 *total, u64 *left)
{
    struct answer r;
    char why[256];
    lock(&o->lock);
    *total = *left = 0;
    if (o->over) {}
    else if (o->s >= 0) { if (!ASK(o, ASK_LEFT, 0, 0, 0, &r, why)) *total = r.a, *left = r.b; }
    else gsp_mem_left(gsp_gpu_mem(o->u), left, total);
    unlock(&o->lock);
}
int own_pstate(struct own *o)
{
    char why[256];
    gsp_u32 p = 0;
    if (enter(o, why)) return -1;
    struct answer r = {0};
    if (leave(o, (o->s >= 0 ? ASK(o, ASK_PSTATE, 0, 0, 0, &r, why) : gsp_gpu_control(o->u, GSP_GET_PSTATE, &p, sizeof p)) != 0)) return -1;
    if (o->s >= 0) p = (gsp_u32)r.a;
    for (int i = 0; i < 16; i++) if (p == 1u << i) return i;
    return -1;
}

static struct own_mem *keep(struct own *o, struct own_mem *m)
{
    if ((m->next = o->mem)) m->next->from = &m->next;
    m->from = &o->mem, o->mem = m;
    return m;
}
struct own_mem *own_alloc(struct own *o, int kind, u64 size, u64 va, char *why)
{
    struct own_mem *m = calloc(1, sizeof *m);
    void *at = (void *)(size_t)va, *p = 0;
    int bad;
    if (!m) return snprintf(why, 256, "no memory"), (struct own_mem *)0;
    if (enter(o, why)) return free(m), (struct own_mem *)0;
    if (o->s >= 0) {
        if (get(o, m, kind, size, va, why)) return leave(o, 0), free(m), (struct own_mem *)0;
        return keep(o, m), leave(o, 0), m;
    }
    struct gsp_mem *g = gsp_gpu_mem(o->u);
    if (kind == GSP_HOST) {
        size = (size + 4095) & ~4095ull;
        p = mmap(at, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != at) {
            snprintf(why, 256, "the computer's memory at 0x%llx: %s", va, p == MAP_FAILED ? strerror(errno) : "something is there");
            if (p != MAP_FAILED) munmap(p, (size_t)size);
            return leave(o, 0), free(m), (struct own_mem *)0;
        }
        madvise(p, (size_t)size, MADV_DONTFORK); /* (a child's write would give the parent another page than the card's) */
        if ((bad = gsp_mem_lend(g, p, size, va, &m->b))) said(o, why), munmap(p, (size_t)size);
    } else if (!(bad = gsp_mem_alloc(g, size, kind, va, &m->b)) && kind == GSP_VRAM_SEEN) {
        size = m->b.size, p = at;
        if ((bad = gsp_mem_look(g, &m->b, at))) said(o, why), gsp_mem_free(g, &m->b);
    } else if (bad) said(o, why);
    if (bad) return leave(o, 0), free(m), (struct own_mem *)0;
    m->map = p, m->size = (size_t)size, keep(o, m);
    return leave(o, 0), m;
}
struct own_mem *own_lend(struct own *o, void *p, u64 size, char *why)
{
    struct own_mem *m = calloc(1, sizeof *m);
    if (!m) return snprintf(why, 256, "no memory"), (struct own_mem *)0;
    if (enter(o, why)) return free(m), (struct own_mem *)0;
    if (o->s >= 0 ? offer(o, m, p, size, why) : gsp_mem_lend(gsp_gpu_mem(o->u), p, size, (size_t)p, &m->b) ? said(o, why) : 0) return leave(o, 0), free(m), (struct own_mem *)0;
    return keep(o, m), leave(o, 0), m;
}
int own_free(struct own *o, struct own_mem *m, char *why)
{
    if (enter(o, why)) return -1;
    if (o->s >= 0 ? put_back(o, m, why) : gsp_mem_free(gsp_gpu_mem(o->u), &m->b) ? said(o, why) : 0) return leave(o, -1);
    return drop(m), leave(o, 0);
}

int own_ring(struct own *o, int what, struct gsp_ring *r, char *why) { return enter(o, why) ? -1 : leave(o, o->s >= 0 ? ring(o, what, r, why) : gsp_ring(o->u, what, r) ? said(o, why) : 0); }
int own_run(struct own *o, char *why)
{
    struct answer r;
    return enter(o, why) ? -1 : leave(o, o->s >= 0 ? ASK(o, ASK_RUN, 0, 0, 0, &r, why) : gsp_run(o->u) ? said(o, why) : 0);
}
void own_bell(struct own *o, gsp_u32 token) { if (o->s >= 0) o->door[GSP_DOORBELL % 4096 / 4] = token; else o->bus.wr(o->bus.at, GSP_DOORBELL, token); }
int own_stopped(struct own *o, struct gsp_rc *r, char *why)
{
    const struct gsp_rc *c;
    int is = 0;
    if (o->s >= 0) { /* (without its lock: somebody may wait for an answer) */
        struct pollfd p = {o->s, 0, 0};
        memset(r, 0, sizeof *r);
        if (o->page->stopped) return __sync_synchronize(), *r = o->page->rc, snprintf(why, 256, "%.255s", o->page->why), 1;
        if (o->over || poll(&p, 1, 0) <= 0 || !(p.revents & (POLLHUP | POLLERR))) return 0;
        return snprintf(why, 256, "the card's server has ended"), 1;
    }
    if (!try_lock(&o->lock)) return 0; /* (somebody talks to the firmware, and hears it: next time) */
    memset(r, 0, sizeof *r);
    if (o->over) is = 1, snprintf(why, 256, "the card was stopped");
    else if (gsp_poll(o->g)) is = 1, said(o, why);
    if ((c = !o->over ? gsp_stopped(o->g) : 0)) {
        is = 1, *r = *c;
        share_why(c, why);
    }
    return leave(o, is);
}
