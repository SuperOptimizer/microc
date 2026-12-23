/* gsp_chan.c - see gsp.h: channels, the queues that a card's engines take their work from: one for kernels and one for
   copies.

   A channel is a ring of entries, each the address and length of some commands; the number of the next free entry, in a
   piece of the card's memory called USERD; and a register, the doorbell, that says which channel to look at. The firmware
   makes the channel, but no memory for it: where the ring, USERD, the channel's own state (its instance block) and the
   buffers for the graphics engine's state are to be is for us to say.

   The graphics engine (it computes, too) needs an image of its state as it is to be at first, the "golden image". The
   firmware makes it when the first channel gets an object of the compute class; NVIDIA's driver has a channel for only
   that, which it frees again, and so have we. Some of the buffers told then are for all channels, and stay. */
#include "gsp.h"
#include <stdlib.h>
#include <string.h>

typedef gsp_u8 u8;
typedef gsp_u32 u32;
typedef gsp_u64 u64;
enum {
    FIRST = 0xc1e00004, CLIENT = 0xc1e00005,             /* the client for the golden image; ours, and from there on those of gsp_open_beside */
    DEVICE = 0xcf000001, SUBDEVICE, SPACE, CHANNEL, COMPUTE, COPY, GROUP, SHARE, /* objects, the same numbers in both */
    MADE = 0xcf000100,                                   /* and of the n-th channel, 8 * n on: itself, its engine, its context */
    CHANNELS = 32,
    PG = 4096, ENTRIES = GSP_RING, COMMANDS = 65536 / 4,     /* of a ring; words of commands for them */
    SLOTS = 64, SLOT = 8192, BANK = 0x380,               /* launches in flight, bytes for each; where parameters start in bank 0 */
    TO_COMPUTE = 1, TO_COPY = 4,                         /* subchannels */
    FRAME = 0x400                                        /* bytes of local memory a thread; of them 0x240 are not the program's */
};
#define SHARED_WINDOW 0x729400000000ull
#define LOCAL_WINDOW 0x729300000000ull
#define FENCE() __sync_synchronize()

/* where each buffer of the graphics engine's state is in the firmware's list of their sizes, and what the golden image's
   channel is told of it: an address, a place (then the firmware writes to it first), or both. As tinygrad does; NVIDIA
   leaves the first four of the common ones to the engine, too */
enum { VA = 1, AT = 2, OWN = 4 /* each channel has its own */ };
static const struct { int id, size, how; } state[] = {
    {CTX_MAIN, 0, VA | AT | OWN}, {CTX_PATCH, 16, VA | AT | OWN}, {CTX_BUNDLE, 17, VA}, {CTX_POOL, 18, VA}, {CTX_ATTRIBUTE, 19, VA},
    {CTX_RTV, 20, VA}, {CTX_FECS, 23, VA | AT}, {CTX_ACCESS, 24, AT}, {CTX_ALL_ACCESS, 24, VA | AT}
};
enum { STATES = sizeof state / sizeof *state };

struct queue {
    struct gsp_ring r;
    struct gsp_buf words;        /* commands, and the number of what is done */
    volatile u64 *done;
    volatile u32 *cmd;
    u32 at, pos, start;          /* the next entry; the next word, and where those start that are not sent yet */
    u64 value;                   /* the number of what was sent last */
    int on;
};
struct gsp_gpu {
    struct gsp *g;
    struct gsp_mem *m;
    const struct gsp_bus *b;
    struct gsp_buf state[STATES], local, slots, made[CHANNELS]; /* made: each channel's instance block, USERD, ring and buffer for methods */
    u64 size[STATES], per_tpc, local_size, slot_value[SLOTS];
    u32 runlist, copy[10], methods, slot; /* the runlists of the graphics engine and of the copy engines; -1: none */
    struct gsp_shape shape;
    int first, client, attached, group; /* what there is: the client for the golden image; ours; its page tables; its channels */
    int nmade, kernels, runs;
    u32 me;                      /* our client's number */
    u32 id[CHANNELS], engine[CHANNELS]; /* each channel's: how errors name it */
    u8 alone[CHANNELS]; /* those without a group */
    struct queue q[2];
};

static int refused(struct gsp_gpu *u, const char *what, long e)
{
    return e > 0 ? gsp_say(u->g, 0, "%s: the firmware refuses: status 0x%lx", what, e) : -1; /* (-1: it has been said) */
}
static u64 up(u64 n, u64 to) { return (n + to - 1) & ~(to - 1); }
static void clear(volatile void *p, u64 n) { for (volatile u64 *q = p; n; n -= 8) *q++ = 0; }

