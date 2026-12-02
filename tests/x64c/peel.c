/* opt.c peel_loops: a loop whose count became a constant after the parser read it (a count handed to a function
   that is now part of its caller, a bound from a constant table) is so many copies; values the loop leaves
   behind, ways out in the middle, loops in loops, counters that go down or wrap */
#include <stdio.h>
typedef struct { int ci, co, lev; } cvd;
static const cvd NET[5] = {{32, 32, 0}, {256, 64, 1}, {64, 64, 1}, {64, 128, 2}, {128, 32, 0}};
static const int NLAY = 5;
static int woff(int i) { int o = 0; for (int k = 0; k < i; k++) o += NET[k].ci / 32 * (NET[k].co / 32) * 15232; return o; }
static int sum_to(const int *a, int n) { int s = 0; for (int i = 0; i < n; i++) s += a[i] * (i + 1); return s; }
static int find(const int *a, int n, int x) { int i; for (i = 0; i < n; i++) if (a[i] == x) break; return i; }
static long down(const short *a, int n) { long s = 0; int i = n; do { i--; s = s * 3 + a[i]; } while (i > 0); return s; }
static unsigned wrap(unsigned char from, int n) { unsigned s = 0; for (unsigned char c = from; n-- > 0; c += 50) s = s * 7 + c; return s; }
static int tri(const int *a, int n) { int s = 0; for (int i = 0; i < n; i++) for (int j = i; j < n; j++) s += a[i] ^ a[j]; return s; }
static void fill(int *a, int n, int v) { for (int i = 0; i < n; i++) a[i] = v + i * i; }
static int last(const int *a, int n) { int l = -1, m = 0; for (int i = 0; i < n; i++) { if (a[i] & 1) l = i; m += a[i]; } return l * 1000 + m % 1000; }
static double poly(const double *c, int n, double x) { double r = 0; for (int i = n; i-- > 0;) r = r * x + c[i]; return r; }
static int zero(int n) { int s = 5; for (int i = 0; i < n; i++) s += i; return s; }
static int step3(int lo, int hi) { int s = 0; for (int i = lo; i != hi; i += 3) s += i * i; return s; }
__attribute__((noinline)) static int f_tab(void) { return woff(3) + woff(NLAY) + woff(0); }
__attribute__((noinline)) static int f_lev(int x) { int s = 0; for (int k = 0; k < NET[3].lev + 1; k++) s += x >> k; return s; }
__attribute__((noinline)) static int f_sum(const int *a) { return sum_to(a, 7) - sum_to(a + 1, 1); }
__attribute__((noinline)) static int f_find(const int *a, int x) { return find(a, 6, x) * 10 + find(a, 2, x); }
__attribute__((noinline)) static long f_down(const short *a) { return down(a, 5) + down(a, 1); }
__attribute__((noinline)) static unsigned f_wrap(void) { return wrap(200, 9); }
__attribute__((noinline)) static int f_tri(const int *a) { return tri(a, 4); }
__attribute__((noinline)) static int f_fill(int v) { int a[8]; fill(a, 8, v); return last(a, 8) + a[3]; }
__attribute__((noinline)) static double f_poly(const double *c, double x) { return poly(c, 4, x) + poly(c, 0, x); }
__attribute__((noinline)) static int f_zero(void) { return zero(0) + zero(-3) + zero(1); }
__attribute__((noinline)) static int f_step(void) { return step3(-4, 11) + step3(7, 7); }
__attribute__((noinline)) static int f_var(const int *a, int n) { return sum_to(a, n); } /* stays a loop */
int main(void)
{
    static const int a[8] = {3, 9, 4, 7, 12, 5, 8, 1};
    static const short sa[5] = {-3, 200, 17, -4000, 9};
    static const double c[4] = {1.5, -2.25, 0.5, 3.0};
    printf("%d %d %d\n", f_tab(), f_lev(1000), f_sum(a));
    printf("%d %d %ld %u\n", f_find(a, 7), f_find(a, 99), f_down(sa), f_wrap());
    printf("%d %d %.4f\n", f_tri(a), f_fill(6), f_poly(c, 1.5));
    printf("%d %d %d %d\n", f_zero(), f_step(), f_var(a, 8), f_var(a, 0));
    return 0;
}
