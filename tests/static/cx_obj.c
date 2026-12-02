/* C23 constexpr objects (SPEC.md 1): named constants, their members, and (beyond C23) their elements at constant
   subscripts, wherever C wants a constant; with -DSC the tables are static const and only the folding is asked
   (tests/static.sh looks at the IR of f: "ret 264", no load). */
#include <stdio.h>
#include <stddef.h>
typedef struct { short ci, co, rows, lev; bool relu; } cvd;
#ifdef SC
static const cvd NET[3] = {{32, 32, 32, 0, false}, {256, 64, 64, 1, true}, {64, 64, 64, 1, true}};
int f(void) { return NET[1].ci / 32 + (512 >> NET[2].lev); }
int main(void) { printf("%d\n", f()); return 0; }
#else
constexpr cvd NET[3] = {{32, 32, 32, 0, false}, {256, 64, 64, 1, true}, {64, 64, 64, 1, true}};
static_assert(NET[1].ci == 8 * NET[0].co);
int a[NET[1].co / 32];
int f(void) { return NET[1].ci / 32 + (512 >> NET[2].lev); }

typedef enum { RED, GREEN = 5, BLUE } colour;
typedef struct { int n[4]; double w; float h; colour c; unsigned char b; signed char s; unsigned long long big; } lvl;
typedef struct { int a[8]; lvl lv[2]; union { int i; unsigned u; } un; } train;
constexpr int K = 7;
constexpr unsigned long long BIG = 0xffffffffffffffffULL;
constexpr double D = 1.5;
constexpr float FL = 0.25f;
constexpr bool YES = true;
constexpr colour COL = BLUE;
constexpr int *NP = nullptr;
constexpr train TRAIN = {{1, 2, 3, 4, 5, 6, 7, 42}, {{{10, 11, 12, 13}, 2.5, 0.5f, GREEN, 255, -128, 1ULL << 63}, {{20, 21, 22, 23}, -0.0, 3.0f, RED, 1, 127, 9}}, {-5}};
constexpr char STR[] = "abc";
constexpr int M = K * 2 + TRAIN.a[7];                       /* one constexpr object from others */
constexpr lvl L2 = {{TRAIN.lv[1].n[3], K, M, 0}, D, FL, COL, 200, -1, BIG};
enum { E1 = K + 1, E2 = TRAIN.lv[0].n[2], E3 = sizeof a / sizeof a[0] };
static_assert(TRAIN.a[7] == 42 && TRAIN.lv[1].n[0] == 20 && TRAIN.lv[0].c == GREEN && TRAIN.un.i == -5);
static_assert(TRAIN.lv[0].b == 255 && TRAIN.lv[0].s == -128 && TRAIN.lv[0].big == 0x8000000000000000ULL);
static_assert(D == 1.5 && FL * 4 == 1.0f && YES && COL == 6 && M == 56 && BIG + 1 == 0 && !NP);
static_assert(STR[1] == 'b' && sizeof STR == 4 && L2.n[0] == 23 && L2.s == -1 && L2.big == BIG);
struct bits { unsigned x : K, y : TRAIN.lv[0].n[0] - 2; };
double dd[2] = {D, TRAIN.lv[0].w};                             /* in a static initializer */
int tab[TRAIN.a[2]][E2 - 10];

static int which(int x)
{
    switch (x) {
    case K: return 1;
    case TRAIN.a[7]: return 2;
    case NET[1].ci: return 3;
    }
    return 0;
}
static int sum(const cvd *p, int n) { int k, s = 0; for (k = 0; k < n; k++) s += p[k].ci + p[k].relu; return s; }
static cvd copy(int i) { return NET[i]; }
int main(void)
{
    constexpr int LOC = NET[2].rows + 1;                      /* in a block */
    constexpr short TWO[2] = {-3, LOC};
    static constexpr int ST = TWO[1] * 2;
    int v[LOC - 60], i;
    struct bits bf = {127, 255};
    const int *pk = &K;                                       /* it is an object too */
    for (i = 0; i < LOC - 60; i++)
        v[i] = TRAIN.a[i];                                    /* a subscript that is no constant: a read */
    printf("%d %d %d\n", (int)sizeof a, f(), (int)(sizeof v / sizeof v[0]));
    printf("%d %d %d %d %d\n", E1, E2, E3, M, ST);
    printf("%d %d %d %d\n", which(7), which(42), which(256), which(1));
    printf("%d %d %d %d\n", bf.x, bf.y, (int)sizeof tab, (int)sizeof(struct bits));
    printf("%g %g %g %g\n", D, FL, dd[1], TRAIN.lv[1].h);
    printf("%d %d %d %d\n", sum(NET, 3), copy(1).co, *pk, v[4]);
    printf("%d %d %llu %d\n", TWO[0], L2.b, L2.big == BIG ? 1ULL : 0ULL, STR[2]);
    return 0;
}
#endif
