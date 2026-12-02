/* loads from read-only tables are their numbers (opt.c const_loads, x86-64 host), a row copied into a local or handed
   over by value too (const_forward: a load made of the constants stored there, in whatever widths), and what must
   stay a load does: a table that is written, a weak one, an address in a table, a local written after the copy */
#include <stdio.h>
#include <string.h>
typedef struct { int ci, co; short lev; signed char sc; _Bool relu; float g; double d; } cvd;
static const cvd NET[3] = {{32, 32, 0, -3, 0, 0.5f, 1.25}, {256, 64, 1, -128, 1, -2.f, 1e10}, {64, 64, -7, 127, 1, 3.75f, -0.125}};
static cvd VAR[2] = {{1, 2, 3, 4, 1, 5.f, 6.}, {7, 8, 9, 10, 0, 11.f, 12.}};
__attribute__((weak)) const int WEAK[2] = {5, 6};
static const int ONE = 41;
static const char *const NAMES[2] = {"alpha", "beta"};
static const unsigned char BYTES[8] = {0x80, 0x7f, 0xff, 1, 2, 3, 4, 250};
static const struct { long a; int b[5]; } BIG = {-7, {1, 2, 3, 4, 5}};

static int use(cvd c, int x) { return c.relu ? x * c.ci / c.co + c.sc : x + c.lev; }
__attribute__((noinline)) static int f_field(void) { return NET[1].ci / 32 + NET[2].co + (512 >> NET[1].lev) + ONE; }
__attribute__((noinline)) static int f_val(int x) { return use(NET[1], x) + use(NET[0], x) + use(NET[2], x); }
__attribute__((noinline)) static double f_fp(void) { return NET[1].g * NET[2].d + NET[0].g + NET[1].d; }
__attribute__((noinline)) static int f_local(int x)
{
    cvd c = NET[2];
    int r = c.lev * 100 + c.sc;
    c.co = x;          /* written after the copy */
    return r + use(c, 640);
}
__attribute__((noinline)) static int f_var(int k) { VAR[0].ci += k; return VAR[0].ci + VAR[1].lev; }
__attribute__((noinline)) static int f_weak(void) { return WEAK[1]; }
__attribute__((noinline)) static int f_name(void) { return NAMES[1][1] + (int)strlen(NAMES[0]); }
__attribute__((noinline)) static long f_bytes(void)
{
    unsigned u; unsigned long w; short s;
    memcpy(&u, BYTES + 1, 4); memcpy(&w, BYTES, 8); memcpy(&s, BYTES + 6, 2);
    return (long)(signed char)BYTES[0] + (long)u + (long)(w >> 40) + s + BIG.a * BIG.b[3] + BYTES[7];
}
__attribute__((noinline)) static void poke(void *p) { ((unsigned char *)p)[4] = 9; }
__attribute__((noinline)) static int f_escape(void)
{
    cvd c = NET[1];
    poke(&c);          /* co is now 9 */
    return c.ci / c.co;
}
__attribute__((noinline)) static int f_union(int x)
{
    union { struct { int a, b; } s; long l; unsigned char c[8]; } u;
    u.s.a = 0x11223344; u.s.b = 0x55667788;
    long l = u.l;
    u.c[1] = (unsigned char)x;   /* not a constant */
    return (int)(l >> 24) + (int)(u.l >> 8 & 0xff) + u.c[5];
}
__attribute__((noinline)) static int f_idx(int i) { return NET[i].ci + NET[i].lev; }
int main(void)
{
    printf("%d %d %.4f\n", f_field(), f_val(1000), f_fp());
    { int a = f_var(5), b = f_var(1); printf("%d %d %d\n", f_local(16), a, b); }
    printf("%d %d %ld\n", f_weak(), f_name(), f_bytes());
    printf("%d %d %d\n", f_escape(), f_union(0x5a), f_idx(2));
    return 0;
}
