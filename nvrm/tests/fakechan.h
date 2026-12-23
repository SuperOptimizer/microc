/* tests/fakechan.h - the channels of the card in fakecard.c, which this is a part of: what the firmware is asked for when
   they are made, and then the engines behind them. They read the ring, the commands and the launches as a card does, by
   the page tables; so what is not mapped, or was mapped elsewhere before, is found out. Of programs it knows two,
   t/vadd.cu's c[i] = a[i] + b[i] and *p = 1, and wants to see their code; the others are fake_runner's. */
enum { GR_RUNLIST = 3, METHODS = 0x5000, WARPS = 24, SMS = 2, TPCS = 5, GPCS = 3, LIVE = 26 /* SMs */, KNOWN = 12 };
/* the copy engines' runlists: the first two are the graphics engine's as well */
static const u32 copy_runlist[5] = {GR_RUNLIST, GR_RUNLIST, 7, 8, 9};
/* the sizes of the graphics engine's state, as the firmware says them: by its list's index */
static const struct { u32 at, size, align; } state_size[] = {
    {0, 0x123456, 0x1000}, {16, 0x5000, 0x1000}, {17, 0x3000, 0x100}, {18, 0x23000, 0x100}, {19, 0x220000, 0x20000}, {20, 0x11000, 0x1000}, {23, 0x80000, 0x1000}, {24, 0x14000, 0x1000},
    {1, 0x100, 0x100}, {21, 0x900000, 0x1000}, {22, 0x1000, 0x1000}
};
static const u8 state_at[KNOWN] = {0, 1, 16, 17, 18, 19, 20, 21, 22, 23, 24, 24}; /* by the buffer's number */

struct chan {
    int used, on, id, bound;
    u32 client, handle, group, runlist, engine, share;
    u64 ring, userd, instance, methods, methods_end, at[KNOWN], va[KNOWN];
    u32 entries, get, place, address, has;  /* which buffers it was told the place of, the address of; 1: compute, 2: copy */
    u32 cls[8], reg[8][0x800];
};

static u32 min32(u32 a, u32 b) { return a < b ? a : b; }
static int ours(struct fake *f, u64 at, u64 n)
{
    struct gsp_fb_region r[8] = {{0}};
    for (int i = parts(f, r); i--;) if (!r[i].reserved && !r[i].protected_ && at >= r[i].base && at + n - 1 <= r[i].limit) return 1;
    return complain(f, "0x%llx (0x%llx bytes) is not memory for us", at, n), 0;
}
/* the byte that the engines see at va; n: how many there are from there on. 0: none, and the channel is stopped */
static struct chan *busy; /* (whose work it is) */
static char *see(struct fake *f, u64 va, u64 *n)
{
    int host;
    u64 page, at = fake_look(f, va, &host, &page);
    if (at == ~0ull) return *n = 0, (char *)0;
    *n = page - (va & (page - 1));
    if (!host) return f->vram + at;
    if (*n > PG - at % PG) *n = PG - at % PG;
    return mem(f, at);
}
static void stopped(struct fake *f, struct chan *c, u32 error, u64 at)
{
    struct { struct gsp_rc r; u8 more[8]; } m = {{0}, {0}};
    m.r.engine = c->engine, m.r.channel = (u32)c->id, m.r.type = error, m.r.scope = 1, m.r.at_lo = (u32)at, m.r.at_hi = (u32)(at >> 32);
    say(f, EV_RC_TRIGGERED, 0, &m, sizeof m);
    for (int i = 0; i < f->nch; i++) if (&f->ch[i] == c || (c->group && f->ch[i].client == c->client && f->ch[i].group == c->group)) f->ch[i].on = 0; /* (the whole group) */
    f->stops++;
}
static int move(struct fake *f, u64 va, void *p, u64 n, int out) /* 0; or it stopped the channel */
{
    for (u64 k; n; n -= k, va += k, p = (char *)p + k) {
        char *q = see(f, va, &k);
        if (!q) return stopped(f, busy, 31, va), -1;
        if (k > n) k = n;
        memcpy(out ? q : p, out ? p : q, k);
    }
    return 0;
}

