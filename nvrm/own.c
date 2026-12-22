/* own.c - see own.h. */
#define _GNU_SOURCE
#include "own.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef gsp_u64 u64;
struct own_mem { struct gsp_buf b; struct own_mem *next, **from; void *map; size_t size; };
struct own {
    struct gsp_bus bus;
    struct gsp *g;
    struct gsp_gpu *u;
    struct own_mem *mem;
    struct own *next;
    int lock;
    int over; /* it was stopped */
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

int own_count(void) { return gsp_vfio_count(); }
int own_wanted(void)
{
    const char *e = getenv("NVRM_GSP");
    return e && *e ? atoi(e) != 0 : access("/dev/nvidiactl", F_OK) && own_count() > 0;
}

/* The channels and the firmware end, and the card no longer reaches memory. */
static int stop(struct own *o, char *why)
{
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
    char addr[16], no[256];
    struct own *o = calloc(1, sizeof *o);
    if (!o) return snprintf(why, 256, "no memory"), (struct own *)0;
    snprintf(addr, sizeof addr, "#%d", n);
    if (gsp_vfio_open(&o->bus, addr, why)) return free(o), (struct own *)0;
    if (v && atoi(v)) o->bus.say = tell;
    if (!(o->g = gsp_start(&o->bus, fw && *fw ? fw : "/lib/firmware/nvidia", why))) return gsp_vfio_close(&o->bus), free(o), (struct own *)0;
    if (!(o->u = gsp_open_bare(o->g))) {
        said(o, why), gsp_stop(o->g, no), gsp_vfio_close(&o->bus), free(o);
        return 0;
    }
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
    for (struct own *o = all; o; o = o->next) gsp_vfio_forget(&o->bus);
    all = 0;
}

void own_card(struct own *o, struct own_card *c)
{
    const struct gsp_static *s = gsp_info(o->g);
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%.63s", s->name), memcpy(c->uuid, s->gid, 16);
    snprintf(c->chip, sizeof c->chip, "%s", gsp_chip(o->g)), snprintf(c->version, sizeof c->version, "%s", gsp_version(o->g));
    c->shape = *gsp_gpu_shape(o->u), c->bus_width = s->bus_width, c->l2 = s->l2_size;
    c->domain = o->bus.domain, c->bus = o->bus.bus, c->dev = o->bus.dev, c->seen = o->bus.vram_size;
}
void own_left(struct own *o, u64 *total, u64 *left)
{
    lock(&o->lock);
    *total = *left = 0;
    if (!o->over) gsp_mem_left(gsp_gpu_mem(o->u), left, total);
    unlock(&o->lock);
}
int own_pstate(struct own *o)
{
    char why[256];
    gsp_u32 p = 0;
    if (enter(o, why)) return -1;
    if (leave(o, gsp_gpu_control(o->u, GSP_GET_PSTATE, &p, sizeof p) != 0)) return -1;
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
    if (gsp_mem_lend(gsp_gpu_mem(o->u), p, size, (size_t)p, &m->b)) return said(o, why), leave(o, 0), free(m), (struct own_mem *)0;
    return keep(o, m), leave(o, 0), m;
}
int own_free(struct own *o, struct own_mem *m, char *why)
{
    if (enter(o, why)) return -1;
    if (gsp_mem_free(gsp_gpu_mem(o->u), &m->b)) return leave(o, said(o, why));
    return drop(m), leave(o, 0);
}

int own_ring(struct own *o, int what, struct gsp_ring *r, char *why) { return enter(o, why) ? -1 : leave(o, gsp_ring(o->u, what, r) ? said(o, why) : 0); }
int own_run(struct own *o, char *why) { return enter(o, why) ? -1 : leave(o, gsp_run(o->u) ? said(o, why) : 0); }
void own_bell(struct own *o, gsp_u32 token) { o->bus.wr(o->bus.at, GSP_DOORBELL, token); }
int own_stopped(struct own *o, struct gsp_rc *r, char *why)
{
    const struct gsp_rc *c;
    int is = 0;
    if (!try_lock(&o->lock)) return 0; /* (somebody talks to the firmware, and hears it: next time) */
    memset(r, 0, sizeof *r);
    if (o->over) is = 1, snprintf(why, 256, "the card was stopped");
    else if (gsp_poll(o->g)) is = 1, said(o, why);
    if ((c = !o->over ? gsp_stopped(o->g) : 0)) {
        u64 at = (u64)c->at_hi << 32 | c->at_lo;
        is = 1, *r = *c;
        if (c->type == 31) snprintf(why, 256, "error 31, nothing is mapped at 0x%llx (fault %u)", at, c->fault);
        else snprintf(why, 256, "error %u", c->type);
    }
    return leave(o, is);
}
