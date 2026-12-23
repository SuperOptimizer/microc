/* gsp_mem.c - see gsp.h: the card's memory, and an address space with its page tables. Without the kernel driver nobody
   else keeps account of either: the firmware has its own parts of both, and says which.

   The tables of a GB20x (NVIDIA's dev_mmu.h and uvm_hopper_mmu.c), each 4 KB in the card's memory:
     level   what an entry covers
     0       64 PB                2 entries
     1       128 TB               512
     2       256 GB               512
     3       512 MB               512: a table, or a page of that size
     4       2 MB                 256 of two halves: a table of 64 KB pages and one of 4 KB pages; or a page
     5       64 KB                32
     6       4 KB                 512; an entry of level 5 is before those at its place here
   What was written there is kept here, too: reading it back through the bus would take a microsecond an entry.

   The card remembers translations, also that there is none, and the tables on the way to them. So after each change it is
   told to forget all; a table that is no longer needed can be another one only after that. */
#include "gsp.h"
#include "ranges.h"

typedef gsp_u8 u8;
typedef gsp_u32 u32;
typedef gsp_u64 u64;
enum { PG = 4096, BIG = 64 << 10, HUGE_ = 2 << 20, LEVELS = 7 };
#define VAST (512ull << 20)
#define VA_LOW 0x200000000ull    /* 8 GB: where addresses of our choice start (nvrm.c's: from 64 GB on) */
#define VA_END (1ull << 47)      /* and end: as far as the CPU's go */
static const u8 shift[LEVELS] = {56, 47, 38, 29, 21, 16, 12};
static const int count[LEVELS] = {2, 512, 512, 512, 256, 32, 512};

struct table {
    u64 at;
    int level, used, slot;       /* entries that are not 0; which one of the table above it is */
    struct table *up, *next;
    u64 e[512];                  /* level 4: 2 * i for 64 KB pages, or a page, 2 * i + 1 for 4 KB pages */
    struct table *sub[512];
};
struct pool { u64 at; int used; u64 taken[8]; struct pool *next; }; /* 2 MB of tables */
struct store { struct ranges vram; u64 all; struct pool *pool; int users; }; /* the card's memory: for all its address spaces */
struct gsp_mem {
    struct gsp *g;
    const struct gsp_bus *b;
    struct store *s;
    struct ranges va;
    u64 held;                    /* bytes of the card's memory that the buffers here have */
    struct table *root, *gone;   /* gone: no longer needed, but the card does not know yet */
};

static int no(struct gsp_mem *m, const char *what, u64 n) { return gsp_say(m->g, 0, what, n); }

/* ---- pages for tables ---- */
static u64 page_take(struct gsp_mem *m)
{
    struct pool *p = m->s->pool;
    while (p && p->used == 512) p = p->next;
    if (!p) { /* from the start of the memory: there the CPU sees it */
        u64 at = ranges_find(&m->s->vram, HUGE_, HUGE_, 0, m->b->vram_size, 0);
        if (at == RANGES_NONE || !(p = calloc(1, sizeof *p))) return RANGES_NONE;
        if (ranges_take(&m->s->vram, at, HUGE_)) return free(p), RANGES_NONE;
        p->at = at, p->next = m->s->pool, m->s->pool = p;
    }
    int i = 0;
    while (p->taken[i / 64] >> i % 64 & 1) i++;
    p->taken[i / 64] |= 1ull << i % 64, p->used++;
    return p->at + (u64)i * PG;
}
static void page_give(struct gsp_mem *m, u64 at)
{
    struct pool **q = &m->s->pool, *p;
    while ((*q)->at != (at & ~(u64)(HUGE_ - 1))) q = &(*q)->next;
    p = *q;
    int i = (int)((at - p->at) / PG);
    p->taken[i / 64] &= ~(1ull << i % 64);
    if (!--p->used) ranges_give(&m->s->vram, p->at, HUGE_), *q = p->next, free(p);
}

