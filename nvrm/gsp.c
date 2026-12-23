/* gsp.c - see gsp.h. What happens, on a GB20x (the steps are those of NVIDIA's open-gpu-kernel-modules, kernel_gsp_gh100.c
   and kern_fsp_gh100.c, and of tinygrad's NV back end):
     the card's own boot ends (the FSP, its security processor, says so in a register);
     in memory: the firmware image with three levels of page lists, its signature, its bootloader and a description of
     all that (gsp_wpr); two queues of messages; buffers for logs; and the first two messages;
     the FSP gets a message with the hash, key and signature of a small program (the FMC) and where it is; it checks it
     and starts it on the GSP; that one sets a part of the card's memory aside that nobody else can reach, checks the
     firmware, copies it there and starts it;
     the firmware reads the first two messages, brings the card up, and says that it is done. From then on a message
     (alloc, control, free) is what the ioctl of the same name is to the kernel driver.
   Everything that the card reads is in system memory. */
#define _GNU_SOURCE
#include "gsp.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef gsp_u8 u8;
typedef gsp_u32 u32;
typedef gsp_u64 u64;

/* registers (src/common/inc/swref/published: dev_boot.h, dev_fb.h, dev_gc6_island.h, dev_therm.h, dev_gsp.h,
   dev_falcon_v4.h, dev_riscv_pri.h, dev_fsp_pri.h, dev_bus.h, dev_vm.h) */
enum {
    PMC_BOOT_0 = 0x0, PMC_BOOT_42 = 0xa00,
    WPR2_ADDR_HI = 0x1fa828,             /* not 0: firmware is, or was, in its part of the memory */
    VRAM_MB = 0x1183a4,                  /* NV_PGC6_AON_SECURE_SCRATCH_GROUP_42 */
    THERM_SCRATCH = 0xad00bc,            /* 0xff: the FSP is up */
    GSP_MAILBOX0 = 0x110040, GSP_MAILBOX1 = 0x110044, GSP_HWCFG2 = 0x1100f4, GSP_CPUCTL = 0x111388,
    GSP_QUEUE_HEAD = 0x110c00,
    FSP_EMEMC = 0x8f2ac0, FSP_EMEMD = 0x8f2ac4, FSP_QUEUE_HEAD = 0x8f2c00, FSP_QUEUE_TAIL = 0x8f2c04,
    FSP_MSGQ_HEAD = 0x8f2c80, FSP_MSGQ_TAIL = 0x8f2c84, FSP_SCRATCH = 0x8f0320,
    BAR1_BLOCK = 0x1704, FUNC_BAR1_BLOCK = 0xb80f60
};
#define LOCKDOWN (1u << 13)              /* in GSP_HWCFG2: the FMC still has the GSP to itself */
#define HALTED (1u << 4)                 /* in GSP_CPUCTL */

enum { PG = 4096, QUEUE = 0x40000, QHEAD = PG, RECORD = 16 * PG, HEADS = sizeof(struct gsp_elem) + sizeof(struct gsp_rpc),
       LOGS = 5, LOG = 0x10000 };

/* What differs from one version of the firmware to the next. */
static const struct version { char name[12]; u32 system, small_heap; } versions[] = {
    {"570.144", 928, 0x220000}, {"570.190", 936, 0x230000}
};

struct mem { void *p; size_t size; u64 *page; };
struct gsp {
    struct gsp_bus b;
    const struct version *v;
    char chip[8], why[256];
    int dead, up, nmem;
    struct mem mem[16];
    u64 vram, wpr, libos, args, fmc;     /* where the card sees gsp_wpr, the regions, the queues' description, the FMC */
    struct gsp_fmc_args *fmc_args;
    u64 fmc_args_at;
    struct gsp_cot cot;
    volatile struct gsp_queue *cmd, *stat;
    volatile u32 *cmd_read, *stat_read;  /* how far the GSP has read of the commands, and we of what it says */
    u32 cmd_seq, stat_seq;
    char *logs;                          /* what the firmware writes for its makers */
    u64 t0, t;                           /* when the start began, and its last step ended */
    int trouble;                         /* it was far enough for the card's state to say something */
    struct gsp_static info;
    struct gsp_rc rc[64];                /* the channels that were stopped: the first is always there, of the others the last */
    unsigned stopped;
    u64 out[RECORD / 8], in[RECORD / 8]; /* a record being put together, and the last one received */
};

#define FENCE() __sync_synchronize()
static u32 rd(struct gsp *g, u32 r) { return g->b.rd(g->b.at, r); }
static void wr(struct gsp *g, u32 r, u32 v) { g->b.wr(g->b.at, r, v); }

/* why it went wrong, the first time; -1 */
static int fail(struct gsp *g, const char *f, ...)
{
    va_list a;
    if (!g->dead) va_start(a, f), vsnprintf(g->why, sizeof g->why, f, a), va_end(a);
    g->dead = 1;
    return -1;
}
int gsp_say(struct gsp *g, int dead, const char *f, ...)
{
    va_list a;
    if (!g->dead) va_start(a, f), vsnprintf(g->why, sizeof g->why, f, a), va_end(a);
    g->dead |= dead;
    return -1;
}
/* polling with a limit: for (struct poll p = begin(g, us); !done; ) if (!more(g, &p)) return fail(...) */
struct poll { u64 end; int last; };
static struct poll begin(struct gsp *g, u64 us)
{
    struct poll p = {g->b.now(g->b.at) + us, 0};
    return p;
}
static int more(struct gsp *g, struct poll *p) /* (one more look after the time is up: we may have been away) */
{
    if (p->last) return 0;
    p->last = g->b.now(g->b.at) >= p->end;
    g->b.wait(g->b.at, 50);
    FENCE();
    return 1;
}