/* ---- making them ---- */
/* the client, the card and its only part */
static int client(struct gsp_gpu *u, u32 c)
{
    struct gsp_root r = {0};
    struct gsp_device d = {0};
    u32 s = 0;
    d.share = c;
    long e = gsp_rm_alloc(u->g, c, 0, c, GSP_ROOT, &r, sizeof r);
    if (e) return refused(u, "a client", e);
    if (c == FIRST) u->first = 1; else u->client = 1;
    e = gsp_rm_alloc(u->g, c, c, DEVICE, GSP_DEVICE, &d, sizeof d);
    if (!e) e = gsp_rm_alloc(u->g, c, DEVICE, SUBDEVICE, GSP_SUBDEVICE, &s, sizeof s);
    return e ? refused(u, "the device", e) : 0;
}
long gsp_gpu_control(struct gsp_gpu *u, u32 cmd, void *p, u32 size) { return gsp_rm_control(u->g, u->me, SUBDEVICE, cmd, p, size); }
static long ask(struct gsp_gpu *u, u32 cmd, void *p, u32 size) { return gsp_rm_control(u->g, FIRST, SUBDEVICE, cmd, p, size); }

/* what we have to know of the card: the engines' runlists, how many threads it holds, how much state it has */
static int numbers(struct gsp_gpu *u)
{
    union { struct gsp_engines e; struct gsp_gr_info g; struct gsp_ctx_info c; } *p = calloc(1, sizeof *p);
    u32 gr[58] = {0}, found = 0;
    long e = 0;
    if (!p) return gsp_say(u->g, 0, "no memory");
    for (int i = 0; i < 10; i++) u->copy[i] = ~0u;
    for (u32 base = 0; base < 512; base += 32) {
        memset(p, 0, sizeof *p), p->e.base = base;
        if ((e = ask(u, GSP_GET_ENGINES, p, sizeof p->e))) break;
        for (u32 i = 0; i < p->e.n && i < 32; i++) {
            u32 type = p->e.e[i].data[2], list = p->e.e[i].data[3];
            if (type == GSP_ENGINE_GRAPHICS && !found) u->runlist = list, found = 1;
            if (type >= GSP_ENGINE_COPY0 && type < GSP_ENGINE_COPY0 + 10) u->copy[type - GSP_ENGINE_COPY0] = list;
        }
        if (!p->e.more) break;
    }
    if (e || !found) return free(p), e ? refused(u, "the list of engines", e) : gsp_say(u->g, 0, "the card has no graphics engine");
    memset(p, 0, sizeof *p);
    if ((e = ask(u, GSP_GET_GR_INFO, p, sizeof p->g))) return free(p), refused(u, "the graphics engine's numbers", e);
    for (int i = 0; i < 58; i++) if (p->g.v[0][i].index < 58) gr[p->g.v[0][i].index] = p->g.v[0][i].data;
    u->shape = (struct gsp_shape){gr[GR_SM_VERSION], gr[GR_GPCS], gr[GR_TPC_PER_GPC], gr[GR_SM_PER_TPC], gr[GR_WARPS_PER_SM], 0};
    /* local memory: 32 threads a warp, all warps that a TPC holds, all TPCs that there can be */
    u->per_tpc = up((u64)FRAME * 32 * gr[GR_WARPS_PER_SM] * gr[GR_SM_PER_TPC], 0x8000);
    u->local_size = u->per_tpc * gr[GR_GPCS] * gr[GR_TPC_PER_GPC];
    if (!u->local_size || u->local_size > 1ull << 32 || !u->shape.sm_version) return free(p), gsp_say(u->g, 0, "%u x %u x %u x %u threads", gr[GR_GPCS], gr[GR_TPC_PER_GPC], gr[GR_SM_PER_TPC], gr[GR_WARPS_PER_SM]);
    memset(p, 0, sizeof *p);
    if ((e = ask(u, GSP_GET_CTX_INFO, p, sizeof p->c))) return free(p), refused(u, "the sizes of the graphics engine's state", e);
    for (int i = 0; i < STATES; i++) {
        u64 n = p->c.v[0][state[i].size].size, align = p->c.v[0][state[i].size].align;
        if (!n || n >= 1u << 30 || align & (align - 1)) { free(p); return gsp_say(u->g, 0, "state %d of the graphics engine: %llu bytes in steps of %llu", state[i].id, n, align); }
        if (state[i].id == CTX_MAIN) n = up(n, PG) + (u64)PG * (gr[GR_SUBCONTEXTS] ? gr[GR_SUBCONTEXTS] : 64); /* (a page for each subcontext behind it) */
        if (state[i].id == CTX_ATTRIBUTE || align > 65536) align = 2 << 20; /* (memory of that size starts at a multiple of it) */
        u->size[i] = up(n, align > PG ? align : PG);
    }
    free(p);
    if ((e = ask(u, GSP_GET_METHODS_SIZE, &u->methods, 4))) return refused(u, "the size of a buffer for methods", e);
    return !u->methods || u->methods > 1 << 20 ? gsp_say(u->g, 0, "a buffer of %u bytes for methods", u->methods) : 0;
}