/* ---- tables ---- */
static void put(struct gsp_mem *m, struct table *t, int i, u64 v)
{
    t->used += (v != 0) - (t->e[i] != 0), t->e[i] = v;
    ((volatile u64 *)((volatile char *)m->b->vram + t->at))[i] = v;
}
static struct table *table(struct gsp_mem *m, struct table *up, int slot, int level)
{
    struct table *t = calloc(1, sizeof *t);
    if (!t || (t->at = page_take(m)) == RANGES_NONE) return free(t), no(m, "no memory for page tables that the CPU sees", 0), (struct table *)0;
    volatile u64 *p = (volatile u64 *)((volatile char *)m->b->vram + t->at);
    for (int i = 0; i < PG / 8; i++) p[i] = 0;
    t->level = level, t->up = up, t->slot = slot;
    if (up) __sync_synchronize(), put(m, up, slot, t->at | GSP_PDE_VRAM), up->sub[slot] = t;
    return t;
}
static void prune(struct gsp_mem *m, struct table *t) /* tables without entries go, but for the first */
{
    while (t->up && !t->used) {
        struct table *up = t->up;
        put(m, up, t->slot, 0), up->sub[t->slot] = 0, t->next = m->gone, m->gone = t, t = up;
    }
}
static int forget(struct gsp_mem *m) /* the card's translations, and then the tables that are gone */
{
    const struct gsp_bus *b = m->b;
    __sync_synchronize();
    (void)*(volatile u64 *)((volatile char *)b->vram + m->root->at); /* (what was written is there when this is back) */
    for (int k = 0; k < 2; k++) { /* one that is not done yet (whose?), and ours */
        u64 end = b->now(b->at) + 1000000;
        if (k) b->wr(b->at, GSP_MMU_INVALIDATE, GSP_INVALIDATE_ALL);
        for (int last = 0; b->rd(b->at, GSP_MMU_INVALIDATE) & GSP_INVALIDATE_BUSY; b->wait(b->at, 1)) {
            if (last) return gsp_say(m->g, 1, "the card does not forget its translations");
            last = b->now(b->at) >= end;
        }
    }
    for (struct table *t; (t = m->gone);) m->gone = t->next, page_give(m, t->at), free(t);
    return 0;
}