/* ---- for whoever looks for a fault ---- */
static void note(const struct gsp_bus *b, const char *f, ...)
{
    char t[256];
    va_list a;
    if (!b->note) return;
    va_start(a, f), vsnprintf(t, sizeof t, f, a), va_end(a);
    b->note(b->at, t);
}
static void step(struct gsp *g, const char *what)
{
    u64 t = g->b.now(g->b.at);
    note(&g->b, "%8.1f ms  %s", (double)(t - g->t) / 1000, what);
    g->t = t;
}
void gsp_look(const struct gsp_bus *b)
{
    static const struct { const char *name; u32 at; } r[] = {
        {"BOOT_0", PMC_BOOT_0}, {"BOOT_42", PMC_BOOT_42}, {"boot (0xff: done)", THERM_SCRATCH}, {"memory, MB", VRAM_MB}, {"WPR2 end", WPR2_ADDR_HI},
        {"FSP scratch 0", FSP_SCRATCH}, {"FSP scratch 1", FSP_SCRATCH + 4}, {"FSP scratch 2", FSP_SCRATCH + 8}, {"FSP scratch 3", FSP_SCRATCH + 12},
        {"FSP queue head", FSP_QUEUE_HEAD}, {"FSP queue tail", FSP_QUEUE_TAIL}, {"FSP answers head", FSP_MSGQ_HEAD}, {"FSP answers tail", FSP_MSGQ_TAIL},
        {"GSP HWCFG2", GSP_HWCFG2}, {"GSP CPUCTL", GSP_CPUCTL}, {"GSP mailbox 0", GSP_MAILBOX0}, {"GSP mailbox 1", GSP_MAILBOX1}
    };
    note(b, "%04x:%02x:%02x.%x is %08x, subsystem %08x, revision %02x; command and status %08x", b->domain, b->bus, b->dev, b->fn,
         b->cfg(b->at, 0, 4), b->cfg(b->at, 0x2c, 4), b->cfg(b->at, 8, 1), b->cfg(b->at, 4, 4));
    for (size_t i = 0; i < sizeof r / sizeof *r; i++) note(b, "%-18s %06x: %08x", r[i].name, r[i].at, b->rd(b->at, r[i].at));
}
static const char *const log_name[LOGS] = {"LOGINIT", "LOGINTR", "LOGRM", "LOGMNOC", "LOGKRNL"};
static void trouble(struct gsp *g) /* before the reset takes it all away */
{
    char path[512];
    const char *dir = getenv("NVRM_GSP_LOG");
    if (!g->b.note) return;
    note(&g->b, "%.1f ms after the start: %s", (double)(g->b.now(g->b.at) - g->t0) / 1000, g->why);
    gsp_look(&g->b);
    if (!g->stat) return;
    note(&g->b, "messages: %u sent, the next goes to %u, it has read up to %u; %u received, it writes at %u", g->cmd_seq, g->cmd->write, g->cmd_read ? *g->cmd_read : 0, g->stat_seq, g->stat->write);
    for (int i = 0; g->logs && i < LOGS; i++) {
        const char *l = g->logs + i * LOG;
        u64 n;
        memcpy(&n, l, 8);
        note(&g->b, "%s: %llu words", log_name[i], n);
        if (!n || !dir || !*dir) continue; /* (what they mean, NVIDIA's tools know) */
        snprintf(path, sizeof path, "%.480s/%s.bin", dir, log_name[i]);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (fd < 0 || write(fd, l, LOG) != LOG) note(&g->b, "%.200s: %s", path, strerror(errno));
        if (fd >= 0) close(fd);
    }
}

/* ---- memory for the card ---- */
static struct mem *dma(struct gsp *g, size_t size, int together)
{
    struct mem *m = &g->mem[g->nmem];
    char why[256] = "";
    if (g->nmem == (int)(sizeof g->mem / sizeof *g->mem)) return fail(g, "too many pieces of memory"), (struct mem *)0;
    m->size = (size + PG - 1) & ~(size_t)(PG - 1);
    m->page = calloc(m->size / PG, sizeof *m->page);
    m->p = m->page ? g->b.dma(g->b.at, m->size, together, m->page, why) : 0;
    if (!m->p) return free(m->page), m->page = 0, fail(g, "%zu KB of memory for the card: %s", m->size >> 10, why), (struct mem *)0;
    g->nmem++;
    return m;
}

