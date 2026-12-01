/* GNU range designators evaluate their value once: "[0 ... 1] = ++c" adds one to c, and every element of the
   range has the one value (tcc tests2 90_struct-init.c: mcc gave 1 2 3 4 for 1 1 2 2, and called f four times). */
#include <stdio.h>
struct P { int x, y; };
static int calls;
static struct P f(int v) { struct P p; calls++; p.x = v; p.y = v * 2; return p; }
int main(void)
{
    int c = 0, i;
    int dd[] = { [0 ... 1] = ++c, [2 ... 3] = ++c };
    struct P pp[5] = { [1 ... 3] = f(c + 5), [0].y = 4 };
    int k[4] = { [0 ... 3] = 9 };
    for (i = 0; i < 4; i++) printf(" %d", dd[i]);
    for (i = 0; i < 5; i++) printf(" %d.%d", pp[i].x, pp[i].y);
    printf(" | %d %d %d\n", c, calls, k[0] + k[3]);
    return 0;
}