static int index_of(u64 va, int level) { return (int)(va >> shift[level]) & (count[level] - 1); }
/* The table of that level that va is in, made if it is not there. 0: a page is in its way (*taken), or no memory */
static struct table *way(struct gsp_mem *m, u64 va, int level, int *taken)
{
    struct table *t = m->root;
    while (t->level != level) {
        int next = t->level == 4 ? level : t->level + 1, i = index_of(va, t->level);
        if (t->level == 4) {
            if (t->e[2 * i] & GSP_ENTRY_VALID) return *taken = 1, (struct table *)0;
            i = 2 * i + (level == 6);
        } else if (t->e[i] & GSP_ENTRY_VALID) return *taken = 1, (struct table *)0;
        if (!t->sub[i] && !table(m, t, i, next)) return prune(m, t), (struct table *)0;
        t = t->sub[i];
    }
    return t;
}
/* the entry for the page that va is in; 0: there is none */
static struct table *leaf(struct gsp_mem *m, u64 va, int *slot)
{
    struct table *t = m->root, *s;
    for (; t->level < 4; t = t->sub[*slot]) {
        *slot = index_of(va, t->level);
        if (t->e[*slot] & GSP_ENTRY_VALID) return t;
        if (!t->sub[*slot]) return 0;
    }
    int i = index_of(va, 4);
    if (t->e[*slot = 2 * i] & GSP_ENTRY_VALID) return t;
    if ((s = t->sub[2 * i]) && s->e[*slot = index_of(va, 5)]) return s;
    if ((s = t->sub[2 * i + 1]) && s->e[*slot = index_of(va, 6)]) return s;
    return 0;
}
/* is anything where the page at va of this level's size would be? (its table is t) */
static int taken_at(struct table *t, u64 va, int i)
{
    if (t->level == 4) return t->e[2 * i] || t->e[2 * i + 1];
    if (t->e[i]) return 1;
    if (t->level == 6) { /* a 64 KB page */
        struct table *s = t->up->sub[t->slot - 1];
        return s && s->e[index_of(va, 5)];
    }
    if (t->level == 5) { /* 4 KB pages */
        struct table *s = t->up->sub[t->slot + 1];
        for (int k = index_of(va, 6), n = k + 16; s && k < n; k++) if (s->e[k]) return 1;
    }
    return 0;
}
static void clear(struct gsp_mem *m, u64 va, u64 end) /* all that is mapped there: whole pages, without a gap */
{
    while (va < end) {
        int i;
        struct table *t = leaf(m, va, &i);
        u64 size = 1ull << shift[t->level];
        for (int most = t->level == 4 ? 1 : count[t->level]; ; i++) { /* (on to the next ones in the same table) */
            put(m, t, i, 0), va += size;
            if (va >= end || i + 1 >= most || !(t->e[i + 1] & GSP_ENTRY_VALID)) break;
        }
        prune(m, t);
    }
}
int gsp_map(struct gsp_mem *m, u64 va, const struct gsp_seg *s, int n, int host)
{
    static const u8 leaves[] = {3, 4, 5, 6};
    u64 at = va, size = 0;
    const u64 bits = host ? GSP_PTE_HOST : GSP_PTE_VRAM, limit = host ? GSP_ENTRY_AT + PG : gsp_vram(m->g);
    for (int i = 0; i < n; i++) {
        if (!s[i].size || (s[i].at | s[i].size) % PG || s[i].at >= limit || s[i].size > limit - s[i].at) return no(m, "a piece of memory that is none (0x%llx)", s[i].at);
        size += s[i].size;
    }
    if (!size || va % PG || !va || va >= 1ull << 57 || size > (1ull << 57) - va) return no(m, "not an address for the card: 0x%llx", va);
    if (va < GSP_VA_ITS + GSP_VA_ITS_SIZE && va + size > GSP_VA_ITS) return no(m, "0x%llx is in the firmware's own part of the addresses", va);
    for (int i = 0; i < n; i++)
        for (u64 k = 0; k < s[i].size;) {
            u64 from = s[i].at + k, left = s[i].size - k, page;
            int j = 0, taken = 0;
            while (page = 1ull << shift[leaves[j]], (at | from) & (page - 1) || page > left) j++; /* the largest page that fits */
            struct table *t = way(m, at, leaves[j], &taken);
            int e = index_of(at, leaves[j]);
            for (; t && k < s[i].size && s[i].size - k >= page && e < count[leaves[j]]; e++, k += page, at += page) {
                if (taken_at(t, at, e)) { taken = 1; break; }
                put(m, t, t->level == 4 ? 2 * e : e, (s[i].at + k) | bits);
                if (j && !((at + page) & ((1ull << shift[leaves[j - 1]]) - 1))) { e++, k += page, at += page; break; } /* (a larger one, perhaps) */
            }
            if (t && !taken) continue;
            if (taken) no(m, "something is mapped at 0x%llx already", at);
            if (t) prune(m, t);
            clear(m, va, at), forget(m);
            return -1;
        }
    return forget(m);
}
int gsp_unmap(struct gsp_mem *m, u64 va, u64 size)
{
    if (!size || (va | size) % PG || va >= 1ull << 57 || size > (1ull << 57) - va) return no(m, "not a range of the card's addresses: 0x%llx", va);
    for (u64 at = va; at < va + size;) { /* first: is it all there? */
        int i;
        struct table *t = leaf(m, at, &i);
        if (!t) return no(m, "nothing is mapped at 0x%llx", at);
        u64 page = 1ull << shift[t->level];
        if (at & (page - 1) || page > va + size - at) return no(m, "0x%llx is in the middle of a page", at & (page - 1) ? at : va + size);
        at += page;
    }
    clear(m, va, va + size);
    return forget(m);
}

/* ---- the firmware's view ---- */
long gsp_mem_share(struct gsp_mem *m, u32 client, u32 vaspace)
{
    struct gsp_levels p;
    struct table *t, *low;
    int taken = 0;
    if (!(t = low = way(m, GSP_VA_ITS, 3, &taken))) return -1;
    memset(&p, 0, sizeof p);
    p.page = VAST, p.first = GSP_VA_ITS, p.last = GSP_VA_ITS + GSP_VA_ITS_SIZE - 1, p.n = 4;
    t->used++; /* (an entry of the firmware's own will be in it: it stays, and so do those above it) */
    for (; t; t = t->up) p.level[t->level] = (struct gsp_level){t->at, (u64)count[t->level] * 8, 1 /* the card's memory */, shift[t->level], {0}};
    if (forget(m)) return -1;
    long e = gsp_rm_control(m->g, client, vaspace, GSP_COPY_SERVER_RESERVED_PDES, &p, sizeof p);
    if (e > 0) low->used--, prune(m, low), forget(m);
    return e;
}
long gsp_mem_attach(struct gsp_mem *m, u32 client, u32 device, u32 vaspace)
{
    struct gsp_set_dir p = {.client = client, .device = device, .pasid = ~0u, .at = m->root->at, .entries = (u32)count[0],
                            .flags = 1 << 3 /* for all channels */, .vaspace = vaspace, .subdevice = 1, .pasid2 = ~0u};
    return gsp_rpc(m->g, RPC_SET_PAGE_DIRECTORY, &p, sizeof p);
}
long gsp_mem_detach(struct gsp_mem *m, u32 client, u32 device, u32 vaspace)
{
    struct gsp_unset_dir p = {vaspace, 1};
    return gsp_rm_control(m->g, client, device, GSP_UNSET_PAGE_DIRECTORY, &p, sizeof p);
}

