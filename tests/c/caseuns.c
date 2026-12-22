/* An unsigned constant of 32 bits with the top one set is a large number, not a negative one, where 64 bits are asked for:
   a case of a switch over an unsigned long was compared as 0xffffffff80081272. */
#include <stdio.h>

enum big { TOP = 0x80000001u };
static int one(unsigned long w)
{
    switch (w) {
    case 0x80081272: return 1;
    case 0x1260: return 2;
    default: return 3;
    }
}
static int some(long w)
{
    switch (w) {
    case -5: return 2;
    case 0x7fffffff: return 3;
    case 0x80000000: return 4;
    case 0xfffffff0 ... 0xffffffff: return 5;
    case 0x180081272: return 6;
    case TOP: return 7;
    }
    return 9;
}
static int narrow(int w)
{
    switch (w) {
    case 0x80000000: return 1;
    case 0xffffffff: return 2;
    }
    return 0;
}
int main(void)
{
    printf("%d %d %d %d\n", one(0x80081272), one(0xffffffff80081272), one(0x1260), one(0));
    printf("%d %d %d %d %d", some(-5), some(0x7fffffff), some(0x80000000), some(-0x7fffffffL - 1), some(0xfffffff5));
    printf(" %d %d %d %d\n", some(-1), some(0x180081272), some(0x80081272), some(0x80000001));
    printf("%d %d %d %d\n", narrow(-0x7fffffff - 1), narrow(-1), narrow(1), (long)TOP > 0);
    return 0;
}
