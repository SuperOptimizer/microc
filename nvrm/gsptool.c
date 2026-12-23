/* gsptool.c - nvgsp: starts a card's firmware through VFIO, says what the card says of itself, makes page tables, has
   the card copy and add something, and stops it again (gsp.h; docs/nvrm.md, "Without the kernel driver").
     nvgsp serve [CARD [DIR]]   has the card for all programs (of the same user, or root's) that want it, until it is
                          stopped (Ctrl-C, SIGTERM): then more than one can have it at a time (share.h)
     nvgsp look [CARD]    says how it is, and changes nothing but that VFIO may reset it
     nvgsp [CARD [DIR]]   CARD: a PCI address, or #N, the N-th NVIDIA GPU that vfio-pci has (default #0)
                          DIR: the firmware (default: NVRM_FW, or /lib/firmware/nvidia); scripts/firmware.sh gets it
   If the card fails, it says how far it was; NVRM_GSP_LOG=DIR: and leaves the firmware's own logs there. */
#include "share.h"
#include "gsp_vadd.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CLIENT = 0xc1e00004, DEVICE = 0xcf000001, SUBDEVICE = 0xcf000002, ITS_SPACE = 0xcf000003, OUR_SPACE = 0xcf000004 };

static void say(void *at, const char *line) { (void)at, printf("card: %s\n", line); }

/* The engines, as the firmware lists them: this goes the whole way of an object and a control */
static int engines(struct gsp *g)
{
    static struct gsp_engines t;
    struct gsp_root root = {0};
    struct gsp_device dev = {0};
    gsp_u32 sub = 0;
    dev.share = CLIENT;
    long e = gsp_rm_alloc(g, CLIENT, 0, CLIENT, GSP_ROOT, &root, sizeof root);
    if (!e) e = gsp_rm_alloc(g, CLIENT, CLIENT, DEVICE, GSP_DEVICE, &dev, sizeof dev);
    if (!e) e = gsp_rm_alloc(g, CLIENT, DEVICE, SUBDEVICE, GSP_SUBDEVICE, &sub, sizeof sub);
    printf("engines:");
    for (gsp_u32 base = 0; !e; base += 32) {
        memset(&t, 0, sizeof t), t.base = base;
        if ((e = gsp_rm_control(g, CLIENT, SUBDEVICE, GSP_GET_ENGINES, &t, sizeof t))) break;
        for (gsp_u32 i = 0; i < t.n && i < 32; i++) printf(" %.16s", t.e[i].name);
        if (!t.more || base >= 512) break;
    }
    printf("\n");
    if (e == -1) printf("nvgsp: %s\n", gsp_why(g));
    else if (e) printf("nvgsp: the firmware refuses: status 0x%lx\n", e);
    return e != 0;
}