/* ---- buffers ---- */
u64 gsp_va_take(struct gsp_mem *m, u64 size, u64 align)
{
    u64 at = size && !(size % PG) && align >= PG && !(align & (align - 1)) ? ranges_find(&m->va, size, align, VA_LOW, VA_END, 0) : RANGES_NONE;
    return at == RANGES_NONE || ranges_take(&m->va, at, size) ? no(m, "no %llu bytes of addresses", size), 0 : at;
}
int gsp_va_give(struct gsp_mem *m, u64 va, u64 size) { return ranges_give(&m->va, va, size) ? no(m, "0x%llx was not taken", va) : 0; }

static int add(struct gsp_buf *b, u64 at, u64 size) /* a piece more */
{
    struct gsp_seg *s = b->seg;
    if (b->nseg && s[b->nseg - 1].at + s[b->nseg - 1].size == at) return s[b->nseg - 1].size += size, 0;
    if (!(b->nseg & (b->nseg - 1)) && !(s = realloc(s, (size_t)(b->nseg ? 2 * b->nseg : 1) * sizeof *s))) return -1;
    return b->seg = s, s[b->nseg].at = at, s[b->nseg++].size = size, 0;
}
static void drop(struct gsp_mem *m, struct gsp_buf *b) /* the memory of a buffer that is not mapped */
{
    if (b->kind == GSP_HOST) m->b->dma_free(m->b->at, b->cpu, b->size);
    else if (b->kind == GSP_LENT) m->b->take_back(m->b->at, b->cpu, b->size);
    else if (b->kind != GSP_ALSO && b->kind != GSP_REACHED) for (int i = 0; i < b->nseg; i++) ranges_give(&m->s->vram, b->seg[i].at, b->seg[i].size), m->held -= b->seg[i].size;
    free(b->seg), memset(b, 0, sizeof *b);
}
static int vram(struct gsp_mem *m, struct gsp_buf *b, u64 page, int whole, int seen)
{
    /* From the end, what only the card sees; from the start, what the CPU sees, too: with a small BAR1 that is scarce.
       In whole pages of the size that is wanted, or in smaller ones, if there are no more of those. */
    u64 hi = seen ? m->b->vram_size : gsp_vram(m->g), had = m->s->vram.left, at, n;
    for (u64 left = b->size; left; left -= n) {
        n = left, at = RANGES_NONE;
        if (left >= VAST && !seen) at = ranges_find(&m->s->vram, n, VAST, 0, hi, 1);
        if (at == RANGES_NONE) at = ranges_find(&m->s->vram, n, page, 0, hi, !seen);
        if (at == RANGES_NONE) {
            if (had < b->size || whole || !(n = ranges_largest(&m->s->vram, page, 0, hi, &at))) {
                if (had >= b->size && page > PG) { page = page > BIG ? BIG : PG, n = 0; continue; }
                return gsp_say(m->g, 0, "no %llu KB of the card's memory%s: %llu of %llu MB are free", b->size >> 10, seen ? " in one piece where the CPU sees it" : whole ? " in one piece" : "", had >> 20, m->s->all >> 20);
            }
        }
        if (ranges_take(&m->s->vram, at, n)) return no(m, "no memory", 0);
        if (add(b, at, n)) return ranges_give(&m->s->vram, at, n), no(m, "no memory", 0);
        m->held += n;
    }
    if (seen) b->cpu = (char *)(size_t)m->b->vram + b->seg[0].at;
    return 0;
}
/* Large pages: fewer translations for the card to look up. 2 MB if that wastes no more than a quarter. */
static u64 page_for(u64 size) { return size >= HUGE_ && (((size + HUGE_ - 1) & ~(u64)(HUGE_ - 1)) - size) * 4 <= size ? HUGE_ : size >= BIG ? BIG : PG; }
u64 gsp_mem_size(u64 size) { return (size + page_for(size) - 1) & ~(page_for(size) - 1); }
static int pieces(struct gsp_buf *b, const u64 *page) /* what is one after the other is one */
{
    for (u64 i = 0; i < b->size / PG; i++) if (add(b, page[i], PG)) return -1;
    return 0;
}
int gsp_mem_lend(struct gsp_mem *m, void *p, u64 size, u64 va, struct gsp_buf *b)
{
    char why[256] = "";
    memset(b, 0, sizeof *b);
    if (!size || (size | va | (size_t)p) % PG || size > 1ull << 46) return no(m, "no memory of %llu bytes", size);
    if (ranges_take(&m->va, va, size)) return no(m, "the addresses from 0x%llx are not free", va);
    u64 *page = malloc((size_t)(size / PG) * sizeof *page);
    int bad = !page || m->b->lend(m->b->at, p, (size_t)size, page, why);
    if (bad) gsp_say(m->g, 0, "%llu KB of the computer's memory: %.200s", size >> 10, page ? why : "no memory");
    else {
        b->size = size, b->kind = GSP_LENT, b->cpu = p, b->va = va;
        if ((bad = pieces(b, page))) no(m, "no memory", 0);
        else bad = gsp_map(m, va, b->seg, b->nseg, 1);
        if (bad) drop(m, b);
    }
    free(page);
    if (bad) ranges_give(&m->va, va, size), memset(b, 0, sizeof *b);
    return bad ? -1 : 0;
}
/* what is there already, as it is: the pieces of another buffer, or an address of the computer's memory for the card */
static int again(struct gsp_mem *m, const struct gsp_seg *s, int n, u64 size, int kind, u64 va, struct gsp_buf *b)
{
    memset(b, 0, sizeof *b);
    if (va ? ranges_take(&m->va, va, size) : !(va = gsp_va_take(m, size, size >= HUGE_ ? HUGE_ : BIG))) return va ? no(m, "the addresses from 0x%llx are not free", va) : -1;
    b->size = size, b->kind = kind, b->va = va;
    int bad = 0;
    for (int i = 0; i < n && !bad; i++) if ((bad = add(b, s[i].at, s[i].size))) no(m, "no memory", 0);
    if (!bad && !(bad = gsp_map(m, va, b->seg, b->nseg, kind == GSP_REACHED))) return 0;
    return drop(m, b), ranges_give(&m->va, va, size), -1;
}
int gsp_mem_also(struct gsp_mem *m, const struct gsp_buf *of, struct gsp_buf *b)
{
    if (of->kind != GSP_VRAM && of->kind != GSP_VRAM_SEEN) return no(m, "not the card's memory", 0);
    return again(m, of->seg, of->nseg, of->size, GSP_ALSO, 0, b);
}
int gsp_mem_reached(struct gsp_mem *m, const struct gsp_seg *s, int n, u64 va, struct gsp_buf *b)
{
    u64 size = 0, odd = va;
    for (int i = 0; i < n; i++) size += s[i].size, odd |= s[i].at | s[i].size | (s[i].size > 1ull << 46);
    if (!size || !va || odd % PG || size > 1ull << 46) return memset(b, 0, sizeof *b), no(m, "no memory of %llu bytes", size);
    return again(m, s, n, size, GSP_REACHED, va, b);
}
int gsp_mem_look(struct gsp_mem *m, const struct gsp_buf *b, void *where)
{
    if (b->kind != GSP_VRAM_SEEN) return no(m, "the CPU does not see it", 0);
    return m->b->look(m->b->at, where, b->seg[0].at, (size_t)b->size) ? no(m, "the card's memory is not to be had at 0x%llx", (size_t)where) : 0;
}
int gsp_mem_alloc(struct gsp_mem *m, u64 size, int kind, u64 va, struct gsp_buf *b)
{
    int whole = kind & GSP_WHOLE || kind == GSP_VRAM_SEEN;
    char why[256] = "";
    memset(b, 0, sizeof *b);
    if (!size || size > 1ull << 46 || (kind & ~GSP_WHOLE) > GSP_HOST) return no(m, "no memory of %llu bytes", size);
    kind &= ~GSP_WHOLE;
    u64 page = page_for(size), align = page;
    if (kind == GSP_HOST) page = PG;
    b->size = size = (size + page - 1) & ~(page - 1), b->kind = kind;
    if (size >= VAST) align = VAST;
    if (kind == GSP_HOST) {
        u64 *p = malloc((size_t)(size / PG) * sizeof *p);
        if (!p || !(b->cpu = m->b->dma(m->b->at, (size_t)size, 0, p, why))) return free(p), memset(b, 0, sizeof *b), gsp_say(m->g, 0, "%llu KB of the computer's memory: %.200s", size >> 10, p ? why : "no memory");
        int bad = pieces(b, p);
        free(p);
        if (bad) return drop(m, b), no(m, "no memory", 0);
    } else if (vram(m, b, page, whole, kind == GSP_VRAM_SEEN)) return drop(m, b), -1;
    if (va ? ranges_take(&m->va, va, size) : !(va = gsp_va_take(m, size, align))) {
        if (va) no(m, "the addresses from 0x%llx are not free", va);
        return drop(m, b), -1;
    }
    b->va = va;
    if (!gsp_map(m, va, b->seg, b->nseg, kind == GSP_HOST)) return 0;
    ranges_give(&m->va, va, size), drop(m, b);
    return -1;
}
int gsp_mem_free(struct gsp_mem *m, struct gsp_buf *b)
{
    if (!b->size) return 0;
    if (gsp_unmap(m, b->va, b->size)) return -1; /* (then the card may still use it: it stays) */
    return ranges_give(&m->va, b->va, b->size), drop(m, b), 0;
}
u64 gsp_mem_held(struct gsp_mem *m) { return m->held; }
void gsp_mem_left(struct gsp_mem *m, u64 *left, u64 *all) { *left = m->s->vram.left, *all = m->s->all; }