/* A channel in the group (or, without one, under the device: of the address space SPACE), and its memory */
static int channel(struct gsp_gpu *u, struct gsp_buf *own, struct gsp_ring *r, u32 c, u32 parent, u32 object, int entries, struct gsp_channel *p)
{
    enum { USERD = PG, RING = 2 * PG, METHODS = RING + ENTRIES * 8 };
    if (gsp_mem_alloc(u->m, METHODS + u->methods, GSP_VRAM_SEEN, 0, own)) return -1;
    clear(own->cpu, own->size);
    char *cpu = own->cpu;
    u64 at = own->seg[0].at;
    r->ring = (volatile u64 *)(cpu + RING), r->put = (volatile u32 *)(cpu + USERD + USERD_PUT);
    p->ring = own->va + RING, p->entries = (u32)entries;
    p->instance.at = p->ramfc.at = at, p->instance.size = PG, p->ramfc.size = 0x200;
    p->userd.at = at + USERD, p->userd.size = GSP_USERD;
    p->methods.at = at + METHODS, p->methods.size = u->methods;
    p->instance.space = p->ramfc.space = p->userd.space = p->methods.space = GSP_IN_VRAM;
    FENCE();
    long e = gsp_rm_alloc(u->g, c, parent, object, GSP_GPFIFO_B, p, sizeof *p);
    return e ? refused(u, "a channel", e) : 0;
}
static int promote(struct gsp_gpu *u, u32 c, u32 of, struct gsp_promote *p)
{
    p->engine = GSP_ENGINE_GRAPHICS, p->of = c, p->object = of;
    long e = gsp_rm_control(u->g, c, SUBDEVICE, GSP_PROMOTE_CTX, p, sizeof *p);
    return e ? refused(u, "the graphics engine's state", e) : 0;
}
static void place(struct gsp_promoted *e, const struct gsp_buf *b, u64 size)
{
    e->at = b->seg[0].at, e->size = size, e->attr = GSP_PROMOTE_VRAM, e->initialize = 1, e->unmapped = 1;
}
static int golden(struct gsp_gpu *u)
{
    struct gsp_vaspace s = {0};
    struct gsp_channel c = {0};
    struct gsp_promote p = {0};
    struct gsp_ring r;
    struct gsp_buf own = {0};
    int bad = client(u, FIRST);
    if (bad) return -1;
    long e = gsp_rm_alloc(u->g, FIRST, DEVICE, SPACE, GSP_VASPACE, &s, sizeof s);
    if (e || numbers(u)) return e ? refused(u, "the firmware's address space", e) : -1;
    if ((e = gsp_mem_share(u->m, FIRST, SPACE))) return refused(u, "the firmware's address space", e);
    c.vaspace = SPACE, c.engine = GSP_ENGINE_GRAPHICS, c.cid = 3, c.flags = GSP_CHANNEL_ID(3) | GSP_CHANNEL_PRIVILEGED;
    c.internal = GSP_INTERNAL_KERNEL | GSP_INTERNAL_NO_NOTIFIERS, c.userd_offset[0] = 32 * 8;
    bad = channel(u, &own, &r, FIRST, DEVICE, CHANNEL, 32, &c);
    for (int i = 0; i < STATES && !bad; i++) {
        struct gsp_promoted *t = &p.e[p.n++];
        if ((bad = gsp_mem_alloc(u->m, u->size[i], GSP_VRAM | GSP_WHOLE, 0, &u->state[i]))) break;
        t->id = (gsp_u16)state[i].id;
        if (state[i].how & AT) place(t, &u->state[i], u->size[i]);
        if (state[i].how & VA) t->va = u->state[i].va, t->unmapped = 0;
    }
    if (!bad) bad = promote(u, FIRST, CHANNEL, &p);
    if (!bad && (e = gsp_rm_alloc(u->g, FIRST, CHANNEL, COMPUTE, GSP_COMPUTE_B, 0, 0))) bad = refused(u, "the golden image", e);
    if (!bad && (e = gsp_rm_alloc(u->g, FIRST, CHANNEL, COPY, GSP_COPY_B, 0, 0))) bad = refused(u, "the golden image's copy engine", e);
    if ((e = gsp_rm_free(u->g, FIRST, 0, FIRST))) { if (!bad) refused(u, "the end of the golden image's channel", e); return -1; } /* (its memory is not given back then) */
    u->first = 0;
    for (int i = 0; i < STATES; i++) if (state[i].how & OWN && u->state[i].size) bad |= gsp_mem_free(u->m, &u->state[i]);
    if (own.size) bad |= gsp_mem_free(u->m, &own);
    return bad ? -1 : 0;
}
/* our client, its address space, and the group of channels for the graphics engine */
static int ready(struct gsp_gpu *u)
{
    struct gsp_vaspace s = {0};
    struct gsp_group g = {0};
    struct gsp_ctxshare x = {0};
    if (client(u, u->me)) return -1;
    struct gsp_sm_order *o = calloc(1, sizeof *o);
    long e = o ? gsp_gpu_control(u, GSP_GET_SM_ORDER, o, sizeof *o) : 0;
    if (o) u->shape.sms = o->v[0].sms;
    free(o);
    if (!o) return gsp_say(u->g, 0, "no memory");
    if (e) return refused(u, "the list of SMs", e);
    s.flags = GSP_VASPACE_EXTERNAL, s.base = 0x1000, s.size = 0x1fffffb000000;
    e = gsp_rm_alloc(u->g, u->me, DEVICE, SPACE, GSP_VASPACE, &s, sizeof s);
    if (!e) e = gsp_mem_attach(u->m, u->me, DEVICE, SPACE);
    if (e) return refused(u, "our address space", e);
    u->attached = 1;
    g.engine = GSP_ENGINE_GRAPHICS, g.vaspace = SPACE;
    if ((e = gsp_rm_alloc(u->g, u->me, DEVICE, GROUP, GSP_GROUP, &g, sizeof g))) return refused(u, "a group of channels", e);
    u->group = 1;
    x.vaspace = SPACE, x.flags = 1;
    if ((e = gsp_rm_alloc(u->g, u->me, GROUP, SHARE, GSP_CTXSHARE, &x, sizeof x))) return refused(u, "a context", e);
    return 0;
}
/* A channel's engine, once the channel is there. The graphics engine has one state for the whole group: its places are told
   with the first channel, and the addresses in each one's address space with each. */