/* ---- the firmware's files ---- */
static int need(struct gsp *g, int fd, void *p, size_t n, u64 at, const char *what)
{
    for (size_t k = 0; k < n;) {
        ssize_t r = pread(fd, (char *)p + k, n - k, (off_t)(at + k));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return fail(g, "%s: %s", what, r ? strerror(errno) : "it ends too early");
        k += (size_t)r;
    }
    return 0;
}
/* a section of an ELF file of either class: 1 and where; 0: it has none of that name; -1 */
static int section(struct gsp *g, int fd, const char *name, u64 *at, u64 *size)
{
    u8 h[64];
    u32 n, str, one;
    u64 tab, s[2][2] = {{0}};
    if (need(g, fd, h, 52, 0, "the file")) return -1;
    if (memcmp(h, "\177ELF", 4) || (h[4] != 1 && h[4] != 2) || h[5] != 1) return fail(g, "not an ELF file");
    int c64 = h[4] == 2;
    if (c64 && need(g, fd, h, 64, 0, "the file")) return -1;
    tab = 0, memcpy(&tab, h + (c64 ? 0x28 : 0x20), c64 ? 8 : 4);
    n = h[c64 ? 0x3c : 0x30] | h[c64 ? 0x3d : 0x31] << 8, str = h[c64 ? 0x3e : 0x32] | h[c64 ? 0x3f : 0x33] << 8;
    one = c64 ? 64 : 40;
    if (str >= n) return fail(g, "an ELF file without names of sections");
    for (u32 i = 0; i <= n; i++) { /* (first the one with the names) */
        u32 k = i ? i - 1 : str, nm;
        char t[64] = "";
        if (need(g, fd, h, one, tab + (u64)k * one, "a section")) return -1;
        memset(s[1], 0, sizeof s[1]);
        memcpy(&nm, h, 4), memcpy(&s[1][0], h + (c64 ? 0x18 : 0x10), c64 ? 8 : 4), memcpy(&s[1][1], h + (c64 ? 0x20 : 0x14), c64 ? 8 : 4);
        if (!i) { memcpy(s[0], s[1], sizeof s[0]); continue; }
        if (nm >= s[0][1]) continue;
        size_t l = s[0][1] - nm < sizeof t - 1 ? (size_t)(s[0][1] - nm) : sizeof t - 1;
        if (need(g, fd, t, l, s[0][0] + nm, "a section's name")) return -1;
        if (!strcmp(t, name)) return *at = s[1][0], *size = s[1][1], 1;
    }
    return 0;
}
static int must(struct gsp *g, int fd, const char *file, const char *name, u64 *at, u64 *size, u64 most)
{
    int r = section(g, fd, name, at, size);
    if (!r) return fail(g, "%s: it has no section %s", file, name);
    if (r > 0 && (!*size || *size > most)) return fail(g, "%s: section %s of %llu bytes", file, name, *size);
    return r < 0 ? -1 : 0;
}
static int file(const char *dir, const char *sub, const char *what, const char *version, char *path, int n)
{
    int fd;
    snprintf(path, (size_t)n, "%s/%s-%s.bin", dir, what, version);
    if ((fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) return fd;
    snprintf(path, (size_t)n, "%s/%s/gsp/%s-%s.bin", dir, sub, what, version);
    return open(path, O_RDONLY | O_CLOEXEC);
}
static void put(u32 w[2], u64 v) { w[0] = (u32)v, w[1] = (u32)(v >> 32); }

/* the firmware itself: its pages anywhere, and three levels of lists of them before it (the first list has one entry) */
static int load_image(struct gsp *g, int fd, const char *path, struct gsp_wpr *w)
{
    char ver[16] = "", sig[32];
    u64 at, size, n[4], first[4] = {0};
    struct mem *m;
    if (must(g, fd, path, ".fwversion", &at, &size, sizeof ver - 1) || need(g, fd, ver, size, at, path)) return -1;
    if (strcmp(ver, g->v->name)) return fail(g, "%s: it is version %s", path, ver);
    snprintf(sig, sizeof sig, ".fwsignature_%s", "gb20x");
    if (must(g, fd, path, sig, &at, &size, PG)) return -1;
    if (!(m = dma(g, size, 1)) || need(g, fd, m->p, size, at, path)) return -1;
    w->sig = m->page[0], w->sig_size = size;
    if (must(g, fd, path, ".fwimage", &at, &size, 256ull << 20)) return -1;
    n[3] = (size + PG - 1) / PG;
    for (int i = 2; i >= 0; i--) n[i] = (n[i + 1] + 511) / 512;
    for (int i = 1; i < 4; i++) first[i] = first[i - 1] + n[i - 1];
    if (!(m = dma(g, (size_t)(first[3] + n[3]) * PG, 0))) return -1;
    for (int i = 0; i < 3; i++) memcpy((char *)m->p + first[i] * PG, m->page + first[i + 1], (size_t)n[i + 1] * 8);
    if (need(g, fd, (char *)m->p + first[3] * PG, size, at, path)) return -1;
    w->image = m->page[0], w->image_size = size;
    return 0;
}
static int load_boot(struct gsp *g, int fd, const char *path, struct gsp_wpr *w)
{
    struct gsp_bin h;
    struct gsp_ucode u;
    struct mem *m;
    if (need(g, fd, &h, sizeof h, 0, path) || need(g, fd, &u, sizeof u, h.desc_at, path)) return -1;
    if (h.magic != 0x10de || !h.data_size || h.data_size > 2u << 20) return fail(g, "%s: not a bootloader", path);
    if (u.code >= h.data_size || u.data >= h.data_size || u.manifest >= h.data_size) return fail(g, "%s: its parts are not in it", path);
    if (!(m = dma(g, h.data_size, 1)) || need(g, fd, m->p, h.data_size, h.data_at, path)) return -1;
    w->boot = m->page[0], w->boot_size = h.data_size;
    w->boot_code = u.code, w->boot_data = u.data, w->boot_manifest = u.manifest;
    return 0;
}
static int load_fmc(struct gsp *g, int fd, const char *path)
{
    static const struct { const char *name; int at; u64 most; } part[] = {
        {"hash", offsetof(struct gsp_cot, hash), 48}, {"publickey", offsetof(struct gsp_cot, key), 384}, {"signature", offsetof(struct gsp_cot, sig), 384}
    };
    u64 at, size;
    struct mem *m;
    for (int i = 0; i < 3; i++)
        if (must(g, fd, path, part[i].name, &at, &size, part[i].most) || need(g, fd, (char *)&g->cot + part[i].at, size, at, path)) return -1;
    if (must(g, fd, path, "image", &at, &size, 2u << 20) || !(m = dma(g, size, 1)) || need(g, fd, m->p, size, at, path)) return -1;
    g->fmc = m->page[0];
    return 0;
}
static int load(struct gsp *g, const char *dir)
{
    static int (*const part[])(struct gsp *, int, const char *, struct gsp_wpr *) = {load_image, load_boot};
    static const char *const name[] = {"gsp", "bootloader", "fmc"}, *const sub[] = {"ga102", "gb202", "gb202"};
    char path[512];
    int fd = -1;
    struct mem *m;
    for (size_t i = 0; i < sizeof versions / sizeof *versions && fd < 0; i++) g->v = &versions[i], fd = file(dir, sub[0], name[0], g->v->name, path, sizeof path);
    if (fd < 0) return fail(g, "no firmware (gsp-%s.bin or gsp-%s.bin) in %.150s", versions[0].name, versions[1].name, dir);
    if (!(m = dma(g, sizeof(struct gsp_wpr), 1))) return close(fd), -1;
    struct gsp_wpr *w = m->p;
    g->wpr = m->page[0];
    for (int i = 0; i < 3; i++) {
        if (i && (fd = file(dir, sub[i], name[i], g->v->name, path, sizeof path)) < 0) return fail(g, "%.200s: %s", path, strerror(errno));
        int r = i < 2 ? part[i](g, fd, path, w) : load_fmc(g, fd, path);
        close(fd);
        if (r) return -1;
    }
    /* How much of the memory's end it takes; where exactly is for the FMC to say. The heap (kgspCalculateFwHeapSize):
       the GSP's system, the resource manager, a part for each GB, and 2048 channels. */
    w->magic = GSP_WPR_MAGIC, w->revision = 1;
    w->heap = (22ull + 14 + 96 + (((g->vram + (1u << 30) - 1) >> 30) * 96 + 1023) / 1024) << 20;
    w->small_heap = g->v->small_heap;
    w->frts_size = 1 << 20, w->vga_size = 128 << 10, w->pmu_size = 0x1820000;
    return 0;
}

/* ---- messages to and from the firmware ---- */
static u32 checksum(const void *p, size_t n) /* (n rounded up to 8 bytes; what is behind a message is 0) */
{
    const u64 *v = p;
    u64 s = 0;
    for (size_t i = 0; i < (n + 7) / 8; i++) s ^= v[i];
    return (u32)(s >> 32) ^ (u32)s;
}
static u32 slots(void) { return (QUEUE - QHEAD) / PG; }

/* the record in g->out, whose payload has n bytes */
static int send_record(struct gsp *g, u32 fn, u32 n)
{
    struct gsp_elem *e = (struct gsp_elem *)g->out;
    struct gsp_rpc *r = (struct gsp_rpc *)(e + 1);
    const u32 count = (HEADS + n + PG - 1) / PG;
    memset(e, 0, HEADS), memset((char *)g->out + HEADS + n, 0, count * PG - HEADS - n);
    r->version = 3 << 24, r->sig = GSP_RPC_SIG, r->length = sizeof *r + n, r->fn = fn, r->result = r->result2 = GSP_RPC_PENDING;
    e->count = count, e->seq = g->cmd_seq++;
    e->sum = checksum(e, HEADS + n);
    u32 w = g->cmd->write;
    for (struct poll p = begin(g, 5000000); ; ) { /* room for it: one slot is always free, or full would look like empty */
        u32 read = g->cmd_read ? *g->cmd_read : 0;
        if (read < slots() && (read + slots() - w - 1) % slots() >= count) break;
        if (!more(g, &p)) return fail(g, "the firmware does not read what it is sent");
    }
    for (u32 i = 0; i < count; i++, w = (w + 1) % slots()) memcpy((char *)g->cmd + QHEAD + w * PG, (char *)g->out + i * PG, PG);
    FENCE();
    g->cmd->write = w;
    FENCE();
    wr(g, GSP_QUEUE_HEAD, 0);
    return 0;
}
/* fn with a (na bytes) and b (nb) behind it, as records: what does not fit in one goes on in more */
static int send(struct gsp *g, u32 fn, const void *a, u32 na, const void *b, u32 nb)
{
    u32 k = 0, total = na + nb;
    do {
        u32 n = total - k < RECORD - HEADS ? total - k : RECORD - HEADS, m = k < na ? (na - k < n ? na - k : n) : 0;
        char *to = (char *)g->out + HEADS;
        if (m) memcpy(to, (const char *)a + k, m);
        if (n > m) memcpy(to + m, (const char *)b + (k + m - na), n - m);
        if (send_record(g, k ? RPC_CONTINUED : fn, n)) return -1;
        k += n;
    } while (k < total);
    return 0;
}
/* The next record from the firmware into g->in: 1; none: 0; -1 */
static int receive(struct gsp *g)
{
    const struct gsp_elem *e = (struct gsp_elem *)g->in;
    const struct gsp_rpc *r = (struct gsp_rpc *)(e + 1);
    for (int tries = 0; ; tries++) {
        u32 at = *g->stat_read, w = g->stat->write, have, count = 1;
        FENCE();
        if (w >= slots()) return fail(g, "the firmware's queue is broken: it writes at %u", w);
        have = (w + slots() - at) % slots();
        if (!have) return 0;
        for (u32 i = 0; i < count && i < have; i++) {
            memcpy((char *)g->in + i * PG, (char *)g->stat + QHEAD + (at + i) % slots() * PG, PG);
            if (!i) count = e->count ? e->count : 1;
            if (count > RECORD / PG) count = 1;
        }
        int whole = count <= have && e->count == count && r->length >= sizeof *r && r->length <= count * PG - sizeof *e;
        if (whole && !checksum(e, sizeof *e + r->length)) {
            if (e->seq > g->stat_seq) return fail(g, "the firmware's message %u came where %u was due", e->seq, g->stat_seq);
            FENCE();
            *g->stat_read = (at + count) % slots();
            FENCE();
            if (e->seq < g->stat_seq) { tries = 0; continue; } /* (an old one) */
            return g->stat_seq++, 1;
        }
        if (tries == 100) return fail(g, "a broken message from the firmware (function 0x%x, %u bytes, %u pages of %u)", r->fn, r->length, e->count, have);
        g->b.wait(g->b.at, 10);
    }
}
/* rpc_run_cpu_sequencer_v: registers that the firmware wants written, in order */
static int sequencer(struct gsp *g, const u32 *p, u32 n)
{
    if (n < 10 || p[1] > n - 10) return fail(g, "the firmware's list of registers is broken");
    const u32 *q = p + 10, *end = q + p[1];
    static const u8 args[] = {2, 3, 5, 1, 2};
    while (q < end) {
        u32 op = *q++;
        if (op >= sizeof args || end - q < args[op]) return fail(g, "the firmware wants step %u of its list done, which is not for this card", op);
        if (op == 0) wr(g, q[0], q[1]);
        else if (op == 1) wr(g, q[0], (rd(g, q[0]) & ~q[2]) | (q[1] & q[2]));
        else if (op == 2) {
            for (struct poll w = begin(g, q[3] ? q[3] : 4000000); (rd(g, q[0]) & q[1]) != q[2];)
                if (!more(g, &w)) return fail(g, "register 0x%x is not 0x%x (error 0x%x of the firmware's list)", q[0], q[2], q[4]);
        } else if (op == 3) g->b.wait(g->b.at, q[0]);
        else rd(g, q[0]); /* (to be kept for later: nothing uses it on this card) */
        q += args[op];
    }
    return 0;
}
/* what the firmware says without having been asked */
static int event(struct gsp *g)
{
    const struct gsp_rpc *r = (struct gsp_rpc *)((char *)g->in + sizeof(struct gsp_elem));
    const u32 *p = (const u32 *)(r + 1), n = r->length - (u32)sizeof *r;
    char t[400];
    if (r->fn == EV_CPU_SEQUENCER) return sequencer(g, p, n / 4);
    if (r->fn == EV_ERROR_LOG && n >= 12 && g->b.say) {
        snprintf(t, sizeof t, "Xid %u (channel %d): %.*s", p[0], (int)p[2], (int)(n - 12 < 256 ? n - 12 : 256), (const char *)(p + 3));
        g->b.say(g->b.at, t);
    } else if (r->fn == EV_RC_TRIGGERED && n >= sizeof *g->rc) {
        const struct gsp_rc *c = (const struct gsp_rc *)p;
        snprintf(t, sizeof t, "channel %u was stopped: error %u, engine %u, address 0x%llx", c->channel, c->type, c->engine, (u64)c->at_hi << 32 | c->at_lo);
        g->rc[g->stopped < 64 ? g->stopped : 1 + (g->stopped - 1) % 63] = *c, g->stopped++;
        if (g->b.say) g->b.say(g->b.at, t);
    } else if (r->fn == EV_MMU_FAULT && g->b.say) g->b.say(g->b.at, "a fault of the card's memory");
    return 0;
}
/* until the firmware sends fn; its record is in g->in */
static int wait_for(struct gsp *g, u32 fn, u64 us, const char *what)
{
    const struct gsp_rpc *r = (struct gsp_rpc *)((char *)g->in + sizeof(struct gsp_elem));
    for (struct poll p = begin(g, us); ; ) {
        int k;
        while ((k = receive(g)) > 0) {
            if (r->fn == fn) return 0;
            if (event(g)) return -1;
        }
        if (k < 0) return -1;
        if (!more(g, &p)) return fail(g, "%s: no answer in %u s (the GSP is %s, mailbox 0x%x)", what, (unsigned)(us / 1000000), rd(g, GSP_CPUCTL) & HALTED ? "halted" : "not halted", rd(g, GSP_MAILBOX0));
    }
}
/* A message and its answer, which has the same form and goes back into a and b: 0, the firmware's status, or -1 */
static long call(struct gsp *g, u32 fn, void *a, u32 na, void *b, u32 nb)
{
    const struct gsp_rpc *r = (struct gsp_rpc *)((char *)g->in + sizeof(struct gsp_elem));
    u32 k = 0, total = na + nb, got = fn;
    char what[40];
    if (g->dead) return -1;
    snprintf(what, sizeof what, "message %u to the firmware", fn);
    if (send(g, fn, a, na, b, nb)) return -1;
    do { /* (as many records as the message had: a large one's answer goes on, too) */
        if (wait_for(g, got, 10000000, what)) return -1;
        if (r->result) return r->result;
        u32 n = r->length - (u32)sizeof *r, all = n;
        const char *from = (const char *)(r + 1);
        if (n > total - k) n = total - k;
        u32 m = k < na ? (na - k < n ? na - k : n) : 0;
        if (m) memcpy((char *)a + k, from, m);
        if (n > m) memcpy((char *)b + (k + m - na), from + m, n - m);
        k += n, got = RPC_CONTINUED;
        if (all < RECORD - HEADS) break;
    } while (k < total);
    if (k < na) return fail(g, "%s: an answer of %u bytes", what, k);
    return 0;
}

/* ---- the start ---- */
static int queues(struct gsp *g)
{
    const u32 np = 2 * QUEUE / PG, lists = (np * 8 + PG - 1) / PG, n = np + lists; /* (the lists have themselves, too) */
    struct mem *m = dma(g, (size_t)n * PG, 0), *a, *l, *logs;
    if (!m || !(a = dma(g, sizeof(struct gsp_rm_args), 1)) || !(l = dma(g, PG, 1)) || !(logs = dma(g, LOGS * LOG, 1))) return -1;
    memcpy(m->p, m->page, n * 8);
    struct gsp_rm_args *r = a->p;
    r->pages = m->page[0], r->npages = n, r->cmd_at = (u64)lists * PG, r->stat_at = r->cmd_at + QUEUE, r->dmem_stack = 1;
    g->cmd = (volatile struct gsp_queue *)((char *)m->p + r->cmd_at), g->stat = (volatile struct gsp_queue *)((char *)m->p + r->stat_at);
    const struct gsp_queue q = {0, QUEUE, PG, slots(), 0, 1 /* each keeps its own read pointer in its own queue */, sizeof q, QHEAD};
    memcpy((void *)g->cmd, &q, sizeof q);
    g->stat_read = (volatile u32 *)((volatile char *)g->cmd + sizeof q);
    struct gsp_region *t = l->p;
    for (int i = 0; i <= LOGS; i++) {
        for (const char *c = i < LOGS ? log_name[i] : "RMARGS"; *c; c++) t[i].id = t[i].id << 8 | (u8)*c;
        t[i].at = i < LOGS ? logs->page[i * (LOG / PG)] : a->page[0], t[i].size = i < LOGS ? LOG : PG, t[i].kind = 1, t[i].loc = 1;
        /* (a log starts with how far it is written, then where its own pages are) */
        if (i < LOGS) memcpy((char *)logs->p + i * LOG + 8, logs->page + i * (LOG / PG), LOG / PG * 8);
    }
    g->libos = l->page[0], g->logs = logs->p;
    return 0;
}
/* What the firmware reads before anything else. It cannot have its answer yet. */
static int first_messages(struct gsp *g)
{
    struct gsp_system s;
    static const char *const key[] = {"RMForcePcieConfigSave", "RMSecBusResetEnable"};
    struct { struct gsp_reg_table t; struct gsp_reg_entry e[2]; char names[64]; } r;
    u32 at = sizeof r.t + sizeof r.e;
    memset(&s, 0, sizeof s), memset(&r, 0, sizeof r);
    s.regs = g->b.bar[0], s.fb = g->b.bar[1], s.inst = g->b.bar[3];
    s.where = (u64)g->b.domain << 32 | g->b.bus << 8 | g->b.dev;
    s.mirror = 0x92000, s.mirror_size = 0x1000; /* the configuration space among the registers */
    s.id = g->b.cfg(g->b.at, 0, 4), s.sub_id = g->b.cfg(g->b.at, 0x2c, 4), s.revision = g->b.cfg(g->b.at, 8, 1);
    s.max_user_va = 0x7ffffffff000ull, s.passthrough = 1, s.page_size = PG;
    if (send(g, RPC_SYSTEM_INFO, &s, g->v->system, 0, 0)) return -1;
    for (int i = 0; i < 2; i++) {
        r.e[i].name_at = at, r.e[i].type = 1, r.e[i].data = 1, r.e[i].length = 4;
        strcpy((char *)&r + at, key[i]), at += (u32)strlen(key[i]) + 1;
    }
    r.t.size = at, r.t.n = 2;
    return send(g, RPC_REGISTRY, &r, at, 0, 0);
}
/* A message to the FSP and its answer, through a window of 1 KB of its memory */
static int fsp(struct gsp *g, u32 type, const void *p, u32 n)
{
    u32 w[256] = {0}, k = 2 + (n + 3) / 4, h, t, c;
    if (n > sizeof w - 8) return fail(g, "a message of %u bytes for the FSP", n);
    w[0] = 3u << 30, w[1] = 0x7e | 0x10de << 8 | type << 24; /* first and last packet; vendor-defined, NVIDIA's */
    memcpy(w + 2, p, n);
    for (struct poll q = begin(g, 5000000); rd(g, FSP_QUEUE_HEAD) != rd(g, FSP_QUEUE_TAIL);)
        if (!more(g, &q)) return fail(g, "the FSP does not take messages");
    wr(g, FSP_EMEMC, 1 << 24); /* from the start, one on with each write */
    for (u32 i = 0; i < k; i++) wr(g, FSP_EMEMD, w[i]);
    c = rd(g, FSP_EMEMC), c = (c >> 2 & 63) + (c >> 8 & 255) * 64;
    if (c != k) return fail(g, "the FSP's window is at word %u after %u", c, k);
    wr(g, FSP_QUEUE_TAIL, k * 4 - 4), wr(g, FSP_QUEUE_HEAD, 0); /* (the write to HEAD is what it notices) */
    for (struct poll q = begin(g, 10000000); (h = rd(g, FSP_MSGQ_HEAD)) == (t = rd(g, FSP_MSGQ_TAIL));)
        if (!more(g, &q)) return fail(g, "the FSP does not answer (0x%x 0x%x 0x%x 0x%x)", rd(g, FSP_SCRATCH), rd(g, FSP_SCRATCH + 4), rd(g, FSP_SCRATCH + 8), rd(g, FSP_SCRATCH + 12));
    k = (t - h) / 4 + 1;
    if (t < h || k > 256) return fail(g, "the FSP's answer is from 0x%x to 0x%x", h, t);
    wr(g, FSP_EMEMC, 1 << 25);
    for (u32 i = 0; i < k; i++) w[i] = rd(g, FSP_EMEMD);
    wr(g, FSP_MSGQ_TAIL, h);
    if (k < 5 || w[0] >> 30 != 3 || (w[1] & 0xffffff) != (0x7e | 0x10de << 8) || w[1] >> 24 != NVDM_RESPONSE) return fail(g, "the FSP's answer is none (%u words: 0x%x 0x%x)", k, w[0], k > 1 ? w[1] : 0);
    if (w[3] != type) return fail(g, "the FSP answers message 0x%x, not 0x%x", w[3], type);
    if (w[4]) return fail(g, "the FSP refuses the firmware's first program: error 0x%x (task 0x%x)", w[4], w[2]);
    return 0;
}
static int chain_of_trust(struct gsp *g)
{
    struct gsp_fmc_args *a = g->fmc_args;
    u32 v, box;
    a->wpr.target = GSP_COHERENT, a->wpr.size = sizeof(struct gsp_wpr), a->wpr.at = g->wpr, a->wpr.is_rm = 1;
    a->libos.target = GSP_COHERENT, a->libos.at = g->libos;
    g->cot.version = 2, g->cot.size = sizeof g->cot;
    put(g->cot.fmc, g->fmc), put(g->cot.args, g->fmc_args_at);
    put(g->cot.frts, 0x1c00000), g->cot.frts_size = 1 << 20; /* counted from the memory's end */
    FENCE();
    if (fsp(g, NVDM_COT, &g->cot, sizeof g->cot)) return -1;
    /* While the FSP has the GSP, its registers read as 0xbadf41..; then it is locked, until the FMC is through or
       leaves an error in the mailbox (where our address may still be from before). */
    for (struct poll q = begin(g, 10000000); ; ) {
        v = rd(g, GSP_HWCFG2);
        if (v && (v & 0xffffff00) != 0xbadf4100) {
            box = rd(g, GSP_MAILBOX0);
            if (box && box == (u32)g->fmc_args_at && rd(g, GSP_MAILBOX1) == (u32)(g->fmc_args_at >> 32)) box = 0;
            if (box) return fail(g, "the firmware's first program found an error: 0x%x", box);
            if (!(v & LOCKDOWN)) return 0;
        }
        if (!more(g, &q)) return fail(g, "the GSP does not start (0x%x, mailbox 0x%x)", v, rd(g, GSP_MAILBOX0));
    }
}
static int first_answer(struct gsp *g)
{
    const struct gsp_rpc *r = (struct gsp_rpc *)((char *)g->in + sizeof(struct gsp_elem));
    for (struct poll p = begin(g, 20000000); g->stat->entry_at != QHEAD;)
        if (!more(g, &p)) return fail(g, "the firmware does not open its queue (the GSP is %s, mailbox 0x%x)", rd(g, GSP_CPUCTL) & HALTED ? "halted" : "not halted", rd(g, GSP_MAILBOX0));
    FENCE();
    if (g->stat->version || g->stat->size != QUEUE || g->stat->msg_size != PG || g->stat->msg_count != slots() || g->stat->rx_at < sizeof *g->stat || g->stat->rx_at > QHEAD - 4 || g->stat->rx_at % 4)
        return fail(g, "the firmware's queue is of another kind (version %u, %u bytes, %u of %u)", g->stat->version, g->stat->size, g->stat->msg_count, g->stat->msg_size);
    g->cmd_read = (volatile u32 *)((volatile char *)g->stat + g->stat->rx_at);
    if (wait_for(g, EV_INIT_DONE, 30000000, "the firmware's start")) return -1;
    if (r->result) return fail(g, "the firmware could not start the card: status 0x%x", r->result);
    return g->up = 1, 0;
}
static int which(struct gsp *g)
{
    static const char *const arch[] = {"TU10x", "GA10x", "GH10x", "AD10x", "GB10x", "GB20x"};
    if (g->b.cfg(g->b.at, 0, 2) != 0x10de) return fail(g, "the device is not NVIDIA's");
    u32 v = rd(g, PMC_BOOT_0), a, n;
    if (v == 0xffffffff || !v || v >> 16 == 0xbadf) return fail(g, "the card does not answer (its first register is 0x%x)", v);
    v = rd(g, PMC_BOOT_42), a = v >> 24 & 63, n = v >> 20 & 15;
    if (a != 0x1b) return fail(g, "the card is a %s: only GB20x, GeForce RTX 50, can be started", a >= 0x16 && a < 0x1b ? arch[a - 0x16] : "chip that is not known");
    snprintf(g->chip, sizeof g->chip, "GB20%x", n);
    return 0;
}
static int booted(struct gsp *g) /* The FSP starts by itself; it tests the memory, which takes seconds. */
{
    for (struct poll p = begin(g, 5000000); rd(g, THERM_SCRATCH) != 0xff;)
        if (!more(g, &p)) return 0;
    return 1;
}
static int start(struct gsp *g, const char *fw)
{
    struct mem *m;
    g->t0 = g->t = g->b.now(g->b.at);
    if (which(g)) return -1;
    g->trouble = 1;
    int up = booted(g);
    if (!up || rd(g, WPR2_ADDR_HI)) { /* somebody's firmware is in there: only a reset ends that */
        g->b.master(g->b.at, 0);
        if (g->b.reset(g->b.at)) return fail(g, up ? "firmware runs on the card, and it cannot be reset" : "the card's own boot does not end, and it cannot be reset");
        g->b.wait(g->b.at, 100000);
        if (!booted(g)) return fail(g, "the card's own boot does not end after a reset (0x%x; 0x%x)", rd(g, THERM_SCRATCH), rd(g, FSP_SCRATCH));
        if (rd(g, WPR2_ADDR_HI)) return fail(g, "firmware runs on the card, even after a reset");
        step(g, up ? "a reset, for somebody's firmware was in it, and the card's own boot" : "a reset, for its own boot did not end, and that");
    } else step(g, "the card's own boot was over");
    if (g->b.master(g->b.at, 1)) return fail(g, "the card cannot be let at memory");
    g->vram = (u64)rd(g, VRAM_MB) << 20;
    if (g->vram < 1ull << 30 || g->vram > 1ull << 40) return fail(g, "the card says that it has %llu MB", g->vram >> 20);
    if (!(m = dma(g, sizeof *g->fmc_args, 1))) return -1;
    g->fmc_args = m->p, g->fmc_args_at = m->page[0];
    if (load(g, fw)) return g->trouble = 0, -1; /* (that is not the card's fault) */
    step(g, "the firmware's files read");
    if (queues(g) || first_messages(g)) return -1;
    step(g, "queues, and the first messages in them");
    if (chain_of_trust(g)) return -1;
    step(g, "the FSP has taken the first program, and that has started the firmware");
    if (first_answer(g)) return -1;
    step(g, "the firmware is up");
    wr(g, BAR1_BLOCK, 0), wr(g, FUNC_BAR1_BLOCK, 0); /* BAR1 is the card's memory as it is */
    long r = call(g, RPC_STATIC_INFO, &g->info, sizeof g->info, 0, 0);
    return r > 0 ? fail(g, "the firmware does not say what card it is: status 0x%lx", r) : (int)r;
}
static void end(struct gsp *g) /* The card must not reach the memory when that is somebody else's again. */
{
    if (g->dead && g->trouble) trouble(g);
    g->b.master(g->b.at, 0);
    if (g->dead) g->b.reset(g->b.at);
    for (int i = 0; i < g->nmem; i++) g->b.dma_free(g->b.at, g->mem[i].p, g->mem[i].size), free(g->mem[i].page);
    free(g);
}
struct gsp *gsp_start(const struct gsp_bus *b, const char *fw, char *why)
{
    struct gsp *g = calloc(1, sizeof *g);
    if (!g) return snprintf(why, 256, "no memory"), (struct gsp *)0;
    g->b = *b;
    if (!start(g, fw)) return g;
    memcpy(why, g->why, sizeof g->why);
    return end(g), (struct gsp *)0;
}
int gsp_stop(struct gsp *g, char *why)
{
    struct gsp_unload u = {0, 0, {0}, 1 << 6 /* fast */};
    long r = call(g, RPC_UNLOADING, &u, sizeof u, 0, 0);
    if (r > 0) fail(g, "the firmware does not want to end: status 0x%lx", r);
    if (!r) /* It halts when it has given its part of the memory back. */
        for (struct poll p = begin(g, 5000000); !(rd(g, GSP_CPUCTL) & HALTED);)
            if (!more(g, &p)) { fail(g, "the firmware does not halt"); break; }
    int bad = g->dead ? -1 : 0;
    if (!bad) step(g, "since then; it has ended");
    if (bad) memcpy(why, g->why, sizeof g->why);
    return end(g), bad;
}

/* ---- for the caller ---- */
long gsp_rm_alloc(struct gsp *g, u32 client, u32 parent, u32 object, u32 cls, void *params, u32 size)
{
    struct gsp_alloc a = {client, parent, object, cls, 0, size, 0, 0};
    long r = call(g, RPC_ALLOC, &a, sizeof a, params, size);
    return r ? r : (long)a.status;
}
long gsp_rm_control(struct gsp *g, u32 client, u32 object, u32 cmd, void *params, u32 size)
{
    struct gsp_control c = {client, object, cmd, 0, size, 0};
    long r = call(g, RPC_CONTROL, &c, sizeof c, params, size);
    return r ? r : (long)c.status;
}
long gsp_rm_free(struct gsp *g, u32 client, u32 parent, u32 object)
{
    struct gsp_free f = {client, parent, object, 0};
    long r = call(g, RPC_FREE, &f, sizeof f, 0, 0);
    return r ? r : (long)f.status;
}
long gsp_rpc(struct gsp *g, u32 fn, void *p, u32 size) { return call(g, fn, p, size, 0, 0); }
const struct gsp_bus *gsp_bus(struct gsp *g) { return &g->b; }
int gsp_poll(struct gsp *g)
{
    int k;
    if (g->dead) return -1;
    while ((k = receive(g)) > 0)
        if (event(g)) return -1;
    return k;
}
const struct gsp_rc *gsp_stopped(struct gsp *g) { return g->stopped ? g->rc : 0; }
unsigned gsp_errors(struct gsp *g) { return g->stopped; }
const struct gsp_rc *gsp_error(struct gsp *g, unsigned n)
{
    return n >= g->stopped || (n && g->stopped - n > 63) ? 0 : &g->rc[n < 64 ? n : 1 + (n - 1) % 63];
}
const char *gsp_why(struct gsp *g) { return g->why; }
const struct gsp_static *gsp_info(struct gsp *g) { return &g->info; }
const char *gsp_chip(struct gsp *g) { return g->chip; }
const char *gsp_version(struct gsp *g) { return g->v->name; }
u64 gsp_vram(struct gsp *g) { return g->vram; }
