/* Loops unswitched on a value that branches and choices (?:) inside them test, four deep, as sass/sched.c's
   ss_gap_insn has them: the side of a branch that one copy of the loop drops can hold an inner loop, which then
   cannot be reached but still has itself for a predecessor. opt_cfg_clean (before the promotion that follows)
   took such a predecessor from the block after it and left the phis' arguments, each read for the wrong
   predecessor from there on: the function returned 0 for pairs it had a gap for. */
#include <stdio.h>
struct rg { unsigned char kind, base, w, pos; };
struct ru { struct rg def[4], use[4]; int nd, nu; unsigned flags; };
enum { COUNTED, BARRIER, DRAIN };
static int gaps[8][8];
static int slot_of(const struct rg *r, int k) { return r->kind * 256 + ((r->base + k) & 255); }
__attribute__((noinline)) static int gap_of(int pk, int rk, int t) { return pk < 0 || rk < 0 ? -1 : gaps[pk & 7][rk & 7] - (t & 15); }
__attribute__((noinline)) static int gap_fb(int pk, int pg, int rk, int rg, int t) { return pk < 0 ? -1 : (pg ^ rg) % 7 + (t & 7); }
static int kmma[16], kmax[16], pures[16];
static int any_gap(int key) { int g = key >= 0 && pures[key] ? gaps[key & 7][0] + 2 : 15; if (key >= 0 && kmma[key]) return kmax[key] + 2; return g > 15 ? 15 : g; }
static int cap(int g) { return g > 15 ? 15 : g; }
static int pair_type(int rel, const struct rg *r, int k, int pk) { return rel | (k & 3) << 2 | (pk & 3) << 4 | (int)r->pos << 6; }

__attribute__((noinline)) int gap(const struct ru *pu, const struct ru *ru, int pk, int rk, int pw, int mma, int pc, int rc, int pure, int *kind)
{
    int u, k, d, m, g, best = 0, seen = 0, how, rpure;
    rpure = rk >= 0 && pure && !rc;
    if (pc) how = DRAIN;
    else if (mma) how = pk >= 0 && (pw & 64) ? COUNTED : DRAIN;
    else if (pk >= 0 && pure) how = COUNTED;
    else if ((pw & 15) == 2 || ((pw & 15) == 1 && (pw & 32))) how = BARRIER;
    else if ((pw & 15) == 1) how = COUNTED;
    else how = DRAIN;
    if (kind) *kind = how;
    for (d = 0; d < pu->nd; d++)
        for (m = 0; m < pu->def[d].w; m++)
            for (u = 0; u < ru->nu; u++)
                for (k = 0; k < ru->use[u].w; k++) {
                    if (slot_of(&pu->def[d], m) != slot_of(&ru->use[u], k)) continue;
                    seen = 1;
                    g = gap_of(pk, rk, pair_type(1, &ru->use[u], k, m));
                    if (g < 0) g = gap_fb(pk, pk * 3, rk, rk * 5, pair_type(1, &ru->use[u], k, m));
                    if (how == COUNTED) {
                        if (g < 0) g = rpure || mma ? any_gap(pk) : 15;
                        else if (!mma) g = cap(g);
                    } else {
                        g = how == DRAIN ? 1 : 20;
                    }
                    if (g > best) best = g;
                }
    return seen ? best : 0;
}

int main(void)
{
    struct ru a, b;
    unsigned x = 12345, sum = 0;
    int i, j, t, kind;
    for (i = 0; i < 8; i++)
        for (j = 0; j < 8; j++)
            gaps[i][j] = (i * 5 + j * 3) % 17;
    for (i = 0; i < 16; i++) kmma[i] = i % 5 == 0, kmax[i] = i + 3, pures[i] = i % 3 != 0;
    for (t = 0; t < 4000; t++) {
        a.nd = 1 + t % 3; a.nu = 0; b.nd = 0; b.nu = 1 + t % 4;
        for (i = 0; i < 4; i++) {
            x = x * 1103515245u + 12345u;
            a.def[i].base = (x >> 16) % 6; a.def[i].w = 1 + (x >> 8) % 3; a.def[i].kind = (x >> 4) % 3; a.def[i].pos = (x >> 24) % 5;
            x = x * 1103515245u + 12345u;
            b.use[i].base = (x >> 16) % 6; b.use[i].w = 1 + (x >> 8) % 3; b.use[i].kind = (x >> 4) % 3; b.use[i].pos = (x >> 24) % 5;
        }
        x = x * 1103515245u + 12345u;
        sum = sum * 31 + (unsigned)gap(&a, &b, (int)(x >> 3) % 9 - 1, (int)(x >> 7) % 9 - 1, (int)(x >> 11) & 127, (x >> 20) & 1,
                                       (x >> 21) % 5 == 0, (x >> 24) % 3 == 0, (x >> 26) & 1, t & 1 ? &kind : 0);
        sum += (unsigned)kind * (t & 1);
    }
    printf("%u\n", sum);
    return 0;
}