static int engine(struct gsp_gpu *u, u32 chan, int what)
{
    struct gsp_promote p = {0};
    long e;
    if (what != GSP_KERNELS) return (e = gsp_rm_alloc(u->g, u->me, chan, chan + 1, GSP_COPY_B, 0, 0)) ? refused(u, "a copy engine", e) : 0;
    for (int k = 0; k < STATES && !u->kernels; k++) if (state[k].how & OWN) {
        if (!u->state[k].size && gsp_mem_alloc(u->m, u->size[k], GSP_VRAM | GSP_WHOLE, 0, &u->state[k])) return -1;
        place(&p.e[p.n], &u->state[k], u->size[k]), p.e[p.n++].id = (gsp_u16)state[k].id;
    }
    if (p.n && promote(u, u->me, chan, &p)) return -1;
    if ((e = gsp_rm_alloc(u->g, u->me, chan, chan + 1, GSP_COMPUTE_B, 0, 0))) return refused(u, "the compute engine", e);
    memset(&p, 0, sizeof p);
    for (int k = 0; k < STATES; k++) p.e[p.n].va = u->state[k].va, p.e[p.n++].id = (gsp_u16)state[k].id;
    return promote(u, u->me, chan, &p);
}
int gsp_run(struct gsp_gpu *u)
{
    u8 on[2] = {1, 0};
    long e = gsp_rm_control(u->g, u->me, GROUP, GSP_SCHEDULE, on, sizeof on);
    return e ? refused(u, "the start of the channels", e) : (u->runs = 1, 0);
}
int gsp_ring(struct gsp_gpu *u, int what, struct gsp_ring *r)
{
    struct gsp_channel c = {0};
    struct gsp_ctxshare x = {0};
    int alone = what >= GSP_COPY0 && what <= GSP_COPY9, bad = 0, there = 0;
    u32 chan = MADE + 8 * (u32)u->nmade, list = alone ? u->copy[what - GSP_COPY0] : u->runlist, mine = 0;
    struct gsp_buf *own = &u->made[u->nmade];
    u8 on[2] = {1, 0};
    long e = 0;
    memset(r, 0, sizeof *r);
    if (!alone && what != GSP_KERNELS && what != GSP_COPIES) return gsp_say(u->g, 0, "no engine %d", what);
    if (u->nmade == CHANNELS) return gsp_say(u->g, 0, "there are %d channels already", CHANNELS);
    if (alone && (list == ~0u || list == u->runlist)) return gsp_say(u->g, 0, list == ~0u ? "there is no copy engine %d" : "copy engine %d takes turns with the kernels", what - GSP_COPY0);
    if (alone) c.vaspace = SPACE, c.engine = (u32)what;
    else c.ctxshare = SHARE;
    if (what == GSP_KERNELS && u->kernels) { /* (those of one context would take turns) */
        x.vaspace = SPACE, x.flags = 1, c.ctxshare = mine = chan + 2;
        if ((e = gsp_rm_alloc(u->g, u->me, GROUP, mine, GSP_CTXSHARE, &x, sizeof x))) return refused(u, "a context", e);
    }
    c.internal = GSP_INTERNAL_NO_NOTIFIERS;
    bad = channel(u, own, r, u->me, alone ? DEVICE : GROUP, chan, ENTRIES, &c), there = !bad;
    if (!bad && alone && (e = gsp_rm_control(u->g, u->me, chan, GSP_BIND, &c.engine, 4))) bad = refused(u, "a channel's engine", e);
    if (!bad) bad = engine(u, chan, what);
    if (!bad && (e = gsp_rm_control(u->g, u->me, chan, GSP_GET_TOKEN, &r->id, 4))) bad = refused(u, "a channel's number", e);
    if (!bad && alone && (e = gsp_rm_control(u->g, u->me, chan, GSP_SCHEDULE_ONE, on, sizeof on))) bad = refused(u, "the start of a channel", e);
    if (!bad && !alone && u->runs) bad = gsp_run(u);
    if (!bad) {
        r->engine = alone ? (u32)what : GSP_ENGINE_GRAPHICS;
        r->token = r->id | list << 16 | GSP_DOORBELL_RUNLIST; /* (the firmware says only the number) */
        u->id[u->nmade] = r->id, u->engine[u->nmade] = r->engine;
        u->alone[u->nmade++] = (u8)alone, u->kernels += what == GSP_KERNELS;
        return 0;
    }
    /* what there is of it goes again; its memory only if the firmware has let go of the channel */
    u->engine[u->nmade] = 0;
    if (there && gsp_rm_free(u->g, u->me, alone ? DEVICE : GROUP, chan)) return u->alone[u->nmade++] = (u8)alone, -1;
    if (mine) gsp_rm_free(u->g, u->me, GROUP, mine);
    gsp_mem_free(u->m, own);
    return -1;
}
/* the two queues */
static int channels(struct gsp_gpu *u)
{
    for (int i = 0; i < 2; i++) {
        struct queue *q = &u->q[i];
        if (gsp_ring(u, i ? GSP_COPIES : GSP_KERNELS, &q->r) || gsp_mem_alloc(u->m, COMMANDS * 4 + PG, GSP_HOST, 0, &q->words)) return -1;
        q->cmd = q->words.cpu, q->done = (volatile u64 *)((char *)q->words.cpu + COMMANDS * 4), *q->done = 0;
    }
    if (gsp_run(u)) return -1;
    u->q[0].on = u->q[1].on = 1;
    return 0;
}

