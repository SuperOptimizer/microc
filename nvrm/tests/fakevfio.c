/* tests/fakevfio.c - see fakevfio.h. */
#define _GNU_SOURCE
#include "fakevfio.h"
#include "vadd_cubin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

int fakevfio_count = 1, fakevfio_bad, fakevfio_forgot, fakevfio_left;
struct fake *fakevfio_card[4];
void (*fakevfio_new)(struct fake *f, int n);

/* What clients give the card of their own: here and in all processes that were forked since fakevfio_share. A client puts pages of a
   file in the place of its memory, and the card's process has all of that file. */
enum { MOST = 4096, PG = 4096, PAGES = 32768 };
static struct common {
    int flat;                                    /* there is no I/O MMU */
    volatile gsp_u32 trouble;                        /* what goes wrong with the card (enum fake_fault), once */
    volatile int get[4];                         /* (for fakevfio_look) */
    volatile int lock;
    gsp_u32 next;                                    /* the first page that was never used (without an I/O MMU) */
    struct lent { volatile int used; int pid; gsp_u64 page, n, at; } lent[MOST];
} *all;
static char *pages;
static int pages_file;
static volatile gsp_u32 *door;
static int door_file = -1;
static gsp_u64 room_at;
static struct { gsp_u64 at, n; } back[64]; /* addresses that came back: they are given out again at once */
void fakevfio_share(int flat)
{
    if (!all && (all = mmap(0, sizeof *all, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0)) == MAP_FAILED) perror("fakevfio"), exit(2);
    if (!pages && ((pages_file = memfd_create("lent", MFD_CLOEXEC)) < 0 || ftruncate(pages_file, (off_t)PAGES * PG)
        || (pages = mmap(0, (size_t)PAGES * PG, PROT_READ | PROT_WRITE, MAP_SHARED, pages_file, 0)) == MAP_FAILED)) perror("fakevfio"), exit(2);
    memset(all, 0, sizeof *all), all->flat = flat;
}
static void lock(void) { while (__sync_lock_test_and_set(&all->lock, 1)) usleep(10); }
static void unlock(void) { __sync_lock_release(&all->lock); }
static char *page(gsp_u64 n)
{
    static int last;
    for (int k = 0, i = last; k < MOST; k++, i = (i + 1) % MOST) {
        struct lent *l = &all->lent[i];
        if (l->used && n >= l->page && n < l->page + l->n) return last = i, pages + (l->at + n - l->page) * PG; /* (they stay when its process ends, as the real one's do) */
    }
    return 0;
}
static int give(void *p, gsp_u64 size, gsp_u64 at) /* at: 0: anywhere; how: 0, 1: something is there, -1 */
{
    int i, bad = 0;
    gsp_u64 where = 0;
    lock();
    gsp_u64 first = at ? (at - fake_foreign_at()) / PG : all->next;
    for (i = 0; i < MOST; i++) if (all->lent[i].used && first < all->lent[i].page + all->lent[i].n && all->lent[i].page < first + size / PG) bad = 1;
    for (i = 0; i < MOST && all->lent[i].used; i++) {}
    if (i == MOST) bad = -1;
    for (int k = 0; k < MOST; k++) if (all->lent[k].used && where < all->lent[k].at + all->lent[k].n && all->lent[k].at < where + size / PG) where = all->lent[k].at + all->lent[k].n, k = -1;
    if (where + size / PG > PAGES) printf("FAIL fakevfio: too little room for what is lent\n"), bad = -1;
    if (!bad) {
        struct lent *l = &all->lent[i];
        if (!at) all->next += (gsp_u32)(size / PG) + 1;
        l->pid = getpid(), l->page = first, l->n = size / PG, l->at = where, memcpy(pages + where * PG, p, size), __sync_synchronize(), l->used = 1;
    }
    unlock();
    if (bad) return bad;
    if (mmap(p, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, pages_file, (off_t)(where * PG)) != p) perror("fakevfio"), exit(2);
    return i << 2;
}
static void take(void *p, gsp_u64 size, gsp_u64 first)
{
    for (int i = 0; i < MOST; i++) {
        struct lent *l = &all->lent[i];
        if (!l->used || l->page != first || l->n != size / PG) continue;
        if (p) { /* (its own again) */
            char *t = malloc(size);
            memcpy(t, p, size);
            if (mmap(p, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) perror("fakevfio"), exit(2);
            memcpy(p, t, size), free(t);
        }
        l->used = 0;
        return;
    }
    if (p) printf("FAIL %p is not mapped for the card\n", p), fakevfio_bad++;
}
int gsp_vfio_map(int box, void *p, gsp_u64 size, gsp_u64 iova, char *why)
{
    int k = fcntl(box, F_GETFD) < 0 ? -1 : give(p, size, iova);
    return k < 0 ? snprintf(why, 256, "none"), -1 : k == 1;
}
void gsp_vfio_unmap(int box, void *p, gsp_u64 size, gsp_u64 iova) { (void)box, take(p, size, (iova - fake_foreign_at()) / PG); }
int gsp_vfio_where(void *p, gsp_u64 size, gsp_u64 *to, char *why)
{
    int k = give(p, size, 0);
    if (k < 0) return snprintf(why, 256, "none"), -1;
    for (gsp_u64 i = 0; i < size / PG; i++) to[i] = fake_foreign_at() + (all->lent[k >> 2].page + i) * PG;
    return 0;
}
void gsp_vfio_nowhere(void *p, gsp_u64 size)
{
    for (int i = 0; i < MOST; i++) if (all->lent[i].used && all->lent[i].pid == getpid() && all->lent[i].n == size / PG) {
        char *q = pages + all->lent[i].at * PG, was = *q; /* (is it that one?) */
        *q = (char)~was;
        int is = *(volatile char *)p == (char)~was;
        *q = was;
        if (is) { take(p, size, all->lent[i].page); return; }
    }
    printf("FAIL %p is not lent\n", p), fakevfio_bad++;
}
static int file(void *at, int which, gsp_u64 *off)
{
    *off = 0;
    return which == GSP_FILE_VRAM ? fake_file(at) : which == GSP_FILE_DOOR || !all->flat ? door_file : -1;
}
static gsp_u64 room(void *at, gsp_u64 p, gsp_u64 n)
{
    gsp_u64 past = n >= 2 << 20 ? p % (2 << 20) : 0, a = room_at;
    (void)at;
    for (int i = 0; i < 64; i++) if (back[i].n == n && (n < 2 << 20 || back[i].at % (2 << 20) == past)) return back[i].n = 0, back[i].at;
    if (!a) a = fake_foreign_at() + ((gsp_u64)1 << 32);
    if (n >= 2 << 20) a = ((a + (2 << 20) - 1) & ~(gsp_u64)((2 << 20) - 1)) + past;
    return room_at = a + n + PG, a;
}
static void room_back(void *at, gsp_u64 iova, gsp_u64 n)
{
    static int next;
    char path[64];
    for (int i = 0; i < MOST; i++) if (all->lent[i].used && all->lent[i].page == (iova - fake_foreign_at()) / PG) {
        char c;
        snprintf(path, sizeof path, "/proc/%d/maps", all->lent[i].pid); /* (one that ends has no memory any more, but may have files) */
        int f = open(path, O_RDONLY | O_CLOEXEC), lives = f >= 0 && read(f, &c, 1) == 1;
        if (f >= 0) close(f);
        if (lives) printf("FAIL a client gives addresses back that it still uses\n"), fakevfio_bad++;
    }
    gsp_vfio_unmap(0, 0, n, iova), fake_away(at, iova, n);
    back[next].at = iova, back[next].n = n, next = (next + 1) % 64;
}
void fakevfio_trouble(unsigned what) { all->trouble = what; }
int fakevfio_look(int what) { return all->get[what]; }
static unsigned tick(void *at)
{
    static unsigned quiet;
    static const char *const name[] = {"objects", "pages", "launches", "stops"};
    if (all->trouble) fake_set(at, "fault", all->trouble), all->trouble = 0;
    for (int i = 0; i < 4; i++) all->get[i] = fake_get(at, name[i]);
    gsp_u32 v = __sync_lock_test_and_set(&door[GSP_DOORBELL % PG / 4], 0);
    fake_rung(at, v);
    quiet = v ? 0 : quiet < 200 ? quiet + 1 : quiet;
    return quiet < 100 ? 0 : 1000;
}

int gsp_vfio_name(const char *addr, char name[16])
{
    int n = addr[0] == '#' ? atoi(addr + 1) : -1;
    return n < 0 || n >= fakevfio_count ? -1 : (snprintf(name, 16, "#%d", n), 0);
}
int gsp_vfio_count(void) { return fakevfio_count; }
int gsp_vfio_open(struct gsp_bus *b, const char *addr, char *why)
{
    int n = addr[0] == '#' ? atoi(addr + 1) : -1;
    memset(b, 0, sizeof *b);
    if (n < 0 || n >= fakevfio_count) return snprintf(why, 256, "there is no card %s", addr), -1;
    if (fakevfio_card[n]) return snprintf(why, 256, "card %s: somebody has it", addr), -1;
    struct fake *f = fakevfio_card[n] = fake_new();
    /* (where the sections .text.vadd and .text.empty are) */
    fake_code(f, (const char *)vadd_cubin + 0x500, 384, FAKE_VADD), fake_code(f, (const char *)vadd_cubin + 0x680, 128, FAKE_EMPTY);
    fake_set(f, "vram", 16384), fake_set(f, "dev", (unsigned)n);
    if (fakevfio_new) fakevfio_new(f, n);
    fake_bus(f, b);
    if (all) {
        if (door_file < 0 && ((door_file = memfd_create("door", MFD_CLOEXEC)) < 0 || ftruncate(door_file, PG) || (door = mmap(0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, door_file, 0)) == MAP_FAILED)) perror("fakevfio"), exit(2);
        fake_set(f, "channels", 1000), fake_foreign(f, page), b->file = file, b->tick = tick;
        if (!all->flat) b->room = room, b->room_back = room_back;
    }
    return 0;
}
void gsp_vfio_close(struct gsp_bus *b)
{
    for (int i = 0; i < 4; i++) if (fakevfio_card[i] && b->at == fakevfio_card[i]) {
        if (fake_get(b->at, "up") || fake_get(b->at, "master")) printf("FAIL a card is given back that still runs\n"), fakevfio_bad++;
        fakevfio_left = fake_get(b->at, "pages");
        fakevfio_bad += fake_get(b->at, "bad"), fake_del(b->at), fakevfio_card[i] = 0;
    }
    b->at = 0;
}
void gsp_vfio_forget(struct gsp_bus *b) { b->at = 0, fakevfio_forgot++; }
