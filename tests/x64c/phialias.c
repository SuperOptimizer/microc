/* A phi whose value round the loop is the low half of another phi of the same block: "to = j" in a loop that
   counts j down, where j is an index (iv_widen makes it a 64-bit counter and j its truncation, which the selector
   does not copy: it is the counter's register). The copies for the phis along the way back are parallel: the
   counter was written first and "to" got the next j, not this one (sass/px_ra.c's ra_ldlup moved loads one
   instruction too far). The second function has the same with an unsigned counter read through a zero-extension. */
#include <stdio.h>
struct it { int stop, label, v; };

__attribute__((noinline)) static int up(struct it *a, int ni, int maxup)
{
    int i, j, nmv = 0, far = 0;
    for (i = 1; i < ni; i++) {
        int to = i;
        if (a[i].v & 1)
            continue;
        for (j = i - 1; j >= 0 && i - j <= maxup; j--) {
            const struct it *mi = &a[j];
            if (mi->stop)
                break;
            to = j;
            if (mi->label >= 0)
                break;
        }
        if (to == i)
            continue;
        a[to].v += a[i].v;
        nmv++;
        far += i - to;
    }
    return nmv * 1000 + far;
}

__attribute__((noinline)) static unsigned last(const struct it *a, unsigned n, unsigned from)
{
    unsigned k, seen = from;
    for (k = from; k < n; k++) {
        if (a[k].stop)
            break;
        seen = k;
        if (a[k].label >= 0)
            break;
    }
    return seen * 3 + (k < n);
}

int main(void)
{
    static struct it a[300];
    unsigned x = 2463534242u, h = 0;
    int i, r;
    for (i = 0; i < 300; i++) {
        x = x * 1103515245u + 12345u;
        a[i].stop = (x >> 5) % 7 == 0;
        a[i].label = (x >> 9) % 5 == 0 ? i : -1;
        a[i].v = (int)((x >> 13) % 100);
    }
    r = up(a, 300, 24);
    for (i = 0; i < 300; i++)
        h = h * 31 + (unsigned)a[i].v;
    printf("%d %u\n", r, h);
    for (i = 0, h = 0; i < 300; i += 7)
        h = h * 131 + last(a, 300, (unsigned)i);
    printf("%u\n", h);
    return 0;
}
