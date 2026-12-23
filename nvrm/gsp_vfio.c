/* gsp_vfio.c - a card that VFIO gives to the program, as a struct gsp_bus (gsp.h). Two ways:
     with an I/O MMU (Linux, /dev/vfio/N): the card sees what is mapped for it, at addresses of our choice: in one
     piece, however scattered the memory is, and so that large pages of the card's fit;
     without (micros; or Linux with enable_unsafe_noiommu_mode, /dev/vfio/noiommu-N): the card sees memory as it is, and
     /proc/self/pagemap says where a page is. Several pages together are parts of one 2 MB page. micros uses those by
     itself; Linux has to be asked (vm.nr_hugepages).
   The numbers and layouts are those of linux/vfio.h, which not every C library comes with. */
#define _GNU_SOURCE
#include "gsp.h"
#include "ranges.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef gsp_u32 u32;
typedef gsp_u64 u64;
/* From 4 GB on: below are addresses that some I/O MMUs keep for interrupts. 39 bits are what the smallest of them have. */
#ifndef IOVA_LOW
#define IOVA_LOW (4ull << 30)
#endif
#define IOVA_END (1ull << 39)
#ifndef VRAM_BAR
#define VRAM_BAR 1
#endif
enum {
    VFIO_SET_IOMMU = 0x3b66, VFIO_GROUP_STATUS, VFIO_GROUP_SET, VFIO_GROUP_UNSET, VFIO_GROUP_DEVICE, VFIO_INFO, VFIO_REGION,
    VFIO_RESET = 0x3b6f, VFIO_MAP_DMA = 0x3b71, VFIO_UNMAP_DMA,
    VFIO_TYPE1 = 1, VFIO_NOIOMMU = 8, VFIO_CONFIG = 7, PG = 4096, BIG = 2 << 20
};
struct vfio {
    int box, group, dev, noiommu, pagemap;
    volatile u32 *reg;
    size_t reg_size;
    off_t reg_at;
    off_t config;
    volatile void *vram;
    size_t vram_size;
    int vram_fd;    /* where it is mapped from, and from which offset on */
    off_t vram_at;
    struct ranges iova; /* the addresses that nothing is mapped at */
    char *big;      /* a 2 MB page, how much of it is given out, and in how many pieces */
    size_t used;
    int pieces;
    struct mapped { void *p; u64 iova; } *map; /* what is mapped where */
    int nmap, map_room;
};

static u32 bus_rd(void *at, u32 r)
{
    struct vfio *v = at;
    return r / 4 < v->reg_size / 4 ? v->reg[r / 4] : 0xffffffff;
}
static void bus_wr(void *at, u32 r, u32 x)
{
    struct vfio *v = at;
    if (r / 4 < v->reg_size / 4) v->reg[r / 4] = x;
}
static u32 bus_cfg(void *at, unsigned off, unsigned n)
{
    struct vfio *v = at;
    u32 x = 0;
    return n <= 4 && pread(v->dev, &x, n, v->config + off) == (ssize_t)n ? x : 0xffffffff;
}
static int bus_master(void *at, int on) /* the command register: bit 1 the BARs, bit 2 to reach memory */
{
    struct vfio *v = at;
    unsigned short x = 0;
    if (pread(v->dev, &x, 2, v->config + 4) != 2) return -1;
    x = (unsigned short)(on ? x | 6 : (x | 2) & ~4);
    if (pwrite(v->dev, &x, 2, v->config + 4) != 2 || pread(v->dev, &x, 2, v->config + 4) != 2) return -1;
    return (x >> 2 & 1) == !!on ? 0 : -1;
}
static int bus_reset(void *at) { return ioctl(((struct vfio *)at)->dev, VFIO_RESET, 0) ? -1 : 0; }
static void bus_wait(void *at, unsigned us)
{
    struct timespec t = {us / 1000000, (long)(us % 1000000) * 1000};
    (void)at;
    while (nanosleep(&t, &t) && errno == EINTR) {}
}
static u64 bus_now(void *at)
{
    struct timespec t;
    (void)at;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000 + (u64)t.tv_nsec / 1000;
}