/* ---- as the firmware sees them ---- */
static struct chan *channel(struct fake *f, u32 client, u32 handle)
{
    for (int i = 0; i < f->nch; i++) if (f->ch[i].used && f->ch[i].client == client && f->ch[i].handle == handle) return &f->ch[i];
    return 0;
}
static u32 class_of(struct fake *f, u32 client, u32 handle)
{
    int i = find(f, client, handle);
    return i < 0 ? ~0u : f->obj[i].cls;
}
static int blank(struct fake *f, const char *what, u64 at, u64 n) /* memory of the card that nobody has used */
{
    if (!ours(f, at, n)) return 0;
    for (u64 i = 0; i < n; i++) if (f->vram[at + i]) return complain(f, "%s at 0x%llx is not empty", what, at), 0;
    return 1;
}
static u32 new_channel(struct fake *f, struct gsp_alloc *a, struct gsp_channel *p)
{
    struct chan *c = f->ch;
    u32 parent = class_of(f, a->client, a->parent), in_group = parent == 0xa06c, id = 5;
    static const int at[] = {offsetof(struct gsp_channel, ring), offsetof(struct gsp_channel, instance), offsetof(struct gsp_channel, userd), offsetof(struct gsp_channel, ramfc), offsetof(struct gsp_channel, methods), -1};
    if (a->size != sizeof *p) return 0x1f;
    words(f, "channel", p, sizeof *p, at);
    if (parent != 0xa06c && parent != 0x80) return 0x1f;
    if (in_group ? class_of(f, a->client, p->ctxshare) != 0x9067 || p->vaspace || p->engine : class_of(f, a->client, p->vaspace) != 0x90f1 || p->ctxshare || (p->engine != 1 && (p->engine < 9 || p->engine > 13))) return 0x1f;
    u32 list = in_group || p->engine == 1 ? GR_RUNLIST : copy_runlist[p->engine - 9];
    if (!p->entries || p->entries & (p->entries - 1) || !p->ring || p->ring % 8 || !(p->internal >> 2 & 3) || !(p->internal >> 4 & 3)) return 0x1f;
    if (p->instance.size != PG || p->ramfc.size != 512 || p->methods.size < METHODS || p->instance.at % PG || p->ramfc.at != p->instance.at || p->userd.at % (f->strict ? 512 : 256) || p->methods.at % PG
        || p->instance.space != 2 || p->ramfc.space != 2 || p->methods.space != 2 || p->userd.space != 2 || (p->internal & 3) > 2) return 0x1f;
    if (!blank(f, "a channel's state", p->instance.at, PG) || !blank(f, "USERD", p->userd.at, f->strict ? 512 : 32) || !blank(f, "the buffer for methods", p->methods.at, p->methods.size)) return 0x1f;
    const struct gsp_desc *d[3] = {&p->instance, &p->userd, &p->methods};
    for (int i = 0; i < 3; i++) for (int j = 0; j < i; j++) if (d[i]->at < d[j]->at + d[j]->size && d[j]->at < d[i]->at + d[i]->size) return complain(f, "a channel's parts are in one place"), 0x1f;
    if (f->fault == FAKE_NO_CHANNEL && in_group) return 0x51; /* no resources */
    while (c->used) if (++c == f->ch + f->nch) return 0x51;
    if (p->flags >> 21 & 1) id = (p->flags >> 12 & 511) * 8 + (p->flags >> 8 & 7);
    for (int i = 0; i < f->nch; i++) if (f->ch[i].used && f->ch[i].runlist == list && f->ch[i].id == (int)id) { if (p->flags >> 21 & 1) return 0x51; id += 2, i = -1; }
    memset(c, 0, sizeof *c);
    for (int i = 0; i < f->nch && in_group; i++) if (f->ch[i].used && f->ch[i].client == a->client && f->ch[i].group == a->parent) c->place = f->ch[i].place & 7, memcpy(c->at, f->ch[i].at, 3 * sizeof *c->at);
    c->used = 1, c->id = (int)id, c->client = a->client, c->handle = a->object, c->group = in_group ? a->parent : 0, c->runlist = list, c->engine = in_group ? 1 : p->engine, c->share = p->ctxshare;
    c->ring = p->ring, c->entries = p->entries, c->userd = p->userd.at, c->instance = p->instance.at, c->methods = p->methods.at, c->methods_end = p->methods.at + p->methods.size;
    memset(f->vram + p->instance.at, 0x5a, PG), memset(f->vram + p->methods.at, 0x5a, p->methods.size); /* (theirs now) */
    return 0;
}
static u32 new_object(struct fake *f, struct gsp_alloc *a) /* what may be under what */
{
    static const struct { u32 cls, parent; } t[] = {{0x80, 0}, {0x2080, 0x80}, {0x90f1, 0x80}, {0xa06c, 0x80}, {0x9067, 0xa06c}, {0xcec0, 0xca6f}, {0xcab5, 0xca6f}};
    u32 parent = class_of(f, a->client, a->parent), *p = (u32 *)(a + 1);
    struct chan *c;
    if (find(f, a->client, a->object) >= 0) return complain(f, "there is a 0x%x already", a->object), 0x1f;
    if (a->cls == 0xcec0 && f->fault == FAKE_NO_COMPUTE) return 0x51;
    if (a->cls == 0xca6f) return new_channel(f, a, (struct gsp_channel *)p);
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (t[i].cls == a->cls && t[i].parent != parent) return 0x1f;
    if (a->cls == 0xa06c && (a->size != sizeof(struct gsp_group) || p[3] != 1 || class_of(f, a->client, p[2]) != 0x90f1)) return 0x1f;
    if (a->cls == 0x9067 && (a->size != sizeof(struct gsp_ctxshare) || class_of(f, a->client, p[0]) != 0x90f1 || !(f->obj[find(f, a->client, p[0])].flags & 8))) return 0x1f; /* (there we have the tables) */
    if (a->cls != 0xcec0 && a->cls != 0xcab5) return 0;
    if (!(c = channel(f, a->client, a->parent))) return 0x57;
    if (a->cls == 0xcab5) { c->has |= 2; return 0; }
    if (c->engine != 1) return 0x22; /* not that engine's */
    for (int i = 0; i < f->nch && c->group; i++) if (f->ch[i].used && &f->ch[i] != c && f->ch[i].client == c->client && f->ch[i].has & 1 && f->ch[i].share == c->share) complain(f, "two channels for kernels have one context: they would take turns");
    if ((c->place & 5) != 5) return complain(f, "the compute engine is not told where its state goes"), 0x40;
    if (f->fault == FAKE_NO_GOLDEN) return 0x65; /* a timeout */
    if (!f->golden) {
        if ((c->place & 0xe05) != 0xe05 || (c->address & 0xa7d) != 0xa7d) return complain(f, "the golden image wants all of the state's buffers (0x%x, 0x%x)", c->place, c->address), 0x40;
        f->golden = 1;
        for (int i = 9; i < KNOWN; i++) f->common[i] = c->at[i];
    }
    c->has |= 1;
    return 0;
}
static u32 promote(struct fake *f, struct gsp_control *k, struct gsp_promote *p)
{
    struct chan *c = channel(f, p->of, p->object);
    u32 seen = 0;
    use(f, p->of);
    note(f, "promote: engine %u, client 0x%x (0x%x), object 0x%x, %u buffers", p->engine, p->of, p->client, p->object, p->n);
    if (!c || k->client != p->of || p->engine != 1 || p->n > 16) return 0x1f;
    for (u32 i = 0; i < 16; i++) {
        struct gsp_promoted *e = &p->e[i];
        if (i >= p->n) { if (e->at || e->va || e->size || e->id) complain(f, "more buffers than it says"); continue; }
        note(f, "  buffer %u: %s%s, 0x%llx bytes, as %u, initialize %u, not mapped %u", e->id, e->at ? "a place " : "", e->va ? "an address" : "", e->size, e->attr, e->initialize, e->unmapped);
        if (e->id >= KNOWN || seen >> e->id & 1 || (!e->at && !e->va)) return 0x1f;
        seen |= 1u << e->id;
        u64 need = 0, align = 0;
        for (size_t j = 0; j < sizeof state_size / sizeof *state_size; j++) if (state_size[j].at == state_at[e->id]) need = state_size[j].size, align = state_size[j].align;
        if (!e->id) need += 64 * PG;
        if (e->at) {
            if (e->size < need || e->attr != 4 || e->initialize != 1 || e->unmapped != !e->va) return complain(f, "buffer %u: 0x%llx bytes, not 0x%llx", e->id, e->size, need), 0x1f;
            if (e->at % align || e->size % (align > PG ? align : PG) || !ours(f, e->at, e->size)) return complain(f, "buffer %u at 0x%llx", e->id, e->at), 0x1f;
            if (c->place >> e->id & 1 && e->id < 3 && c->group) complain(f, "buffer %u has a place already", e->id);
            for (int j = 0; j < f->nch; j++) if (&f->ch[j] == c || (c->group && f->ch[j].used && f->ch[j].client == c->client && f->ch[j].group == c->group)) f->ch[j].place |= 1u << e->id, f->ch[j].at[e->id] = e->at; /* (the group has one state) */
        } else if (e->size || e->attr || e->initialize || e->unmapped) return complain(f, "buffer %u has an address and more", e->id), 0x1f;
        if (e->va) {
            int host, had = f->rooted;
            u64 page, first = c->at[e->id] ? c->at[e->id] : e->id >= 9 ? f->common[e->id] : 0;
            if (!c->group) f->rooted = 1; /* (the firmware's address space: the same tables) */
            for (u64 at = 0, x; at < need; at += page - ((e->va + at) & (page - 1))) {
                if ((x = fake_look(f, e->va + at, &host, &page)) == ~0ull || host) { complain(f, "buffer %u is not at 0x%llx", e->id, e->va + at), f->rooted = had; return 0x1f; }
                if (!at && f->strict && x % align) complain(f, "buffer %u at 0x%llx", e->id, x);
                if (!at && !first) first = x;
                if (x != first + at) complain(f, "buffer %u: at 0x%llx is 0x%llx, not 0x%llx", e->id, e->va + at, x, first + at);
            }
            if (e->id >= 3 && !f->common[e->id]) f->common[e->id] = first; /* (the golden image's: later the same) */
            else if (e->id >= 3 && f->common[e->id] != first) complain(f, "buffer %u is another one than before", e->id);
            f->rooted = had, c->address |= 1u << e->id, c->va[e->id] = e->va;
        }
    }
    return 0;
}
static u32 schedule(struct fake *f, struct gsp_control *k)
{
    const u8 *p = (u8 *)(k + 1);
    int n = 0;
    if (k->size != 2 || p[0] != 1 || p[1]) return 0x1f;
    for (int i = 0; i < f->nch; i++) {
        struct chan *c = &f->ch[i];
        if (!c->used || c->client != k->client || c->group != k->object) continue;
        if (c->has & 1 && (c->address & 0xe7d) != 0xe7d) return complain(f, "the compute engine is not told all addresses of its state (0x%x)", c->address), 0x40;
        c->on = 1, n++;
    }
    return n ? 0 : 0x40;
}
/* a control about them; -1: it is another one */
static long channels_control(struct fake *f, struct gsp_control *c, u32 cls)
{
    u32 *p = (u32 *)(c + 1);
    if (c->cmd == GSP_PROMOTE_CTX && cls == 0x2080 && c->size == sizeof(struct gsp_promote)) return promote(f, c, (struct gsp_promote *)p);
    if (c->cmd == GSP_SCHEDULE && cls == 0xa06c) return schedule(f, c);
    if (c->cmd == GSP_BIND && cls == 0xca6f && c->size == 4) {
        struct chan *h = channel(f, c->client, c->object);
        if (h->group || p[0] != h->engine) return 0x1f;
        return h->bound = 1, 0;
    }
    if (c->cmd == GSP_SCHEDULE_ONE && cls == 0xca6f && c->size == 2) {
        struct chan *h = channel(f, c->client, c->object);
        if (h->group || ((u8 *)p)[0] != 1 || ((u8 *)p)[1]) return 0x1f;
        if (!h->bound || !(h->has & 2)) return complain(f, "a channel is to run that has no engine"), 0x40;
        return h->on = 1, 0;
    }
    if (c->cmd == GSP_GET_TOKEN && cls == 0xca6f && c->size == 4) { p[0] = (u32)channel(f, c->client, c->object)->id; return 0; }
    if (cls != 0x2080) return -1;
    if (c->cmd == GSP_GET_ENGINES && c->size == sizeof(struct gsp_engines)) {
        struct gsp_engines *t = (struct gsp_engines *)p;
        if (t->base % 32) return 0x1f;
        static const char *name[2] = {"copy", "graphics"};
        if (f->many && t->base < 32) { t->n = 32, t->more = 1; for (u32 i = 0; i < 32; i++) t->e[i].data[2] = 100 + i, strcpy(t->e[i].name, "other"); return 0; }
        t->n = 6;
        for (u32 i = 0; i < 6; i++) t->e[i].data[2] = i == 1 ? 1 : i ? 8 + i : 9, t->e[i].data[3] = i == 1 ? GR_RUNLIST : copy_runlist[i ? i - 1 : 0], strcpy(t->e[i].name, name[i == 1]);
        return 0;
    }
    if (c->cmd == GSP_GET_SM_ORDER && c->size == sizeof(struct gsp_sm_order)) {
        struct gsp_sm_order *t = (struct gsp_sm_order *)p;
        t->v[0].sms = LIVE, t->v[0].tpcs = LIVE / SMS;
        return 0;
    }
    if (c->cmd == GSP_GET_PSTATE && c->size == 4) { p[0] = 1 << 2; return 0; }
    if (c->cmd == GSP_GET_GR_INFO && c->size == sizeof(struct gsp_gr_info)) {
        struct gsp_gr_info *t = (struct gsp_gr_info *)p;
        for (u32 i = 0; i < 58; i++) t->v[0][i].index = i;
        t->v[0][0xc].data = 0xa04, t->v[0][0xd].data = WARPS, t->v[0][0x14].data = GPCS, t->v[0][0x17].data = TPCS, t->v[0][0x20].data = SMS, t->v[0][0x2c].data = 64;
        return 0;
    }
    if (c->cmd == GSP_GET_CTX_INFO && c->size == sizeof(struct gsp_ctx_info)) {
        struct gsp_ctx_info *t = (struct gsp_ctx_info *)p;
        for (size_t i = 0; i < sizeof state_size / sizeof *state_size; i++) t->v[0][state_size[i].at].size = state_size[i].size, t->v[0][state_size[i].at].align = state_size[i].align;
        if (f->fault == FAKE_NO_STATE) t->v[0][19].size = ~0u;
        return 0;
    }
    if (c->cmd == GSP_GET_METHODS_SIZE && c->size == 4) { p[0] = METHODS; return 0; }
    return -1;
}
static void gone(struct fake *f, u32 client, u32 handle) /* the channel of that number, and all that is under an object */
{
    struct chan *c = channel(f, client, handle);
    if (c) c->used = c->on = 0, f->freed = 1;
    if (class_of(f, client, handle) == 0x90f1 && space(f, client) >= 0) complain(f, "an address space is freed that the card uses");
    for (int i = find(f, client, handle); i >= 0; i = -1) f->obj[i] = f->obj[--f->nobj];
    for (int i = 0; i < f->nobj; i++) if (f->obj[i].client == client && f->obj[i].parent == handle && f->obj[i].handle != handle) gone(f, client, f->obj[i].handle), i = -1;
}

