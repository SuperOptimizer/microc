/* [[assume(e)]], __builtin_assume, __builtin_unreachable, __builtin_assume_aligned and the ranges read out of them
   and out of the branches passed (opt.c: opt_range, range_apply). What must follow is tested by a call of a function
   that is defined nowhere when the file is optimised: the branch to it has to be gone for the program to link.
   What must not follow (a fact from one side of a branch used on the other, or before its assumption on another
   way) is tested by the values printed. Compiled as C23 for the attribute; without it the builtin is used. */
#include <stdio.h>
#if __STDC_VERSION__ >= 202311L
#define ASSUME(e) [[assume(e)]]
#else
#define ASSUME(e) __builtin_assume(e)
#endif
#ifdef __OPTIMIZE__
void never_called(void); /* (defined nowhere) */
#else
static void never_called(void) { puts("never_called"); }
#endif
#define GONE(c) do { if (c) never_called(); } while (0)
#define NI __attribute__((noinline))

NI static int div8(int x) { ASSUME(x >= 0); GONE(x < 0); return x / 8 + x % 8; }
NI static int divw(int x, int w) { ASSUME(w == 512); GONE(w != 512); return x / w + (x % w) * 3; }
NI static int unre(int x) { if (x < 0) __builtin_unreachable(); GONE(x == -1); return x / 2; }
NI static int both(int x) { ASSUME(x > 3 && x < 10); GONE(x <= 3); GONE(x >= 10); GONE(x * 5 > 45); return x < 20 ? x * 2 : -1; }
NI static unsigned pow2(unsigned x, unsigned w) { ASSUME((w & (w - 1)) == 0 && w > 0); return x / w + x % w; }
NI static long idx(int i, int n) { ASSUME(i >= 0 && n <= 40 && i < n); GONE(i > 39); GONE((long)i * 8 < 0); return (long)i * 8 + n; }
NI static int mask(int x) { if (x >= 16) return -1; if (x < 0) return -2; GONE((x & 15) != x); return x & 15; }
NI static int same(int x, int y) { ASSUME(x == y); GONE(x - y != 0); return x * 2 - y; }
NI static int low(unsigned x) { ASSUME(x % 16 == 0); GONE((x & 7) != 0); return (int)(x >> 2); }
NI static int byte(const unsigned char *p) { int v = p[0] + p[1]; GONE(v > 510); GONE(v < 0); return v; }
NI static int loop(const int *a, int n) { int s = 0; ASSUME(n > 0 && n <= 8); for (int i = 0; i < n; i++) { GONE(i >= 8); s += a[i]; } return s; }
NI static long alg(const long *p) { const long *q = __builtin_assume_aligned(p, 64); GONE(((unsigned long)q & 63) != 0); return q[1]; }
NI static int sel(int x, int k) { ASSUME(k ? x > 100 : x < -100); return k ? x - 100 : -100 - x; }
/* what must not follow */
NI static int cond(int x, int k) { if (k) { ASSUME(x > 0); } return x > 0; }
NI static int side(int x) { int r = x < 5; if (x >= 5) return 100 + r; return r + (x < 5); }
NI static int late(int x, int k) { int before = x >= 0; if (k) return before; ASSUME(x >= 0); return 2 + before; }
NI static int wide(unsigned x) { if (x + 3 < 10) return x < 7; return 2 + (x < 7); } /* x + 3 wraps: x = 0xfffffffd..f pass the test too */
NI static int loopcond(const int *a, int n) { int s = 0; for (int i = 0; i < n; i++) { if (a[i] > 4) s += a[i] > 2; else s += 10 * (a[i] > 2); } return s; }
/* an assumed truth that was made on the loop's last trip says nothing of what this trip read */
NI static int stale(const int *a, int n) { int t = 0, s = 0; for (int i = 0; i < n; i++) { int x = a[i]; if (t) { ASSUME(t); s += x > 5; } t = x > 5 && n > 2; } return s; }
NI static int *ptreq(int *p, int *q) { if (p == q) *q = 7; return p; }
static int nfx;
NI static int fx(void) { return ++nfx; }
NI static int impure(int x) { __builtin_assume(fx() > 100); return x + 1; } /* not evaluated: a warning */

int main(void)
{
    static const int a[8] = {3, 9, 4, 7, 12, 5, 8, 1};
    static const unsigned char by[2] = {255, 255};
    static long al[16] __attribute__((aligned(64))) = {1, 2, 3};
    printf("%d %d %d %d\n", div8(1000003), divw(-100000, 512), unre(77), both(7));
    printf("%u %ld %d %d %d\n", pow2(1000003, 64), idx(17, 40), mask(13), mask(99), mask(-4));
    printf("%d %d %d %d %ld\n", same(21, 21), low(4096 + 48), byte(by), loop(a, 5), alg(al));
    printf("%d %d\n", sel(150, 1), sel(-150, 0));
    printf("%d %d %d %d\n", cond(5, 1), cond(-5, 0), cond(5, 0), side(3) * 1000 + side(9));
    printf("%d %d %d\n", late(-3, 1), late(3, 1), late(3, 0));
    printf("%d %d %d %d\n", wide(2), wide(8), wide(0xfffffffeu), loopcond(a, 8));
    {
        int two[2] = {1, 2};
        ptreq(two + 1, two + 1);
        printf("%d %d %d\n", stale(a, 8), two[0], two[1]);
    }
    printf("%d %d\n", impure(4), nfx);
    return 0;
}
