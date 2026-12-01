/* A function that never returns, inlined on one side of an if: what follows the call there cannot be reached, and
   the join after the if lost that predecessor (opt_cfg_clean, before the second promotion) while its phis kept
   their argument for it; from there on each phi argument was read for the wrong predecessor. f(0, 10) below gave
   0, h(1, 20) gave 20, at -O1 and up (Csmith seed 1333 at -O2 died in the inliner of it: "inlining met an unmapped
   value"). */
#include <stdio.h>
#include <stdlib.h>
static int g;
static void spin(void) { for (;;) { g++; if (g > 3) exit(7); } }
__attribute__((noinline)) static int f(int a, int b)
{
    int r = b;
    if (a) {
        r = b + 1;
        spin();
    }
    return r;
}
struct P { int x, y; };
__attribute__((noinline)) static int h(int a, int b)
{
    struct P p;
    int r = b * 2;
    p.x = b;
    p.y = a;
    if (p.y > 5) {
        r = p.x + 100;
        spin();
    }
    return r + p.x;
}
int main(void)
{
    printf("%d %d\n", f(0, 10), h(1, 20));
    return 0;
}
