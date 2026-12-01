/* A switch on an unsigned 64-bit value with cases from 2^63 up: the cases were sorted as signed numbers and
   searched as unsigned ones, so with more than three cases those were never found (0 1 2 3 4 0 0 0 0 0 below);
   and a GNU case range up there was "empty" (gcc.c-torture execute/pr34154.c, tcc tests2 118_switch.c). */
#include <stdio.h>
static int f(unsigned long v)
{
    switch (v) {
    case 1: return 1;
    case 2: return 2;
    case 3: return 3;
    case 4: return 4;
    case 0x8000000000000000UL: return 5;
    case 0xffffffffffffffffUL: return 6;
    case 0x8000000000000001UL: return 7;
    }
    return 0;
}
int main1(void)
{
    volatile unsigned long t[] = {0, 1, 2, 3, 4, 5, 0x8000000000000000UL, 0x8000000000000001UL, 0xffffffffffffffffUL, 0x7fffffffffffffffUL};
    unsigned i;
    for (i = 0; i < 10; i++)
        printf("%d ", f(t[i]));
    printf("\n");
    return 0;
}

static int digits(unsigned long long v)
{
    switch (v) {
    case 0 ... 9: return 1;
    case 10 ... 99: return 2;
    case 1000000000000000ULL ... 9999999999999999ULL: return 16;
    case 1000000000000000000ULL ... 9999999999999999999ULL: return 19;
    case 10000000000000000000ULL ... 18446744073709551615ULL: return 20;
    default: return 0;
    }
}
static int sg(long v)
{
    switch (v) {
    case -9223372036854775807L - 1 ... -2: return -1;
    case 5 ... 9223372036854775807L: return 1;
    case -1 ... 4: return 0;
    }
    return 9;
}
static int u32r(unsigned v)
{
    switch (v) {
    case 0x7ffffff0u ... 0x80000010u: return 1;
    case 0xfffffff0u ... 0xffffffffu: return 2;
    }
    return 0;
}
int main2(void)
{
    volatile unsigned long long t[] = {0, 9, 10, 99, 100, 999999999999999ULL, 1000000000000000ULL, 9223372036854775807ULL, 9223372036854775808ULL, 9999999999999999999ULL, 10000000000000000000ULL, 18446744073709551615ULL};
    unsigned i;
    for (i = 0; i < sizeof t / sizeof *t; i++)
        printf("%d %d %d,", digits(t[i]), sg((long)t[i]), u32r((unsigned)t[i] ^ 0x80000000u));
    printf("\n");
    return 0;
}
int main(void) { main1(); main2(); return 0; }
