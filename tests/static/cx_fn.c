/* constexpr functions: a call with constant arguments is worked out by the compiler (src/cx.c) wherever C wants a
   constant, and gives what the compiled function gives at run time. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct { int ci, co, k; } layer;
constexpr layer NET[3] = {{32, 64, 3}, {64, 128, 3}, {128, 256, 3}};

constexpr size_t conv_wbytes(int ci, int co) { return (size_t)(ci / 32) * (co / 32) * 15232; }
constexpr size_t wpack_woff(int i)
{
    size_t o = 0;
    for (int k = 0; k < i; k++)
        o += conv_wbytes(NET[k].ci, NET[k].co);
    return o;
}
constexpr size_t WTOTAL = wpack_woff(3);
static_assert(WTOTAL == 15232 * (2 + 8 + 32));
size_t g(void) { return wpack_woff(3); }

/* integers of every width, recursion, loops, switch */
constexpr int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
constexpr unsigned gcd(unsigned a, unsigned b) { while (b) { unsigned t = a % b; a = b; b = t; } return a; }
constexpr unsigned char low(int x) { return (unsigned char)(x * 3); }
constexpr signed char neg(int x) { return (signed char)-x; }
constexpr long long big(int n) { long long r = 1; while (n--) r *= 10; return r; }
constexpr unsigned wrap(unsigned x) { return x * 2654435761u + 0x9e3779b9u; } /* (unsigned: wraps, no error) */
constexpr int kind(int c)
{
    switch (c) {
    case 'a': case 'e': return 1;
    case '0' ... '9': return 2;
    default: break;
    }
    return 0;
}
constexpr int bits(unsigned long long x) { return __builtin_popcountll(x) * 100 + __builtin_ctzll(x); }
static_assert(fib(20) == 6765 && gcd(48, 18) == 6 && low(100) == 44 && neg(5) == -5);
static_assert(big(18) == 1000000000000000000 && wrap(7) == 7u * 2654435761u + 0x9e3779b9u);
static_assert(kind('e') == 1 && kind('7') == 2 && kind('z') == 0 && bits(0xf0) == 404);
int arr[fib(7)];
enum { E = fib(12) };

/* a structure with an array member as the result; a constexpr object from it, whose members are constants in turn */
typedef struct { int n; int d[4]; double s; } L;
constexpr L mk(int n)
{
    L l;
    l.n = n;
    for (int k = 0; k < 4; k++)
        l.d[k] = n >> k;
    l.s = n * 0.5;
    return l;
}
constexpr int sum(L l) { int s = 0; for (int k = 0; k < 4; k++) s += l.d[k]; return s; }
constexpr L T = mk(40);
static_assert(T.d[2] == 10 && T.n == 40);
char tbuf[T.d[3]];
static_assert(sum(T) == 75);

/* pointers: into the caller's local array, into a constexpr object, into a string */
constexpr void fill(int n, int *t) { for (int k = 0; k < n; k++) t[k] = k * k; }
constexpr int squares(int n) { int t[16]; int s = 0; fill(n, t); for (int *p = t; p < t + n; p++) s += *p; return s; }
constexpr int total(const layer *l, int n) { int s = 0; for (; n--; l++) s += l->co; return s; }
constexpr int len(const char *s) { int n = 0; while (s[n]) n++; return n; }
constexpr int bytes(int n) { unsigned char a[8], b[8]; memset(a, n, sizeof a); memcpy(b, a, 8); return b[7] + b[0]; }
static_assert(squares(10) == 285 && total(NET, 3) == 448 && len("constexpr") == 9 && bytes(3) == 6);

/* float and double: IEEE, round to nearest */
constexpr double mean(double a, double b) { return (a + b) / 2; }
constexpr float third(float x) { return x / 3; }
constexpr int trunc_to(double x) { return (int)x; }
constexpr double H = mean(1.0, 2.5);
constexpr int cmpf(double a, double b) { return (a < b) + 2 * (a == b) + 4 * (a > b); }
static_assert(trunc_to(-7.9) == -7 && cmpf(1, 2) == 1 && cmpf(2, 2) == 2 && cmpf(3, 2) == 4);
static_assert(mean(1, 2) == 1.5);

/* [[assume]] holds here, and is checked */
constexpr int half(int x) { [[assume(x % 2 == 0)]]; return x / 2; }
static_assert(half(10) == 5);

int main(int argc, char **argv)
{
    volatile int three = 3, twenty = 20, forty = argc * 40;
    volatile float one = 1;
    L r = mk(forty);
    (void)argv;
    switch (argc) {
    case fib(6): return 1;
    }
    printf("%zu %zu %zu %d\n", WTOTAL, wpack_woff(three), g(), WTOTAL == wpack_woff(three));
    printf("%d %d %d %d %d\n", fib(20), fib(twenty), (int)(sizeof arr / sizeof arr[0]), E, (int)sizeof tbuf);
    printf("%d %d %g %d %d %d\n", T.n, T.d[1], T.s, memcmp(&r.d, &T.d, sizeof r.d), r.s == T.s, sum(r) == sum(T));
    printf("%d %d %d %d\n", squares(10), squares(three + 7), total(NET, 3), len("constexpr"));
    printf("%g %d %d %d\n", H, third(1) == third(one), third(1) == 1.0f / 3, mk(100).d[1] + sum(T));
    return 0;
}
