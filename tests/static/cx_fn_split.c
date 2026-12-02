/* A search at compile time: ultra's split() (src/tiles.c: a window cut into near-equal boxes, fewest tiles, then
   fewest staged halo positions), as it stands there but constexpr, for the grids of a 512^3 and a 288^3 window. */
#include <stdio.h>
enum { TILE_P = 512, TILE_H = 1152 };

/* the window cut into k[0] x k[1] x k[2] near-equal boxes: fewest tiles, then fewest staged halo positions */
constexpr void split(const int m[3], int k[3])
{
    long bt = -1, bh = 0;
    for (int bx = 1; bx <= m[2] && bx <= TILE_P; bx++)
        for (int by = 1; by <= m[1] && bx * by <= TILE_P; by++) {
            int bz = TILE_P / (bx * by);
            if (bz > m[0]) bz = m[0];
            while (bz && (bz + 2) * (by + 2) * (bx + 2) > TILE_H) bz--;
            if (!bz) break;
            const int kz = (m[0] + bz - 1) / bz, ky = (m[1] + by - 1) / by, kx = (m[2] + bx - 1) / bx;
            const long nt = (long)kz * ky * kx;
            const long h = nt * ((m[0] + kz - 1) / kz + 2) * ((m[1] + ky - 1) / ky + 2) * ((m[2] + kx - 1) / kx + 2);
            if (bt < 0 || nt < bt || (nt == bt && h < bh)) { bt = nt; bh = h; k[0] = kz; k[1] = ky; k[2] = kx; }
        }
}

typedef struct { int k[3], b[3]; } tiling;
constexpr tiling tiles_of(int d, int h, int w)
{
    tiling t;
    const int m[3] = {d, h, w};
    split(m, t.k);
    for (int a = 0; a < 3; a++)
        t.b[a] = (m[a] + t.k[a] - 1) / t.k[a];
    return t;
}
constexpr int same(tiling t, int k0, int k1, int k2, int b0, int b1, int b2)
{
    return t.k[0] == k0 && t.k[1] == k1 && t.k[2] == k2 && t.b[0] == b0 && t.b[1] == b1 && t.b[2] == b2;
}

/* a 512^3 window: every level is 8 x 8 x 8 boxes */
static_assert(same(tiles_of(512, 512, 512), 64, 64, 64, 8, 8, 8));
static_assert(same(tiles_of(256, 256, 256), 32, 32, 32, 8, 8, 8));
static_assert(same(tiles_of(128, 128, 128), 16, 16, 16, 8, 8, 8));
static_assert(same(tiles_of(64, 64, 64), 8, 8, 8, 8, 8, 8));
static_assert(tiles_of(64, 64, 64).b[0] == 8);
static_assert(same(tiles_of(32, 32, 32), 4, 4, 4, 8, 8, 8));
static_assert(same(tiles_of(16, 16, 16), 2, 2, 2, 8, 8, 8));
/* a 288^3 window: the coarse levels are not */
static_assert(same(tiles_of(36, 36, 36), 4, 4, 6, 9, 9, 6));
static_assert(same(tiles_of(18, 18, 18), 2, 2, 3, 9, 9, 6));
static_assert(same(tiles_of(9, 9, 9), 1, 1, 2, 9, 9, 5));

constexpr tiling T36 = tiles_of(36, 36, 36);
int boxes[T36.k[0] * T36.k[1] * T36.k[2]];

int main(void)
{
    static const int g[9] = {512, 256, 128, 64, 32, 16, 36, 18, 9};
    volatile int v;
    int bad = 0;
    constexpr tiling c[9] = {tiles_of(512, 512, 512), tiles_of(256, 256, 256), tiles_of(128, 128, 128), tiles_of(64, 64, 64), tiles_of(32, 32, 32),
                             tiles_of(16, 16, 16), tiles_of(36, 36, 36), tiles_of(18, 18, 18), tiles_of(9, 9, 9)};
    for (int i = 0; i < 9; i++) {
        tiling r;
        v = g[i];
        r = tiles_of(v, v, v); /* at run time */
        bad += !same(r, c[i].k[0], c[i].k[1], c[i].k[2], c[i].b[0], c[i].b[1], c[i].b[2]);
    }
    printf("%d %d\n", bad, (int)(sizeof boxes / sizeof boxes[0]));
    return 0;
}