/* where each page of [p, p + n) is, for the card: 0, or -1 (somewhere that cannot be known) */
static int where(struct vfio *v, char *p, size_t n, u64 *page)
{
    for (size_t i = 0; i < n / PG; i++) {
        u64 e = 0;
        if (pread(v->pagemap, &e, 8, (off_t)(((uintptr_t)p / PG + i) * 8)) != 8 || !(e >> 63) || !(e & ((1ull << 55) - 1))) return -1;
        page[i] = (e & ((1ull << 55) - 1)) * PG;
    }
    return 0;
}
static void stay(void *p, size_t n) { syscall(149 /* mlock: not in every C library */, p, n); }
static char *pages(size_t n, int flags) /* there from now on, and not shared with children: a page must stay where it is */
{
    char *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    if (p == MAP_FAILED) return 0;
    madvise(p, n, MADV_DONTFORK);
    stay(p, n);
    memset(p, 0, n);
    return p;
}
static char *big_page(struct vfio *v) /* 2 MB in one piece */
{
    static u64 page[BIG / PG];
    char *p = pages(BIG, MAP_HUGETLB);
    if (!p) { /* (perhaps the system does it by itself, where the address allows it) */
        char *q = mmap(0, 2 * BIG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (q == MAP_FAILED) return 0;
        p = q + (BIG - (uintptr_t)q % BIG) % BIG;
        if (p > q) munmap(q, (size_t)(p - q));
        munmap(p + BIG, (size_t)(q + BIG - p));
        if (mmap(p, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) return 0;
        madvise(p, BIG, MADV_HUGEPAGE);
        madvise(p, BIG, MADV_DONTFORK);
        stay(p, BIG);
        memset(p, 0, BIG);
    }
    if (!where(v, p, BIG, page)) {
        size_t i = 1;
        while (i < BIG / PG && page[i] == page[0] + i * PG) i++;
        if (i == BIG / PG) return p;
    }
    munmap(p, BIG);
    return 0;
}
static u64 room(struct vfio *v, u64 p, u64 n);
/* [p, p + n) for the card */
static int bus_lend(void *at, void *p, size_t n, u64 *page, char *why)
{
    struct vfio *v = at;
    if (v->noiommu) {
        stay(p, n);
        return where(v, p, n, page) ? snprintf(why, 256, "/proc/self/pagemap does not say where it is (it does to root)"), -1 : 0;
    }
    struct mapped *t = v->map;
    if (v->nmap == v->map_room && (t = realloc(v->map, (size_t)(v->map_room + 64) * 2 * sizeof *t))) v->map = t, v->map_room = (v->map_room + 64) * 2;
    if (!t) return snprintf(why, 256, "no memory"), -1;
    for (;;) {
        u64 iova = room(v, (uintptr_t)p, n);
        if (!iova) return snprintf(why, 256, "no addresses for the card"), -1;
        int bad = gsp_vfio_map(v->box, p, n, iova, why);
        if (bad > 0) continue; /* (somebody's who ended: another one, then) */
        if (bad) return ranges_give(&v->iova, iova, n), -1;
        t[v->nmap].p = p, t[v->nmap++].iova = iova;
        for (size_t i = 0; i < n / PG; i++) page[i] = iova + i * PG;
        return 0;
    }
}
static void bus_take_back(void *at, void *p, size_t n)
{
    struct vfio *v = at;
    for (int k = v->nmap - 1; k >= 0; k--)
        if (v->map[k].p == p) {
            struct { u32 argsz, flags; u64 iova, size; } m = {sizeof m, 0, v->map[k].iova, n};
            if (!ioctl(v->box, VFIO_UNMAP_DMA, &m)) ranges_give(&v->iova, v->map[k].iova, n);
            v->map[k] = v->map[--v->nmap];
            break;
        }
}
static int bus_look(void *at, void *to, u64 off, size_t n)
{
    struct vfio *v = at;
    if (off >= v->vram_size || n > v->vram_size - off) return -1;
    void *p = mmap(to, n, PROT_READ | PROT_WRITE, MAP_SHARED | 0x100000 /* MAP_FIXED_NOREPLACE */, v->vram_fd, v->vram_at + (off_t)off);
    if (p == MAP_FAILED) return -1;
    if (p != to) return munmap(p, n), -1;
    madvise(p, n, MADV_DONTFORK);
    return 0;
}
/* ---- for a server and its clients ---- */
static int bus_file(void *at, int which, u64 *off)
{
    struct vfio *v = at;
    *off = which == GSP_FILE_VRAM ? (u64)v->vram_at : which == GSP_FILE_DOOR ? (u64)v->reg_at + (GSP_DOORBELL & ~(PG - 1u)) : 0;
    return which == GSP_FILE_VRAM ? v->vram_fd : which == GSP_FILE_DOOR ? v->dev : v->noiommu ? -1 : v->box;
}
static u64 room(struct vfio *v, u64 p, u64 n) /* addresses for the card; as far from a multiple of 2 MB as p, so that large pages fit */
{
    u64 past = n >= BIG ? p % BIG : 0, at = ranges_find(&v->iova, n + past, n >= BIG ? BIG : n >= 16 * PG ? 16 * PG : PG, IOVA_LOW, IOVA_END, 0);
    return at == RANGES_NONE || ranges_take(&v->iova, at + past, n) ? 0 : at + past;
}
static u64 bus_room(void *at, u64 p, u64 n) { return room(at, p, n); }
static void bus_room_back(void *at, u64 iova, u64 n)
{
    struct vfio *v = at;
    gsp_vfio_unmap(v->box, 0, n, iova), ranges_give(&v->iova, iova, n);
}
int gsp_vfio_map(int box, void *p, u64 size, u64 iova, char *why)
{
    struct { u32 argsz, flags; u64 vaddr, iova, size; } m = {sizeof m, 3 /* to read and write */, (uintptr_t)p, iova, size};
    if (!ioctl(box, VFIO_MAP_DMA, &m)) return 0;
    return errno == EEXIST ? 1 : (snprintf(why, 256, "%s (is it more than ulimit -l allows?)", strerror(errno)), -1);
}
void gsp_vfio_unmap(int box, void *p, u64 size, u64 iova)
{
    struct { u32 argsz, flags; u64 iova, size; } m = {sizeof m, 0, iova, size};
    (void)p, ioctl(box, VFIO_UNMAP_DMA, &m);
}
int gsp_vfio_where(void *p, u64 size, u64 *page, char *why)
{
    struct vfio v = {.pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC)};
    stay(p, (size_t)size);
    int bad = v.pagemap < 0 || where(&v, p, (size_t)size, page);
    if (v.pagemap >= 0) close(v.pagemap);
    return bad ? snprintf(why, 256, "/proc/self/pagemap does not say where it is (it does to root)"), -1 : 0;
}
void gsp_vfio_nowhere(void *p, u64 size) { (void)p, (void)size; }
static void *bus_dma(void *at, size_t n, int together, u64 *page, char *why)
{
    struct vfio *v = at;
    char *p;
    if (v->noiommu && together && n > PG) {
        if (n > BIG || (v->big && n > BIG - v->used)) return snprintf(why, 256, "there is no more in one piece"), (void *)0;
        if (!v->big && !(v->big = big_page(v))) return snprintf(why, 256, "no 2 MB page (as root: sysctl vm.nr_hugepages=8), or /proc/self/pagemap does not say where it is (it does to root)"), (void *)0;
        p = v->big + v->used;
        if (where(v, p, n, page)) return snprintf(why, 256, "a page is nowhere"), (void *)0;
        return v->used += n, v->pieces++, p;
    }
    if (!(p = pages(n, 0))) return snprintf(why, 256, "%s", strerror(errno)), (void *)0;
    if (!bus_lend(v, p, n, page, why)) return p;
    munmap(p, n);
    return 0;
}
static void bus_dma_free(void *at, void *p, size_t n)
{
    struct vfio *v = at;
    if (v->big && (char *)p >= v->big && (char *)p < v->big + BIG) { /* (it is one again when all of it is back) */
        memset(p, 0, n);
        if (!--v->pieces) v->used = 0;
        return;
    }
    bus_take_back(v, p, n);
    munmap(p, n);
}

static u64 sys(const char *addr, const char *name)
{
    char path[128], t[32] = "";
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%.16s/%.32s", addr, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return ~0ull;
    ssize_t k = read(fd, t, sizeof t - 1);
    close(fd);
    return k > 0 ? strtoull(t, 0, 16) : ~0ull;
}
static int by_name(const void *a, const void *b) { return strcmp(a, b); }
/* the NVIDIA GPUs that vfio has, by their addresses: how many */
static int cards(char name[64][16])
{
    char path[128], to[256];
    int k = 0;
    DIR *d = opendir("/sys/bus/pci/devices");
    for (struct dirent *e; d && (e = readdir(d)) && k < 64;) {
        if (e->d_name[0] == '.' || strlen(e->d_name) > 15 || sys(e->d_name, "vendor") != 0x10de || sys(e->d_name, "class") >> 16 != 3) continue;
        snprintf(path, sizeof path, "/sys/bus/pci/devices/%.16s/driver", e->d_name); /* (micros has no such file) */
        ssize_t n = readlink(path, to, sizeof to - 1);
        if (n > 0 && (to[n] = 0, !strstr(to, "/vfio-pci"))) continue;
        snprintf(path, sizeof path, "/sys/bus/pci/devices/%.16s/iommu_group", e->d_name);
        if ((n = readlink(path, to, sizeof to - 1)) <= 0) continue;
        to[n] = 0;
        const char *group = strrchr(to, '/') ? strrchr(to, '/') + 1 : to;
        snprintf(path, sizeof path, "/dev/vfio/%.32s", group);
        if (access(path, F_OK)) snprintf(path, sizeof path, "/dev/vfio/noiommu-%.32s", group);
        if (!access(path, F_OK)) snprintf(name[k++], 16, "%.15s", e->d_name);
    }
    if (d) closedir(d);
    qsort(name, (size_t)k, 16, by_name);
    return k;
}
int gsp_vfio_count(void)
{
    char name[64][16];
    return cards(name);
}
static int find(unsigned n, char addr[16]) /* the n-th of them */
{
    char name[64][16];
    return (int)n < cards(name) ? memcpy(addr, name[n], 16), 0 : -1;
}
int gsp_vfio_name(const char *addr, char name[16])
{
    if (addr[0] == '#') return find((unsigned)atoi(addr + 1), name);
    return snprintf(name, 16, "%.15s", addr), strchr(addr, '/') ? -1 : 0;
}
static int give_up(struct vfio *v, char *why, const char *what)
{
    snprintf(why, 256, "%s: %s", what, strerror(errno));
    struct gsp_bus b = {.at = v};
    gsp_vfio_close(&b);
    return -1;
}
int gsp_vfio_open(struct gsp_bus *b, const char *addr, char *why)
{
    struct { u32 argsz, flags, index, cap; u64 size, offset; } r = {.argsz = sizeof r, .index = 0};
    char path[128], to[256], a[16];
    struct vfio *v = calloc(1, sizeof *v);
    if (!v) return snprintf(why, 256, "no memory"), -1;
    v->box = v->group = v->dev = v->pagemap = v->vram_fd = -1;
    if (ranges_give(&v->iova, IOVA_LOW, IOVA_END - IOVA_LOW)) return free(v), snprintf(why, 256, "no memory"), -1;
    errno = ENODEV;
    if (addr[0] != '#') snprintf(a, sizeof a, "%.15s", addr);
    else if (find((unsigned)atoi(addr + 1), a)) return give_up(v, why, "no NVIDIA GPU that vfio-pci has");
    memset(b, 0, sizeof *b);
    b->at = v;
    if (sscanf(a, "%x:%x:%x.%x", &b->domain, &b->bus, &b->dev, &b->fn) != 4) return errno = EINVAL, give_up(v, why, a);
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/iommu_group", a);
    ssize_t n = readlink(path, to, sizeof to - 1);
    if (n < 0) return give_up(v, why, "it is not vfio-pci's (micros: `vfio` on the kernel's command line)");
    to[n] = 0;
    const char *group = strrchr(to, '/') ? strrchr(to, '/') + 1 : to;
    if ((v->box = open("/dev/vfio/vfio", O_RDWR | O_CLOEXEC)) < 0) return give_up(v, why, "/dev/vfio/vfio");
    snprintf(path, sizeof path, "/dev/vfio/%.32s", group);
    if ((v->group = open(path, O_RDWR | O_CLOEXEC)) < 0 && errno == ENOENT) {
        snprintf(path, sizeof path, "/dev/vfio/noiommu-%.32s", group);
        v->noiommu = 1, v->group = open(path, O_RDWR | O_CLOEXEC);
    }
    if (v->group < 0) return give_up(v, why, errno == EBUSY ? "a program has it (for more than one at a time: nvgsp serve)" : path);
    if (ioctl(v->group, VFIO_GROUP_SET, &v->box)) return give_up(v, why, "its group cannot be had (is all of it vfio-pci's? the card's sound, too)");
    if (ioctl(v->box, VFIO_SET_IOMMU, v->noiommu ? VFIO_NOIOMMU : VFIO_TYPE1)) return give_up(v, why, "the I/O MMU");
    if ((v->dev = ioctl(v->group, VFIO_GROUP_DEVICE, a)) < 0) return give_up(v, why, "the card cannot be had");
    if (v->noiommu && (v->pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC)) < 0) return give_up(v, why, "/proc/self/pagemap");
    if (ioctl(v->dev, VFIO_REGION, &r)) return give_up(v, why, "its registers (BAR0)");
    v->reg_size = r.size, v->reg_at = (off_t)r.offset;
    v->reg = mmap(0, r.size, PROT_READ | PROT_WRITE, MAP_SHARED, v->dev, (off_t)r.offset);
    if (v->reg == MAP_FAILED) return v->reg = 0, give_up(v, why, "its registers (BAR0)");
    madvise((void *)v->reg, v->reg_size, MADV_DONTFORK);
    r.argsz = sizeof r, r.index = VFIO_CONFIG;
    if (ioctl(v->dev, VFIO_REGION, &r)) return give_up(v, why, "its configuration space");
    v->config = (off_t)r.offset;
    if (bus_master(v, 0)) return give_up(v, why, "its command register"); /* (and the registers answer) */
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/resource", a);
    FILE *f = fopen(path, "r");
    if (!f) return give_up(v, why, path);
    u64 size = 0;
    for (int i = 0; i < 6; i++) {
        u64 at, last, flags;
        if (fscanf(f, "%llx %llx %llx", &at, &last, &flags) != 3) continue;
        b->bar[i] = at;
        if (i == VRAM_BAR && at && flags & 0x200 /* memory */ && last - at >= PG - 1) size = last - at + 1;
    }
    fclose(f);
    /* BAR1, the card's memory, or a part of it. As a file of the card's it can be had with writes combined, a line at a
       time; vfio has it only one write at a time, which is much slower. (Not both: the CPU's two ways of looking at
       one place must be the same.) Without it the firmware can still be started. */
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/resource%d_wc", a, VRAM_BAR);
    if (size && (v->vram_fd = open(path, O_RDWR | O_CLOEXEC)) >= 0) {
        v->vram = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, v->vram_fd, 0);
        if (v->vram == MAP_FAILED) v->vram = 0, close(v->vram_fd), v->vram_fd = -1;
        else v->vram_size = size, b->combined = 1;
    }
    r.argsz = sizeof r, r.index = VRAM_BAR, r.flags = 0, r.size = 0;
    if (!v->vram && !ioctl(v->dev, VFIO_REGION, &r) && r.size >= PG && r.flags & 4 /* it can be mapped */) {
        v->vram = mmap(0, r.size, PROT_READ | PROT_WRITE, MAP_SHARED, v->dev, (off_t)r.offset);
        if (v->vram == MAP_FAILED) v->vram = 0;
        else v->vram_size = r.size, v->vram_fd = v->dev, v->vram_at = (off_t)r.offset;
    }
    if (v->vram) madvise((void *)v->vram, v->vram_size, MADV_DONTFORK);
    b->vram = v->vram, b->vram_size = v->vram_size;
    b->rd = bus_rd, b->wr = bus_wr, b->cfg = bus_cfg, b->master = bus_master, b->reset = bus_reset;
    b->dma = bus_dma, b->dma_free = bus_dma_free, b->lend = bus_lend, b->take_back = bus_take_back, b->look = bus_look, b->wait = bus_wait, b->now = bus_now;
    b->file = bus_file;
    if (!v->noiommu) b->room = bus_room, b->room_back = bus_room_back;
    return 0;
}
static void leave(struct gsp_bus *b)
{
    struct vfio *v = b->at;
    if (v->vram_fd >= 0 && v->vram_fd != v->dev) close(v->vram_fd);
    if (v->dev >= 0) close(v->dev);
    if (v->group >= 0) close(v->group);
    if (v->box >= 0) close(v->box);
    if (v->pagemap >= 0) close(v->pagemap);
    free(v->iova.r), free(v->map), free(v), b->at = 0;
}
void gsp_vfio_close(struct gsp_bus *b)
{
    struct vfio *v = b->at;
    int saved = errno;
    if (!v) return;
    if (v->dev >= 0) bus_master(v, 0);
    if (v->reg) munmap((void *)v->reg, v->reg_size);
    if (v->vram) munmap((void *)v->vram, v->vram_size);
    if (v->big) munmap(v->big, BIG);
    leave(b), errno = saved;
}
void gsp_vfio_forget(struct gsp_bus *b) { if (b->at) leave(b); } /* (what is mapped is not there in a child) */