/* ---- using them ---- */
/* all up to the number v of a queue is done; or the card says that it stopped, or the time is over */
static int until(struct gsp_gpu *u, struct queue *q, u64 v, u64 us)
{
    const char *name = q == u->q ? "compute" : "copy";
    u64 end = u->b->now(u->b->at) + us;
    for (int i = 0, last = 0; *q->done < v; i++) {
        const struct gsp_rc *r = gsp_stopped(u->g);
        if (r) {
            u64 at = (u64)r->at_hi << 32 | r->at_lo;
            q->on = 0;
            return r->type == 31 ? gsp_say(u->g, 0, "the %s channel was stopped: nothing is mapped at 0x%llx (error 31, fault %u)", name, at, r->fault)
                                 : gsp_say(u->g, 0, "the %s channel was stopped: error %u", name, r->type);
        }
        if (last) return gsp_say(u->g, 0, "the %s channel: %llu of %llu done after %llu ms", name, *q->done, v, us / 1000);
        if (i < 1000) continue; /* (most are done soon) */
        if (gsp_poll(u->g)) return -1;
        last = u->b->now(u->b->at) >= end;
        u->b->wait(u->b->at, i < 2000 ? 1 : 50);
    }
    FENCE();
    return 0;
}
static void put(struct queue *q, u64 v) { q->cmd[q->pos++] = (u32)v; }
static void method(struct queue *q, int to, u32 at, int n) { put(q, 2u << 28 | (u32)n << 16 | (u32)to << 13 | at >> 2); }
static void two(struct queue *q, u64 v) { put(q, v >> 32), put(q, v); }
/* the host, the engine that reads the commands: a number is written when all before is done, or waited for */
enum { RELEASE = 1 | 1 << 20 /* the engine is idle first */, ACQUIRE = 2 /* that or more */ };
static void number(struct queue *q, u64 va, u64 v, u32 how)
{
    method(q, 0, 0x5c, 5), put(q, va), put(q, va >> 32), put(q, v), put(q, v >> 32), put(q, how | 1 << 24 /* 64 bits */);
}
/* Room for some commands. What was sent before, to the other queue too, is done before these. */
static struct queue *begin(struct gsp_gpu *u, int which)
{
    struct queue *q = &u->q[which], *o = &u->q[!which];
    if (!q->on || !o->on) return gsp_say(u->g, 0, "the card's channels were stopped"), (struct queue *)0;
    u64 v = q->value > ENTRIES - 2 ? q->value - (ENTRIES - 2) : 0; /* (a full ring looks like an empty one) */
    if (q->pos + 256 > COMMANDS) v = q->value;
    if (until(u, q, v, 60000000)) return 0;
    if (q->pos + 256 > COMMANDS) q->pos = 0;
    q->start = q->pos;
    if (*o->done < o->value) number(q, o->words.va + COMMANDS * 4, o->value, ACQUIRE);
    return q;
}
static void ring(struct gsp_gpu *u, struct queue *q)
{
    q->r.ring[q->at] = GSP_ENTRY(q->words.va + 4ull * q->start, q->pos - q->start);
    q->at = (q->at + 1) % ENTRIES;
    FENCE();
    *q->r.put = q->at;
    FENCE();
    (void)*q->r.put; /* (read back: it is there before the doorbell, which goes another way) */
    FENCE();
    u->b->wr(u->b->at, GSP_DOORBELL, q->r.token);
}
static void send(struct gsp_gpu *u, struct queue *q)
{
    number(q, q->words.va + COMMANDS * 4, ++q->value, RELEASE);
    ring(u, q);
}