/* Page tables, buffers of each kind, and the firmware told of both kinds of address space. All is given back. */
static int memory(struct gsp *g, const struct gsp_bus *bus)
{
    static const struct { const char *name; gsp_u64 size; int kind; } t[] = {
        {"its own", 1ull << 30, GSP_VRAM}, {"what the CPU sees", 3 << 20, GSP_VRAM_SEEN}, {"the computer's", 9 << 20, GSP_HOST}
    };
    struct gsp_vaspace its = {0}, our = {0};
    struct gsp_buf b[3];
    struct gsp_mem *m = gsp_mem_open(g);
    gsp_u64 left, all, at = bus->now(bus->at);
    int n = 0, bad = 0;
    const char *what = "page tables";
    long e = m ? 0 : -1;
    our.flags = GSP_VASPACE_EXTERNAL;
    if (m) gsp_mem_left(m, &left, &all), printf("for us: %llu MB, %llu MB of the memory seen by the CPU\n", all >> 20, bus->vram_size >> 20);
    for (; n < 3 && !e; n++) if ((e = gsp_mem_alloc(m, t[n].size, t[n].kind, 0, &b[n]))) { what = t[n].name; break; }
    for (int i = 1; i < n; i++) { /* (is it there?) */
        volatile unsigned *p = b[i].cpu;
        for (unsigned k = 0; k < b[i].size / 4; k += 1021) p[k] = k * 2654435761u + (unsigned)i;
        for (unsigned k = 0; k < b[i].size / 4; k += 1021) bad += p[k] != k * 2654435761u + (unsigned)i;
    }
    if (!e) what = "the firmware's address space", e = gsp_rm_alloc(g, CLIENT, DEVICE, ITS_SPACE, GSP_VASPACE, &its, sizeof its);
    if (!e) e = gsp_mem_share(m, CLIENT, ITS_SPACE);
    if (!e) what = "ours", e = gsp_rm_alloc(g, CLIENT, DEVICE, OUR_SPACE, GSP_VASPACE, &our, sizeof our);
    if (!e) e = gsp_mem_attach(m, CLIENT, DEVICE, OUR_SPACE);
    if (!e) e = gsp_mem_detach(m, CLIENT, DEVICE, OUR_SPACE);
    while (n-- > 0) if (gsp_mem_free(m, &b[n]) && !e) what = "free", e = -1;
    if (!e) what = "the client", e = gsp_rm_free(g, CLIENT, 0, CLIENT);
    if (!e) printf("memory of three kinds mapped, two address spaces: %llu us%s\n", bus->now(bus->at) - at, bad ? "; BUT it does not keep what is written" : "");
    else if (e == -1) printf("nvgsp: %s: %s\n", what, gsp_why(g));
    else printf("nvgsp: %s: the firmware refuses: status 0x%lx\n", what, e);
    if (!e) gsp_mem_close(m); /* (else the firmware may still have some of its tables) */
    return e || bad;
}

/* The first work: two arrays into the card's own memory, their sum by t/vadd.cu's kernel, and that back */
static int work(struct gsp *g, const struct gsp_bus *bus)
{
    enum { N = 1 << 20, BLOCK = 128, BYTES = N * 4, LOOPS = 1000 };
    struct gsp_buf host = {0}, own = {0}, code = {0};
    struct { gsp_u64 a, b, c; gsp_u32 n; } p;
    gsp_u64 t = bus->now(bus->at), made, done;
    int wrong = 0;
    struct gsp_gpu *u = gsp_open(g);
    if (!u) return printf("nvgsp: channels: %s\n", gsp_why(g)), 1;
    struct gsp_mem *m = gsp_gpu_mem(u);
    made = bus->now(bus->at) - t;
    int e = gsp_mem_alloc(m, 3 * BYTES, GSP_HOST, 0, &host) || gsp_mem_alloc(m, 3 * BYTES, GSP_VRAM, 0, &own) || gsp_mem_alloc(m, sizeof vadd_code + 4096, GSP_VRAM_SEEN, 0, &code);
    if (!e) {
        float *a = host.cpu, *b = a + N, *c = b + N;
        volatile unsigned *to = code.cpu;
        for (unsigned i = 0; i < sizeof vadd_code / 4; i++) to[i] = vadd_code[i];
        for (int i = 0; i < N; i++) a[i] = (float)i, b[i] = (float)(3 * i % 1000), c[i] = -1;
        p.a = own.va, p.b = own.va + BYTES, p.c = own.va + 2 * BYTES, p.n = N;
        struct gsp_launch l = {code.va, sizeof vadd_code, VADD_REGS, 0, 0, {N / BLOCK, 1, 1}, {BLOCK, 1, 1}, &p, 28};
        t = bus->now(bus->at);
        e = gsp_copy(u, own.va, host.va, 2 * BYTES) || gsp_wait(u, 2000000);
        done = bus->now(bus->at) - t;
        if (!e) printf("channels made in %llu us; %d MB copied to the card in %llu us\n", made, 2 * BYTES >> 20, done);
        if (!e) e = gsp_launch(u, &l) || gsp_wait(u, 2000000);
        if (!e) e = gsp_copy(u, host.va + 2 * BYTES, p.c, BYTES) || gsp_wait(u, 2000000);
        for (int i = 0; i < N && !e; i++) wrong += c[i] != a[i] + b[i];
        if (!e) printf("a kernel added %d numbers%s\n", N, wrong ? ", BUT:" : "");
        if (wrong) printf("nvgsp: %d of the sums are wrong\n", wrong);
        p.n = 1, l.grid[0] = 1, t = bus->now(bus->at);
        for (int i = 0; i < LOOPS && !e; i++) e = gsp_launch(u, &l) || gsp_wait(u, 2000000);
        if (!e) printf("a small kernel, from its start until the CPU knows that it is done: %llu ns\n", (bus->now(bus->at) - t) * 1000 / LOOPS);
    }
    if (e) printf("nvgsp: work: %s\n", gsp_why(g));
    if (gsp_mem_free(m, &host) | gsp_mem_free(m, &own) | gsp_mem_free(m, &code) || gsp_shut(u)) printf("nvgsp: the channels' end: %s\n", gsp_why(g)), e = 1;
    return e || wrong;
}

