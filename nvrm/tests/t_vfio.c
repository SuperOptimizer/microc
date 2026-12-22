/* tests/t_vfio.c: gsp_vfio.c on a device that is there, though none of NVIDIA's: QEMU's teaching device (-device edu,
   dma_mask=0xffffffffffff), which copies memory. In a machine with it, under Linux or micros (not part of make test):
     mcc -static -o t_vfio tests/t_vfio.c; t_vfio PCI-ADDRESS [ANOTHER [MEMORY]]
   ANOTHER: one with memory behind BAR1, which has 0x1 at its start (-device vmxnet3);
   MEMORY: one with memory of the kind that can be written a line at a time behind BAR2 (-device nvme,serial=1,cmb_size_mb=64) */
#define IOVA_LOW (256ull << 20) /* (its registers take 32 bits at a time: below 4 GB) */
static int vram_bar = 1;
#define VRAM_BAR vram_bar
#include "../gsp_vfio.c"
#include <sys/wait.h>

#define CHECK(x) do { if (!(x)) { printf("t_vfio: line %d: %s\n", __LINE__, #x); return 1; } } while (0)
enum { SRC = 0x80, DST = 0x88, COUNT = 0x90, CMD = 0x98, BUF = 0x40000 };

static int copy(struct gsp_bus *b, gsp_u64 from, gsp_u64 to, gsp_u32 n, gsp_u32 out)
{
    if (from >> 32 || to >> 32) return printf("t_vfio: beyond 4 GB: too far for 32-bit registers\n"), -1;
    b->wr(b->at, SRC, (gsp_u32)from), b->wr(b->at, DST, (gsp_u32)to), b->wr(b->at, COUNT, n), b->wr(b->at, CMD, 1 | out << 1);
    for (int i = 0; i < 3000; i++) {
        if (!(b->rd(b->at, CMD) & 1)) return 0;
        b->wait(b->at, 1000);
    }
    return -1;
}
/* memory that the program had before, for the card */
static int lent(struct gsp_bus *b, gsp_u64 in, char *own)
{
    static gsp_u64 page[1536], twice[4];
    char why[256] = "";
    struct vfio *v = b->at;
    size_t n = 6 << 20;
    gsp_u64 left = v->iova.left;
    char *q = mmap(0, n + BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(q != MAP_FAILED);
    char *p = q + (BIG - (gsp_u64)q % BIG) % BIG + 5 * PG; /* (not at the start of a large page) */
    n = 4 << 20;
    madvise(q, 6 << 20, MADV_DONTFORK);
    for (size_t i = 0; i < n; i += PG) p[i] = (char)(i / PG * 7 + 1);
    if (b->lend(b->at, p, n, page, why)) return printf("t_vfio: lend: %s\n", why), 1;
    CHECK(v->noiommu || page[0] % BIG == (gsp_u64)p % BIG);
    for (int i = 0; i < 1024; i += 37) {
        CHECK(!copy(b, page[i], BUF, PG, 0) && !copy(b, BUF, in, PG, 1) && own[0] == (char)(i * 7 + 1));
        own[1] = (char)(i + 3);
        CHECK(!copy(b, in, BUF, PG, 0) && !copy(b, BUF, page[1023 - i], PG, 1) && p[(1023 - i) * PG + 1] == (char)(i + 3));
        p[(1023 - i) * PG] = (char)((1023 - i) * 7 + 1);
    }
    b->take_back(b->at, p, n);
    CHECK(v->iova.left == left && p[PG] == 8); /* it is still there for us */
    p[PG] = 9;
    CHECK(!b->lend(b->at, p + PG, 4 * PG, twice, why)); /* and can be lent again */
    CHECK(!copy(b, twice[0], BUF, PG, 0) && !copy(b, BUF, in, PG, 1) && own[0] == 9);
    b->take_back(b->at, p + PG, 4 * PG);
    CHECK(v->iova.left == left);
    munmap(q, (6 << 20) + BIG);
    CHECK(b->lend(b->at, p, 2 * PG, twice, why) && *why); /* nothing is there */
    CHECK(v->iova.left == left);
    printf("t_vfio: memory of the program's\n");
    return 0;
}
/* the card's memory: as a whole, and parts of it where the program wants them */
static int memory(struct gsp_bus *b, const char *addr)
{
    char why[256] = "", *to = (char *)0x3000000000;
    vram_bar = 2;
    if (gsp_vfio_open(b, addr, why)) return printf("t_vfio: %s\n", why), 1;
    size_t n = b->vram_size;
    volatile gsp_u32 *w = b->vram;
    CHECK(w && n == 64 << 20);
    printf("t_vfio: its memory, writes %s\n", b->combined ? "combined" : "one at a time");
    for (size_t i = 0; i < n / 4; i += 64) w[i] = (gsp_u32)i * 2654435761u;
    __sync_synchronize();
    for (size_t i = 0; i < n / 4; i += 64) CHECK(w[i] == (gsp_u32)i * 2654435761u);
    CHECK(!b->look(b->at, to, 6 << 20, 1 << 20));
    volatile gsp_u32 *l = (void *)to;
    for (size_t i = 0; i < 1 << 18; i += 64) CHECK(l[i] == (gsp_u32)(i + (6 << 18)) * 2654435761u);
    l[5] = 1234, __sync_synchronize();
    CHECK(w[(6 << 18) + 5] == 1234);
    CHECK(b->look(b->at, to + PG, 0, PG)); /* something is there already */
    CHECK(b->look(b->at, to + (2 << 20), n, PG) && b->look(b->at, to + (2 << 20), n - PG, 2 * PG) && b->look(b->at, to + (2 << 20), ~0ull - PG + 1, PG));
    CHECK(!b->look(b->at, to + (2 << 20), n - PG, PG));
    CHECK(((volatile gsp_u32 *)(to + (2 << 20)))[0] == (gsp_u32)((n - PG) / 4) * 2654435761u);
    /* a child lets go of it, and the parent still has it */
    fflush(stdout);
    int st = -1, child = fork();
    if (!child) gsp_vfio_forget(b), _exit(b->at != 0);
    CHECK(waitpid(child, &st, 0) == child && !st && w[64] == 64 * 2654435761u && l[5] == 1234 && !b->master(b->at, 1) && !b->master(b->at, 0));
    CHECK(!munmap(to, 1 << 20) && !munmap(to + (2 << 20), PG));
    gsp_vfio_close(b);
    if (gsp_vfio_open(b, addr, why)) return printf("t_vfio: again: %s\n", why), 1;
    CHECK(b->vram && b->vram_size == n);
    gsp_vfio_close(b);
    return vram_bar = 1, 0;
}
int main(int argc, char **argv)
{
    static gsp_u64 one[512], many[1024], more[16];
    char why[256] = "";
    struct gsp_bus b;
    if (argc < 2 || argc > 4) return 2;
    if (gsp_vfio_open(&b, argv[1], why)) return printf("t_vfio: %s\n", why), 1;
    CHECK(!b.vram && !b.vram_size);
    printf("t_vfio: %s an I/O MMU\n", ((struct vfio *)b.at)->noiommu ? "without" : "with");
    CHECK((b.rd(b.at, 0) & 0xffff) == 0xed && b.cfg(b.at, 0, 4) == 0x11e81234 && b.cfg(b.at, 0, 2) == 0x1234 && b.bar[0]);
    b.wr(b.at, 4, 0x12345678);
    CHECK(b.rd(b.at, 4) == ~0x12345678u);
    char *p = b.dma(b.at, 512 * 1024, 1, one, why);
    if (!p) return printf("t_vfio: together: %s\n", why), 1;
    char *q = b.dma(b.at, 4 << 20, 0, many, why);
    if (!q) return printf("t_vfio: apart: %s\n", why), 1;
    for (int i = 1; i < 128; i++) CHECK(one[i] == one[0] + (gsp_u64)i * PG);
    for (int i = 0; i < 1024; i++) for (int k = 0; k < 4; k++) CHECK(!(many[i] & (PG - 1)) && (i == k || many[i] != many[k]));
    for (int i = 0; i < 4 << 20; i++) CHECK(!q[i]);
    /* the card sees each page where it is said to be: page i of the one goes through it to page 1000 - i * 7 of the other */
    CHECK(!b.master(b.at, 1));
    for (int i = 0; i < 128; i += 9) {
        for (int k = 0; k < PG; k++) p[i * PG + k] = (char)(i * 31 + k * 7 + (k >> 8));
        CHECK(!copy(&b, one[i], BUF, PG, 0) && !copy(&b, BUF, many[1000 - i * 7], PG, 1));
        CHECK(!memcmp(p + i * PG, q + (1000 - i * 7) * PG, PG));
    }
    if (lent(&b, one[0], p)) return 1;
    /* and none once it may not */
    CHECK(!b.master(b.at, 0));
    q[0] = 77, copy(&b, BUF, many[0], PG, 1);
    CHECK(q[0] == 77);
    printf("t_vfio: reset: %d\n", b.reset(b.at));
    /* what is given back can be had again */
    b.dma_free(b.at, p, 512 * 1024), b.dma_free(b.at, q, 4 << 20);
    for (int i = 0; i < 100; i++) {
        p = b.dma(b.at, 64 * 1024, 1, more, why);
        if (!p) return printf("t_vfio: again: %s\n", why), 1;
        CHECK(!p[0] && !p[65535]);
        p[0] = p[65535] = 1, b.dma_free(b.at, p, 64 * 1024);
    }
    /* more of them than one would think: with an I/O MMU each in one piece for the card, the large ones for large pages,
       and all addresses are free again at the end */
    static struct { char *p; gsp_u64 at; size_t n; } a[300];
    struct vfio *v = b.at;
    gsp_u64 left = v->iova.left;
    for (int r = 0; r < 3; r++) {
        for (int i = r; i < 300; i += r + 1) {
            if (a[i].p) continue;
            a[i].n = i % 50 ? (size_t)(i % 7 + 1) * PG : i % 100 ? 4 << 20 : 64 * 1024;
            if (!(a[i].p = b.dma(b.at, a[i].n, 0, many, why))) return printf("t_vfio: %d: %s\n", i, why), 1;
            a[i].at = many[0], a[i].p[a[i].n - 1] = 1;
            for (size_t k = 1; !v->noiommu && k < a[i].n / PG; k++) CHECK(many[k] == many[0] + k * PG);
            CHECK(v->noiommu || !(many[0] % (a[i].n > 1 << 20 ? 2 << 20 : a[i].n >= 65536 ? 65536 : PG)));
            for (int k = 0; !v->noiommu && k < 300; k++) CHECK(k == i || !a[k].p || a[k].at + a[k].n <= a[i].at || a[i].at + a[i].n <= a[k].at);
        }
        for (int i = 0; i < 300; i += r == 2 ? 1 : 3) if (a[i].p) b.dma_free(b.at, a[i].p, a[i].n), a[i].p = 0;
    }
    CHECK(v->iova.left == left && !v->nmap && v->iova.n == 1);
    gsp_u64 t = b.now(b.at);
    b.wait(b.at, 20000), t = b.now(b.at) - t;
    CHECK(t >= 20000 && t < 2000000);
    gsp_vfio_close(&b);
    if (gsp_vfio_open(&b, argv[1], why)) return printf("t_vfio: again: %s\n", why), 1;
    gsp_vfio_close(&b);
    if (argc > 2) {
        if (gsp_vfio_open(&b, argv[2], why)) return printf("t_vfio: %s\n", why), 1;
        CHECK(b.vram && b.vram_size == 4096 && *(volatile gsp_u32 *)b.vram == 1 && b.bar[1]);
        gsp_vfio_close(&b);
        printf("t_vfio: BAR1 is there\n");
    }
    if (argc > 3 && memory(&b, argv[3])) return 1;
    CHECK(!gsp_vfio_count());
    CHECK(gsp_vfio_open(&b, "#0", why) && strstr(why, "no NVIDIA GPU"));
    CHECK(gsp_vfio_open(&b, "0000:77:00.0", why));
    printf("t_vfio: ok\n");
    return 0;
}