int gsp_copy(struct gsp_gpu *u, u64 to, u64 from, u64 size)
{
    struct queue *q;
    for (u64 n; size; size -= n, to += n, from += n) {
        n = size < 1 << 30 ? size : 1 << 30;
        if (!(q = begin(u, 1))) return -1;
        method(q, TO_COPY, 0x400, 4), two(q, from), two(q, to);              /* OFFSET_IN_UPPER .. */
        method(q, TO_COPY, 0x418, 1), put(q, n);                             /* LINE_LENGTH_IN */
        method(q, TO_COPY, 0x300, 1), put(q, 2 | 1 << 7 | 1 << 8);           /* LAUNCH_DMA: not pipelined, both sides one line */
        method(q, TO_COPY, 0x240, 3), two(q, q->words.va + COMMANDS * 4), put(q, ++q->value); /* SET_SEMAPHORE_A .. (32 bits) */
        method(q, TO_COPY, 0x300, 1), put(q, 1 << 2 | 1 << 3);               /* no data; flush; and the semaphore */
        ring(u, q);
    }
    return 0;
}

/* a field of a QMD, the description of a launch: the bits lo to hi */
static void field(u32 *q, int hi, int lo, u64 v)
{
    for (int b = lo; b <= hi; b++, v >>= 1) q[b / 32] = (q[b / 32] & ~(1u << b % 32)) | (u32)(v & 1) << b % 32;
}
int gsp_launch(struct gsp_gpu *u, const struct gsp_launch *l)
{
    u32 t[SLOT / 4] = {0}, *bank = t + 128; /* the QMD (V05_00 of clcec0qmd.h: 384 bytes), and at 512 constant bank 0 */
    u32 i = u->slot % SLOTS, shared = (u32)up(0x400 + (u64)l->shared, 128), size = (u32)up(BANK + (u64)l->nparams, 16);
    u64 va = u->slots.va + (u64)i * SLOT, at = va + 512, code = l->code;
    u32 kb = shared <= 32768 ? 32 : shared <= 65536 ? 64 : 100;
    struct queue *q;
    for (int k = 0; k < 3; k++) if (!l->grid[k] || !l->block[k] || l->block[k] > 1024 || l->grid[k] > (k ? 65535u : ~0u)) return gsp_say(u->g, 0, "a grid of %u in blocks of %u", l->grid[k], l->block[k]);
    if ((u64)l->block[0] * l->block[1] * l->block[2] > 1024 || l->shared > 99 << 10 || l->nparams > 4096 || !l->regs || l->regs > 256 || code & 127)
        return gsp_say(u->g, 0, "not a launch: %u bytes of shared memory, %u of parameters, %u registers, code at 0x%llx", l->shared, l->nparams, l->regs, code);
    if (until(u, u->q, u->slot_value[i], 60000000) || !(q = begin(u, 0))) return -1;
    bank[188] = (u32)SHARED_WINDOW, bank[189] = (u32)(SHARED_WINDOW >> 32), bank[190] = (u32)LOCAL_WINDOW, bank[191] = (u32)(LOCAL_WINDOW >> 32);
    memcpy(bank + 0x360 / 4, l->block, 12), memcpy(bank + 0x370 / 4, l->grid, 12);
    bank[0x37c / 4] = 0xfffdc0; /* the stack's start: 0x240 below the end of the window */
    if (l->nparams) memcpy(bank + BANK / 4, l->params, l->nparams);
    field(t, 471, 468, 5), field(t, 153, 151, 2), field(t, 149, 144, 0x3f);  /* the version; a grid; its group */
    field(t, 455, 448, (u->shape.sm_version >> 4 & 0xf0) | (u->shape.sm_version & 15));  /* SASS_VERSION */
    field(t, 456, 456, 1), field(t, 457, 457, 1);                            /* no limit of calls; samplers by the header's index */
    field(t, 475, 472, 15), field(t, 625, 624, 3);                           /* caches to forget first; L1_MEMBAR at the end */
    field(t, 158, 158, 1), field(t, 341, 341, 1), field(t, 350, 350, 1);     /* as libcuda's */
    field(t, 1055, 1024, code >> 4), field(t, 1076, 1056, code >> 36);
    field(t, 1919, 1888, code >> 8), field(t, 1936, 1920, code >> 40);       /* fetched ahead: */
    field(t, 1085, 1077, l->code_size >> 8 < 0x1ff ? l->code_size >> 8 : 0x1ff);
    field(t, 1103, 1088, l->block[0]), field(t, 1119, 1104, l->block[1]), field(t, 1127, 1120, l->block[2]);
    field(t, 1279, 1248, l->grid[0]), field(t, 1295, 1280, l->grid[1]), field(t, 1327, 1312, l->grid[2]);
    field(t, 1136, 1128, up(l->regs, 8)), field(t, 1141, 1137, l->barriers ? l->barriers : 1);
    field(t, 1162, 1152, shared >> 7), field(t, 1215, 1200, FRAME >> 4);
    field(t, 1168, 1163, kb / 4 + 1), field(t, 1174, 1169, 0x1a), field(t, 1180, 1175, kb / 4 + 1); /* how L1 is shared out: at least, at most, best */
    field(t, 1375, 1344, at >> 6), field(t, 1394, 1376, at >> 38), field(t, 1407, 1395, size >> 4); /* bank 0 */
    field(t, 1856, 1856, 1), field(t, 1859, 1859, 1);                        /* it is there; not what was at that address before */
    volatile u32 *to = (volatile u32 *)((char *)u->slots.cpu + (size_t)i * SLOT);
    for (u32 k = 0; k < (512 + size) / 4; k++) to[k] = t[k];
    method(q, TO_COMPUTE, 0x1698, 1), put(q, 1 | 1 << 4 | 1 << 12);          /* INVALIDATE_SHADER_CACHES_NO_WFI: code, data, constants */
    method(q, TO_COMPUTE, 0x2b4, 1), put(q, va >> 8);                        /* SEND_PCAS_A */
    method(q, TO_COMPUTE, 0x2c0, 1), put(q, 9);                              /* SEND_SIGNALING_PCAS2_B: fetch and schedule */
    send(u, q);
    u->slot_value[i] = q->value, u->slot++;
    return 0;
}
int gsp_wait(struct gsp_gpu *u, u64 us) { return until(u, &u->q[0], u->q[0].value, us) || until(u, &u->q[1], u->q[1].value, us) ? -1 : 0; }

