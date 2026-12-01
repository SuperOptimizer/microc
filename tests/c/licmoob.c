/* A load at a fixed address is moved out of a loop that may not run at all only when it is inside its object:
   "for (; a; a--) if (b[10000]) ..." with int b[2] reads nothing when a is 0, and the load in front of the loop
   was a fault (gcc.dg/torture/pr60115.c at -O1 and up: SIGSEGV). The loads that are inside still move. */
#include <stdio.h>
int a, b[2], n;
static int big[4];
__attribute__((noinline)) static int h(void)
{
lbl:
    for (; a; a--)
        if (b[10000])
            goto lbl;
    return 0;
}
__attribute__((noinline)) static int g(void)
{
    int s = 0, i;
    for (i = 0; i < n; i++)
        if (big[100000000])
            s++;
    return s;
}
__attribute__((noinline)) static int in(int k)
{
    int s = 0, i;
    for (i = 0; i < k; i++)
        s += b[1] + big[3];
    return s;
}
int main(void)
{
    b[1] = 2;
    big[3] = 3;
    printf("%d %d %d\n", h(), g(), in(4));
    return 0;
}
