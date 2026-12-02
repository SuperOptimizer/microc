/* Tensors in one arena (static-work/SPEC.md, section 5): addresses that are one base plus offsets. An alignment
   assumed of the base carries to base + constant + index * size; two accesses whose offsets cannot meet, by their
   constants and by what is assumed of their indices, are told apart: what was read before the store is still
   known after it (opt.c: offsets_apart). What must follow is a call of a function defined nowhere when optimised;
   what must not (offsets that can meet) is seen in the values. */
#include <stdio.h>
#ifdef __OPTIMIZE__
void never_called(void);
#else
static void never_called(void) { puts("never_called"); }
#endif
#define GONE(c) do { if (c) never_called(); } while (0)
#define NI __attribute__((noinline))

NI static int bytes(unsigned char *arena, int i)
{
    unsigned char *x = arena, *y = arena + 4096;
    int a;
    __builtin_assume(i >= 0 && i < 4096);
    a = x[i];
    y[0] = 1;
    GONE(x[i] != a);
    return a + x[i];
}
NI static unsigned words(unsigned *arena, int i, int j)
{
    unsigned *x = arena + 64, *y = arena + 1024, a;
    __builtin_assume(i >= 0 && i < 240 && j >= 0 && j < 100);
    a = x[i];
    y[j] = 1;
    GONE(x[i] != a);
    return a + x[i];
}
NI static int twice(int *arena, unsigned n, unsigned k)
{
    int *x = arena + 16, *y = arena + 512, s = 0;
    unsigned i;
    __builtin_assume(n <= 400 && k < 64);
    for (i = 0; i < n; i++) {
        int a = x[i];
        y[k] += a;
        GONE(x[i] != a);
        s += x[i];
    }
    return s;
}
NI static long aligned(const long *arena, int k)
{
    const long *t;
    arena = __builtin_assume_aligned(arena, 256);
    t = arena + 64 + 2 * k;
    GONE(((unsigned long)t & 15) != 0);
    GONE(((unsigned long)(arena + 32) & 255) != 0);
    return t[0];
}
/* offsets that can meet: the store is seen */
NI static int meet(unsigned char *arena, int i)
{
    unsigned char *x = arena, *y = arena + 4096;
    int a;
    __builtin_assume(i >= 0 && i <= 4096);
    a = x[i];
    y[0] = 1;
    return a * 10 + x[i];
}
NI static int meet2(int *arena, int i, int j)
{
    int *x = arena, *y = arena + 100, a;
    __builtin_assume(i >= 0 && i < 100 && j >= -1 && j < 8);
    a = x[i];
    y[j] = 7;
    return a * 10 + x[i];
}
NI static int wide(short *arena, int i)
{
    short *x = arena;
    int *y = (int *)(arena + 9), a; /* a 4-byte store that begins one short before the end of x's range */
    __builtin_assume(i >= 0 && i < 11);
    a = x[i];
    __builtin_memcpy(y, &(int){0x00050005}, 4);
    return a * 10 + x[i];
}

static unsigned char buf[8192];
static unsigned fl[2048];
static int in[1024];
static long lg[512] __attribute__((aligned(256)));
static short sh[32];

int main(void)
{
    int k;
    for (k = 0; k < 8192; k++)
        buf[k] = (unsigned char)(k * 7);
    for (k = 0; k < 2048; k++)
        fl[k] = (unsigned)k;
    for (k = 0; k < 1024; k++)
        in[k] = k;
    for (k = 0; k < 512; k++)
        lg[k] = 3 * k;
    for (k = 0; k < 32; k++)
        sh[k] = 2;
    printf("%d %u %d %ld\n", bytes(buf, 77), words(fl, 200, 99), twice(in, 400, 63), aligned(lg, 5));
    k = meet(buf, 4096);
    printf("%d %d\n", k, meet(buf, 5));
    k = meet2(in, 99, -1);
    printf("%d %d\n", k, meet2(in, 5, 3));
    k = wide(sh, 10);
    sh[10] = 2;
    printf("%d %d\n", k, wide(sh, 3));
    return 0;
}
