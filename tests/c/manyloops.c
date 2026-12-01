/* A function of very many loops, each with locals of its own: the table of mem2reg (blocks x variables) was
   allocated whole, 20 GB for a YARPGen program of 1300 loops inlined into one function ("mcc: out of memory", or
   the machine's). It is now bounded; the variables that do not fit stay in memory. */
#include <stdio.h>
static unsigned a[64];
#define L1(n) { int i##n, s##n = n; for (i##n = 0; i##n < 64; i##n++) { if (a[i##n] & 1) s##n += i##n; a[i##n] += (unsigned)s##n; } }
#define L4(n) L1(n##0) L1(n##1) L1(n##2) L1(n##3)
#define L16(n) L4(n##0) L4(n##1) L4(n##2) L4(n##3)
#define L64(n) L16(n##0) L16(n##1) L16(n##2) L16(n##3)
#define L256(n) L64(n##0) L64(n##1) L64(n##2) L64(n##3)
#define L1024(n) L256(n##0) L256(n##1) L256(n##2) L256(n##3)
#define L4096(n) L1024(n##0) L1024(n##1) L1024(n##2) L1024(n##3)
int main(void)
{
    unsigned h = 0, i;
    L4096(1)
    for (i = 0; i < 64; i++)
        h = h * 31 + a[i];
    printf("%u\n", h);
    return 0;
}
