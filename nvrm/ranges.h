/* ranges.h - which parts of a range of addresses are free: a sorted list. For the card's memory and for the addresses that
   it uses (gsp_mem.c), and for those that an I/O MMU translates (gsp_vfio.c). */
#ifndef RANGES_H
#define RANGES_H
#include <stdlib.h>
#include <string.h>

typedef unsigned long long ranges_u64;
#define RANGES_NONE (~0ull)
struct ranges {
    struct { ranges_u64 at, size; } *r; /* apart from each other, by address */
    int n, room;
    ranges_u64 left;                    /* all of them together */
};

static inline int ranges_room(struct ranges *f)
{
    if (f->n < f->room) return 0;
    void *p = realloc(f->r, (size_t)(f->room + 64) * 2 * sizeof *f->r);
    if (!p) return -1;
    return f->r = p, f->room = (f->room + 64) * 2, 0;
}
/* the first one that ends behind at */
static inline int ranges_from(const struct ranges *f, ranges_u64 at)
{
    int a = 0, b = f->n;
    while (a < b) {
        int k = (a + b) / 2;
        if (f->r[k].at + f->r[k].size > at) b = k;
        else a = k + 1;
    }
    return a;
}
/* [at, at + size) is free from now on: 0; -1: some of it was, or there is no memory */
static inline int ranges_give(struct ranges *f, ranges_u64 at, ranges_u64 size)
{
    int i = ranges_from(f, at);
    if (!size || (i < f->n && f->r[i].at < at + size)) return -1;
    int before = i && f->r[i - 1].at + f->r[i - 1].size == at, behind = i < f->n && f->r[i].at == at + size;
    if (before) {
        f->r[i - 1].size += size;
        if (behind) f->r[i - 1].size += f->r[i].size, memmove(f->r + i, f->r + i + 1, (size_t)(--f->n - i) * sizeof *f->r);
    } else if (behind) f->r[i].at = at, f->r[i].size += size;
    else {
        if (ranges_room(f)) return -1;
        memmove(f->r + i + 1, f->r + i, (size_t)(f->n++ - i) * sizeof *f->r), f->r[i].at = at, f->r[i].size = size;
    }
    return f->left += size, 0;
}
/* [at, at + size) is taken: 0; -1: not all of it is free, or there is no memory */
static inline int ranges_take(struct ranges *f, ranges_u64 at, ranges_u64 size)
{
    int i = ranges_from(f, at);
    if (!size || i == f->n || f->r[i].at > at || f->r[i].at + f->r[i].size - at < size) return -1;
    ranges_u64 before = at - f->r[i].at, behind = f->r[i].size - before - size;
    if (before && behind) {
        if (ranges_room(f)) return -1;
        memmove(f->r + i + 1, f->r + i, (size_t)(f->n++ - i) * sizeof *f->r), f->r[i].size = before;
        f->r[i + 1].at = at + size, f->r[i + 1].size = behind;
    } else if (before) f->r[i].size = before;
    else if (behind) f->r[i].at = at + size, f->r[i].size = behind;
    else memmove(f->r + i, f->r + i + 1, (size_t)(--f->n - i) * sizeof *f->r);
    return f->left -= size, 0;
}
/* where in [lo, hi) there is room for size at a multiple of align (a power of two): the lowest place, or the highest */
static inline ranges_u64 ranges_find(const struct ranges *f, ranges_u64 size, ranges_u64 align, ranges_u64 lo, ranges_u64 hi, int highest)
{
    for (int k = 0; k < f->n; k++) {
        int i = highest ? f->n - 1 - k : k;
        ranges_u64 a = f->r[i].at > lo ? f->r[i].at : lo, b = f->r[i].at + f->r[i].size < hi ? f->r[i].at + f->r[i].size : hi, at;
        a = (a + align - 1) & ~(align - 1);
        if (a >= b || b - a < size) continue;
        at = highest ? (b - size) & ~(align - 1) : a;
        return at;
    }
    return RANGES_NONE;
}
/* the largest place in [lo, hi) of whole pieces of align: its size, 0 if there is none */
static inline ranges_u64 ranges_largest(const struct ranges *f, ranges_u64 align, ranges_u64 lo, ranges_u64 hi, ranges_u64 *at)
{
    ranges_u64 best = 0;
    for (int i = 0; i < f->n; i++) {
        ranges_u64 a = f->r[i].at > lo ? f->r[i].at : lo, b = f->r[i].at + f->r[i].size < hi ? f->r[i].at + f->r[i].size : hi;
        a = (a + align - 1) & ~(align - 1), b &= ~(align - 1);
        if (b > a && b - a > best) best = b - a, *at = a;
    }
    return best;
}
#endif