/* an address space with nothing in it, but its first table */
static struct gsp_mem *space(struct gsp *g, struct store *s)
{
    struct gsp_mem *m = s ? calloc(1, sizeof *m) : 0;
    if (!m) return gsp_say(g, 0, "no memory"), m;
    m->g = g, m->b = gsp_bus(g), m->s = s, s->users++;
    /* all that a caller can ask for: not the first page, nor the firmware's own part */
    int bad = ranges_give(&m->va, PG, GSP_VA_ITS - PG) || ranges_give(&m->va, GSP_VA_ITS + GSP_VA_ITS_SIZE, (1ull << 57) - GSP_VA_ITS - GSP_VA_ITS_SIZE);
    if (bad) gsp_say(g, 0, "no memory");
    else if ((m->root = table(m, 0, 0, 0))) return m;
    return gsp_mem_close(m), (struct gsp_mem *)0;
}
struct gsp_mem *gsp_mem_beside(struct gsp_mem *m) { return space(m->g, m->s); }
struct gsp_mem *gsp_mem_open(struct gsp *g)
{
    const struct gsp_static *s = gsp_info(g);
    int bad = 0;
    if (!gsp_bus(g)->vram) return gsp_say(g, 0, "the card's memory (BAR1) cannot be reached"), (struct gsp_mem *)0;
    struct store *st = calloc(1, sizeof *st);
    if (!st) return gsp_say(g, 0, "no memory"), (struct gsp_mem *)0;
    for (u32 i = 0; i < s->nregions && i < 16; i++) {
        const struct gsp_fb_region *r = &s->region[i];
        u64 at = (r->base + BIG - 1) & ~(u64)(BIG - 1), end = (r->limit < gsp_vram(g) ? r->limit + 1 : gsp_vram(g)) & ~(u64)(BIG - 1);
        if (!r->reserved && !r->protected_ && end > at) bad |= ranges_give(&st->vram, at, end - at);
    }
    st->all = st->vram.left;
    if (!bad) return space(g, st);
    gsp_say(g, 0, "the firmware's list of the card's memory makes no sense");
    return free(st->vram.r), free(st), (struct gsp_mem *)0;
}
static void burn(struct gsp_mem *m, struct table *t)
{
    for (int i = 0; t && i < 512; i++) burn(m, t->sub[i]);
    if (t) t->next = m->gone, m->gone = t;
}
void gsp_mem_close(struct gsp_mem *m)
{
    struct store *s = m->s;
    struct table *root = m->root, *t;
    int last = !--s->users;
    if (root) burn(m, root);
    if (!last && root) forget(m); /* (the pages are for others now. If the card does not answer, they are nobody's) */
    while ((t = m->gone)) m->gone = t->next, free(t);
    for (struct pool *p; last && (p = s->pool);) s->pool = p->next, free(p);
    if (last) free(s->vram.r), free(s);
    free(m->va.r), free(m);
}