static int look(const char *card)
{
    struct gsp_bus b;
    char why[256];
    if (gsp_vfio_open(&b, card, why)) return fprintf(stderr, "nvgsp: %s: %s\n", card, why), 1;
    b.note = say;
    gsp_look(&b);
    for (int i = 0; i < 6; i++) if (b.bar[i]) printf("BAR%d at %llx\n", i, b.bar[i]);
    printf("the CPU sees %llu MB of its memory%s\n", b.vram_size >> 20, b.combined ? ", and writes there in lines" : "");
    gsp_u32 v = b.rd(b.at, 0);
    gsp_vfio_close(&b);
    return v == 0xffffffff || !v;
}

static volatile int end;
static void ended(int s) { (void)s, end = 1; }

int main(int argc, char **argv)
{
    int server = argc > 1 && !strcmp(argv[1], "serve");
    if (server) argc--, argv++, setvbuf(stdout, 0, _IOLBF, 0);
    const char *card = argc > 1 ? argv[1] : "#0", *dir = argc > 2 ? argv[2] : getenv("NVRM_FW");
    char why[256] = "";
    struct gsp_bus b;
    int bad = 0;
    if (argc > 1 && argc < 4 && !strcmp(argv[1], "look")) return look(argc > 2 ? argv[2] : "#0");
    if (argc > 3 || card[0] == '-') return fprintf(stderr, "usage: nvgsp look [CARD] | [serve] [PCI-ADDRESS | #N [FIRMWARE-DIR]]\n"), 2;
    if (!dir) dir = "/lib/firmware/nvidia";
    if (server) {
        signal(SIGINT, ended), signal(SIGTERM, ended);
        return serve(card, dir, &end, say, why) ? fprintf(stderr, "nvgsp: %s: %s\n", card, why), 1 : 0;
    }
    if (gsp_vfio_open(&b, card, why)) return fprintf(stderr, "nvgsp: %s: %s\n", card, why), 1;
    b.say = b.note = say;
    gsp_u64 t = b.now(b.at);
    struct gsp *g = gsp_start(&b, dir, why);
    if (!g) return fprintf(stderr, "nvgsp: %s\n", why), gsp_vfio_close(&b), 1;
    const struct gsp_static *s = gsp_info(g);
    printf("%04x:%02x:%02x.%x: %.64s, %s, firmware %s started in %llu ms\n", b.domain, b.bus, b.dev, b.fn, s->name, gsp_chip(g), gsp_version(g), (b.now(b.at) - t) / 1000);
    printf("memory: %llu MB, %u bits wide\n", gsp_vram(g) >> 20, s->bus_width);
    for (gsp_u32 i = 0; i < s->nregions && i < 16; i++) {
        const struct gsp_fb_region *r = &s->region[i];
        printf("  %012llx-%012llx%s\n", r->base, r->limit, r->reserved ? " (not to be used)" : "");
    }
    bad |= engines(g) || memory(g, &b) || work(g, &b);
    if (gsp_stop(g, why)) fprintf(stderr, "nvgsp: %s\n", why), bad = 1;
    else printf("stopped in order\n");
    gsp_vfio_close(&b);
    return bad;
}
