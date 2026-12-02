/* constexpr functions in a .cu unit: worked out by the compiler for host and device code alike, and callable with
   values of the run from both. */
typedef unsigned long size_t;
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
static_assert(WTOTAL == 639744);
typedef struct { int k[3], b[3]; } tiling;
constexpr tiling mk(int d)
{
    tiling t;
    for (int a = 0; a < 3; a++) {
        t.k[a] = d >> a;
        t.b[a] = a;
    }
    return t;
}
static_assert(mk(64).k[1] == 32);
constexpr tiling T64 = mk(64);
int tiles[T64.k[2]];

size_t f(void) { return wpack_woff(3); }
size_t g(int n) { return wpack_woff(n); }
__global__ void k(int *p) { p[0] = (int)wpack_woff(2); p[1] = mk(64).k[2] + T64.k[0]; }
__global__ void kv(int *p) { p[1] = (int)wpack_woff(p[0]); }