/* the engines behind the channels, and the compute engine's windows and local memory */
static int set_up(struct gsp_gpu *u)
{
    struct queue *q;
    if (gsp_mem_alloc(u->m, u->local_size, GSP_VRAM, 0, &u->local) || gsp_mem_alloc(u->m, SLOTS * SLOT, GSP_VRAM_SEEN, 0, &u->slots)) return -1;
    if ((u->slots.va + u->slots.size) >> 40 || (u->q[0].words.va + u->q[0].words.size) >> 40 || (u->q[1].words.va + u->q[1].words.size) >> 40)
        return gsp_say(u->g, 0, "no addresses below 1 TB"); /* (where commands and launches have to be) */
    if (!(q = begin(u, 0))) return -1;
    method(q, TO_COMPUTE, 0, 1), put(q, GSP_COMPUTE_B);                      /* SET_OBJECT */
    method(q, TO_COMPUTE, 0x7b0, 2), two(q, LOCAL_WINDOW);                   /* SET_SHADER_LOCAL_MEMORY_WINDOW_A */
    method(q, TO_COMPUTE, 0x2a0, 2), two(q, SHARED_WINDOW);                  /* .._SHARED_.. */
    method(q, TO_COMPUTE, 0x790, 2), two(q, u->local.va);                    /* SET_SHADER_LOCAL_MEMORY_A */
    method(q, TO_COMPUTE, 0x2e4, 3), two(q, u->per_tpc), put(q, 0xff);       /* .._NON_THROTTLED_A */
    method(q, TO_COMPUTE, 0x1528, 1), put(q, 1);                             /* SET_SHADER_EXCEPTIONS: they stop the channel */
    send(u, q);
    if (!(q = begin(u, 1))) return -1;
    method(q, TO_COPY, 0, 1), put(q, GSP_COPY_B);
    send(u, q);
    return gsp_wait(u, 2000000);
}