/* ---- the engines ---- */
static u64 bits(const u32 *q, int hi, int lo)
{
    u64 v = 0;
    for (int b = hi; b >= lo; b--) v = v << 1 | (q[b / 32] >> b % 32 & 1);
    return v;
}
static int launch(struct fake *f, struct chan *c, u64 at, u64 *next)
{
    u32 q[96], bank[0x1400 / 4] = {0}, code[96] = {0};
    *next = 0;
    if (move(f, at, q, sizeof q, 0)) return -1;
    if (bits(q, 471, 468) != 5 || bits(q, 153, 151) != 2 || bits(q, 455, 448) != 0xa4) return stopped(f, c, 13, at), -1;
    u64 prog = bits(q, 1076, 1056) << 36 | bits(q, 1055, 1024) << 4, cb = bits(q, 1394, 1376) << 38 | bits(q, 1375, 1344) << 6;
    u32 n = (u32)bits(q, 1407, 1395) * 16, block[3] = {(u32)bits(q, 1103, 1088), (u32)bits(q, 1119, 1104), (u32)bits(q, 1127, 1120)}, grid[3] = {(u32)bits(q, 1279, 1248), (u32)bits(q, 1295, 1280), (u32)bits(q, 1327, 1312)};
    if ((bits(q, 1936, 1920) << 40 | bits(q, 1919, 1888) << 8) != (prog & ~255ull)) complain(f, "the program is at 0x%llx, but fetched elsewhere", prog);
    if (!bits(q, 1856, 1856) || !bits(q, 1859, 1859) || n > sizeof bank || n < 0x388) complain(f, "constant bank 0: %u bytes", n);
    if (bits(q, 1136, 1128) > 256 || bits(q, 1141, 1137) != 1) complain(f, "a program with %llu registers", bits(q, 1136, 1128));
    if (bits(q, 1162, 1152) * 128 < 0x400 || (bits(q, 1168, 1163) - 1) * 4096 < bits(q, 1162, 1152) * 128 || bits(q, 1180, 1175) < bits(q, 1168, 1163) || bits(q, 1174, 1169) < bits(q, 1180, 1175)) complain(f, "%llu bytes of shared memory", bits(q, 1162, 1152) * 128);
    /* local memory: what a thread has, for all threads, has to be there */
    u64 local = bits(q, 1215, 1200) << 4, tpc = (u64)c->reg[1][0x2e4 / 4] << 32 | c->reg[1][0x2e8 / 4], lm = (u64)c->reg[1][0x790 / 4] << 32 | c->reg[1][0x794 / 4], k;
    if (local < 0x240 || local * 32 * WARPS * SMS > tpc || tpc & 0x7fff || tpc > local * 64 * WARPS * SMS) complain(f, "%llu bytes of local memory a thread, %llu a TPC", local, tpc);
    if (!see(f, lm, &k) || !see(f, lm + tpc * (LIVE / SMS) - 1, &k)) return stopped(f, c, 31, lm), -1;
    if (move(f, cb, bank, min32(n, sizeof bank), 0) || move(f, prog, code, sizeof code, 0)) return -1;
    int kind = -1;
    for (int i = 0; i < f->nprog && kind < 0; i++) if (!memcmp(code, f->prog[i].code, f->prog[i].size)) kind = f->prog[i].kind; /* (the end of the first is another's start) */
    if (kind < 0 && !f->run) return stopped(f, c, 13, prog), -1; /* (no such instruction) */
    if (bank[188] != c->reg[1][0x2a4 / 4] || bank[189] != c->reg[1][0x2a0 / 4] || bank[190] != c->reg[1][0x7b4 / 4] || bank[191] != c->reg[1][0x7b0 / 4] || !bank[189] || !bank[191] || bank[189] == bank[191]) complain(f, "the windows are not the same");
    if (memcmp(bank + 216, block, 12) || memcmp(bank + 220, grid, 12) || bank[223] != 0xfffdc0) complain(f, "bank 0 says another grid");
    /* the program */
    u64 p[3], total = (u64)grid[0] * grid[1] * grid[2] * block[0] * block[1] * block[2];
    memcpy(p, bank + 224, sizeof p);
    u32 count = kind == FAKE_VADD ? bank[230] : 0, one = 1;
    if (kind == FAKE_VADD && (n < 0x39c || bits(q, 1136, 1128) != 16 || bits(q, 1085, 1077) != sizeof code >> 8)) complain(f, "not how vadd is to be started");
    if (kind == FAKE_EMPTY && p[0] && move(f, p[0], &one, 4, 1)) return -1;
    for (int i = 0; i < KNOWN; i++) if (c->address >> i & 1) { /* (the engine's state is still where it was) */
        int host;
        u64 page, x = fake_look(f, c->va[i], &host, &page);
        if (x != (i < 3 ? c->at[i] : f->common[i])) complain(f, "buffer %d of the engine's state is at 0x%llx, not 0x%llx", i, x, i < 3 ? c->at[i] : f->common[i]);
    }
    f->launches++;
    if (kind < 0) {
        struct fake_launch l = {prog, bank, n, (u32)bits(q, 1162, 1152) * 128, {grid[0], grid[1], grid[2]}, {block[0], block[1], block[2]}};
        u64 bad = 0;
        for (int i = 1; i < 8; i++) if (bits(q, 1856 + i * 4, 1856 + i * 4)) { /* its other banks: are they there? */
            u64 b = bits(q, 1394 + i * 64, 1376 + i * 64) << 38 | bits(q, 1375 + i * 64, 1344 + i * 64) << 6, size = bits(q, 1407 + i * 64, 1395 + i * 64) * 16;
            if (!size || !see(f, b, &k) || !see(f, b + size - 1, &k)) return stopped(f, c, 31, b), -1;
        }
        u32 e = f->run(f->run_arg, &l, &bad);
        if (e) return stopped(f, c, e, bad), -1;
    }
    for (u64 i = 0; i < min32(count, total > ~0u ? ~0u : (u32)total); i++) { /* (its index is the x one only) */
        float v[2];
        if (i >= (u64)grid[0] * block[0]) break;
        if (move(f, p[0] + 4 * i, v, 4, 0) || move(f, p[1] + 4 * i, v + 1, 4, 0)) return -1;
        v[0] += v[1];
        if (move(f, p[2] + 4 * i, v, 4, 1)) return -1;
    }
    for (int i = 0; i < 2; i++) { /* the numbers that it writes when it is done: 64 bits, or one of 64 and the time */
        int b = i * 16, w = i * 288;
        u64 to = bits(q, 536 + w, 480 + w), v[2] = {bits(q, 607 + w, 544 + w), ++f->time};
        if (!bits(q, 288 + b, 288 + b)) continue;
        u32 size = (u32)bits(q, 290 + b, 289 + b);
        if (!bits(q, 291 + b, 291 + b) || (size != 2 && size) || to % (size ? 8 : 16)) complain(f, "a launch's end is told to 0x%llx, as %u", to, size);
        if (move(f, to, v, size ? 8 : 16, 1)) return -1;
    }
    if (bits(q, 336, 336)) { /* the launch after it */
        if (bits(q, 339, 337) != 1) complain(f, "what is to be done after a launch is %llu", bits(q, 339, 337));
        *next = bits(q, 415, 384) << 8;
    }
    return 0;
}
static int launches(struct fake *f, struct chan *c)
{
    u64 at = (u64)c->reg[1][0x2b4 / 4] << 8;
    if (c->reg[1][0x2c0 / 4] != 9) return complain(f, "a launch of the kind %u", c->reg[1][0x2c0 / 4]), -1;
    for (int n = 0; at; n++) if (n > 100000) return complain(f, "launches without an end"), -1; else if (launch(f, c, at, &at)) return -1;
    return 0;
}
static int copy(struct fake *f, struct chan *c)
{
    u32 *r = c->reg[4], how = r[0x300 / 4], n = r[0x418 / 4];
    u64 from = (u64)r[0x400 / 4] << 32 | r[0x404 / 4], to = (u64)r[0x408 / 4] << 32 | r[0x40c / 4];
    if (how & 3) {
        static u8 t[1 << 16];
        if (f->dry) f->dry_mb += n >> 20, n = 0;
        if ((how & 3) != 2 || (how >> 7 & 3) != 3) complain(f, "a copy of the kind 0x%x", how);
        for (u32 k; n; n -= k, from += k, to += k) if (k = min32(n, sizeof t), move(f, from, t, k, 0) || move(f, to, t, k, 1)) return -1;
        f->copies++;
    }
    if (how >> 3 & 1) {
        if (!(how & 4)) complain(f, "it says that it is done before it is");
        return move(f, (u64)r[0x240 / 4] << 32 | r[0x244 / 4], &r[0x248 / 4], 4, 1);
    }
    return 0;
}
static int method(struct fake *f, struct chan *c, u32 to, u32 at, u32 v) /* 0; 1: it has to wait; -1: it was stopped */
{
    static const u32 compute[] = {0x7b0, 0x7b4, 0x2a0, 0x2a4, 0x790, 0x794, 0x2e4, 0x2e8, 0x2ec, 0x1528, 0x1698, 0x2b4, 0x2c0, 0x110, 0}, copies[] = {0x400, 0x404, 0x408, 0x40c, 0x418, 0x240, 0x244, 0x248, 0x300, 0};
    if (!at) {
        if (v != (to == 1 ? 0xcec0u : 0xcab5u) || (to != 1 && to != 4) || !(c->has & (to == 1 ? 1 : 2))) return complain(f, "class 0x%x on subchannel %u", v, to), stopped(f, c, 69, 0), -1;
        c->cls[to] = v;
        return 0;
    }
    if (at < 0x100) { /* the host's */
        u32 *r = c->reg[0];
        r[at / 4] = v;
        if (at == 0x6c) {
            u64 va = (u64)r[0x60 / 4] << 32 | r[0x5c / 4], want = (u64)r[0x68 / 4] << 32 | r[0x64 / 4], now;
            int wide = v >> 24 & 1, time = v >> 25 & 1;
            if (va >> 57 || va % (time ? 16 : wide ? 8 : 4) || (!wide && want >> 32)) complain(f, "a semaphore at 0x%llx, 0x%x", va, v);
            if ((v & 7) == 1) { u64 t[2] = {want, ++f->time}; if (!(v >> 20 & 1) && !time) complain(f, "it does not wait for the engine"); return move(f, va, t, time ? 16 : wide ? 8 : 4, 1); }
            if ((v & 7) != 2) return complain(f, "semaphore 0x%x", v), -1;
            now = 0;
            if (move(f, va, &now, wide ? 8 : 4, 0)) return -1;
            if (now < want) return f->waits++, 1;
        } else if (at != 0x20 /* an interrupt */ && (at < 0x5c || at > 0x68)) complain(f, "method 0x%x of the host", at);
        return 0;
    }
    const u32 *t = to == 1 ? compute : copies;
    if (!c->cls[to]) return complain(f, "subchannel %u has no engine", to), stopped(f, c, 69, 0), -1;
    while (*t && *t != at) t++;
    if (!*t) complain(f, "method 0x%x of class 0x%x", at, c->cls[to]);
    c->reg[to][at / 4] = v;
    return to == 1 && at == 0x2c0 ? launches(f, c) : to == 4 && at == 0x300 ? copy(f, c) : 0;
}
static int entry_done(struct fake *f, struct chan *c, u64 e) /* 0; 1: it has to wait; -1 */
{
    static u32 w[1 << 15];
    u64 va = e & 0xfffffffffcull;
    u32 n = (u32)(e >> 42) & 0x1fffff;
    if (e & 3 || e >> 63 || !(e >> 41 & 1) || e >> 40 & 1 || !n || n > sizeof w / 4) return complain(f, "an entry 0x%llx", e), stopped(f, c, 32, 0), -1;
    if (move(f, va, w, n * 4ull, 0)) return -1;
    for (u32 i = c->reg[0][0x7ff]; i < n;) { /* (from where it had to wait) */
        u32 h = w[i], k = h >> 16 & 0x1fff;
        if (h >> 29 != 1 || !k || i + 1 + k > n) return complain(f, "0x%x in the commands", h), stopped(f, c, 32, 0), -1;
        for (u32 j = 0; j < k; j++) {
            int r = method(f, c, h >> 13 & 7, (h & 0xfff) * 4 + 4 * j, w[i + 1 + j]);
            if (r == 1 && c->reg[0][0x7ff] != i) c->reg[0][0x7ff] = i, f->moved = 1; /* (what it did until here another one may wait for) */
            if (r) return r;
        }
        i += 1 + k;
    }
    c->reg[0][0x7ff] = 0;
    return 0;
}
static void work(struct fake *f) /* all that can be done now, or with "slow" one entry */
{
    int more = 1, left = f->slow ? 1 : f->foreign ? 4 : 1 << 30; /* (other processes can go on giving it more) */
    if (f->fault == FAKE_HANGS) return;
    while (more) {
        more = 0;
        for (int i = f->nch - 1; i >= 0 && left; i--) { /* (the later channel first: nobody said that they take turns) */
            struct chan *c = busy = &f->ch[i];
            u32 put;
            u64 e;
            if (!c->used || !c->on || !c->reg[0][0x7fe]) continue;
            use(f, c->client);
            memcpy(&put, f->vram + c->userd + 0x8c, 4);
            if (put >= c->entries) { complain(f, "the ring's end is at %u of %u", put, c->entries), stopped(f, c, 32, 0); continue; }
            if (put == c->get) { c->reg[0][0x7fe] = 0; continue; }
            int host;
            u64 page, at = fake_look(f, c->ring + 8 * c->get, &host, &page);
            if (!host && (at / PG == c->instance / PG || at / 512 == c->userd / 512 || (at >= c->methods && at < c->methods_end))) complain(f, "the ring is where something else is");
            if (move(f, c->ring + 8 * c->get, &e, 8, 0) || entry_done(f, c, e)) continue;
            c->get = (c->get + 1) % c->entries, more = 1, left--;
        }
        more |= f->moved, f->moved = 0;
        if (!left) break;
    }
}
static void doorbell(struct fake *f, u32 v)
{
    f->bells++;
    if (!(v >> 30 & 1) || v >> 31 || v >> 12 & 15) complain(f, "the doorbell 0x%x", v);
    for (int i = 0; i < f->nch; i++) {
        struct chan *c = &f->ch[i];
        if (!c->used || c->id != (int)(v & 0xfff) || c->runlist != (v >> 16 & 127)) continue;
        if (!c->on && !f->stops) complain(f, "the doorbell of a channel that does not run");
        c->reg[0][0x7fe] = 1; /* (it looks) */
        if (!f->slow) work(f);
        return;
    }
    complain(f, "the doorbell of channel %u of runlist %u", v & 0xfff, v >> 16 & 127);
}