static struct gsp_gpu *blank(struct gsp *g)
{
    struct gsp_gpu *u = calloc(1, sizeof *u);
    if (!u) return gsp_say(g, 0, "no memory"), u;
    return u->g = g, u->b = gsp_bus(g), u->me = CLIENT, u;
}
struct gsp_gpu *gsp_open_first(struct gsp *g)
{
    struct gsp_gpu *u = blank(g);
    if (!u || ((u->m = gsp_mem_open(g)) && !golden(u))) return u;
    gsp_shut(u);
    return 0;
}
struct gsp_gpu *gsp_open_bare(struct gsp *g)
{
    struct gsp_gpu *u = gsp_open_first(g);
    if (!u || !ready(u)) return u;
    gsp_shut(u);
    return 0;
}
struct gsp_gpu *gsp_open_beside(struct gsp_gpu *f, int n)
{
    struct gsp_gpu *u = blank(f->g);
    int bad = !u;
    if (bad) return 0;
    u->me = CLIENT + 1 + (u32)n;
    memcpy(u->size, f->size, sizeof u->size), memcpy(u->copy, f->copy, sizeof u->copy);
    u->per_tpc = f->per_tpc, u->local_size = f->local_size, u->runlist = f->runlist, u->methods = f->methods, u->shape = f->shape;
    if (!(u->m = gsp_mem_beside(f->m))) bad = 1;
    for (int i = 0; i < STATES && !bad; i++) if (!(state[i].how & OWN)) bad = gsp_mem_also(u->m, &f->state[i], &u->state[i]);
    if (!bad && !ready(u)) return u;
    gsp_shut(u);
    return 0;
}
int gsp_is_ours(struct gsp_gpu *u, const struct gsp_rc *r)
{
    for (int i = 0; i < u->nmade; i++) if (u->id[i] == r->channel && u->engine[i] == r->engine) return 1;
    return 0;
}
struct gsp_gpu *gsp_open(struct gsp *g)
{
    struct gsp_gpu *u = gsp_open_bare(g);
    if (!u || (!channels(u) && !set_up(u))) return u;
    gsp_shut(u);
    return 0;
}
int gsp_halt(struct gsp_gpu *u)
{
    /* the channels first: then nothing uses the address space */
    if (u->first && gsp_rm_free(u->g, FIRST, 0, FIRST)) return -1;
    if (u->group && gsp_rm_free(u->g, u->me, DEVICE, GROUP)) return -1;
    for (int i = 0; u->client && i < u->nmade; i++) if (u->alone[i] && gsp_rm_free(u->g, u->me, DEVICE, MADE + 8 * (u32)i)) return -1; else u->alone[i] = 0;
    u->group = 0;
    if (u->attached && gsp_mem_detach(u->m, u->me, DEVICE, SPACE)) return -1;
    if (u->client && gsp_rm_free(u->g, u->me, 0, u->me)) return -1;
    u->first = u->attached = u->client = 0, u->q[0].on = u->q[1].on = 0;
    return 0;
}
int gsp_shut(struct gsp_gpu *u)
{
    int bad = 0;
    if (gsp_halt(u)) return -1;
    for (int i = 0; i < STATES; i++) bad |= gsp_mem_free(u->m, &u->state[i]);
    for (int i = 0; i < u->nmade; i++) bad |= gsp_mem_free(u->m, &u->made[i]);
    for (int i = 0; i < 2; i++) bad |= gsp_mem_free(u->m, &u->q[i].words);
    bad |= gsp_mem_free(u->m, &u->local) | gsp_mem_free(u->m, &u->slots);
    if (bad) return -1;
    if (u->m) gsp_mem_close(u->m);
    free(u);
    return 0;
}
struct gsp_mem *gsp_gpu_mem(struct gsp_gpu *u) { return u->m; }
const struct gsp_shape *gsp_gpu_shape(struct gsp_gpu *u) { return &u->shape; }
