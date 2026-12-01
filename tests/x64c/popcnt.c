/* __builtin_popcount of every width: on x86-64 with -mpopcnt (-march=x86-64-v2 and up, native) it is the popcnt
   instruction, otherwise shifts and masks; the output is the same. Registers, memory operands (a spilled value, a load
   in a loop), bytes and shorts widened first, constants folded. The expected output is what gcc -O1 prints. */
#include <stdio.h>
#include <stdint.h>
__attribute__((noinline)) static int p32(unsigned x) { return __builtin_popcount(x); }
__attribute__((noinline)) static int p64(unsigned long long x) { return __builtin_popcountll(x); }
__attribute__((noinline)) static int pl(unsigned long x) { return __builtin_popcountl(x); }
__attribute__((noinline)) static int pm(const uint64_t *p, int n) { int s = 0; for (int i = 0; i < n; i++) s += __builtin_popcountll(p[i]) * (i + 1); return s; }
__attribute__((noinline)) static int p8(unsigned char c, short h) { return __builtin_popcount(c) * 100 + __builtin_popcount((unsigned short)h); }
__attribute__((noinline)) static int par(unsigned x, unsigned long long y) { return (__builtin_popcount(x) & 1) * 2 + (__builtin_popcountll(y) & 1) + __builtin_popcountll(y >> 7 | x); }
int main(void)
{
    static uint64_t a[9] = {0, 1, ~0ull, 0x8000000000000000ull, 0x5555555555555555ull, 0x0123456789abcdefull, 255, 0xffffffff00000000ull, 0x10000};
    for (int i = 0; i < 9; i++) printf("%d %d %d %d %d\n", p32((unsigned)a[i]), p64(a[i]), pl(a[i]), p8((unsigned char)a[i], (short)(a[i] >> 5)), par((unsigned)a[i], a[i]));
    printf("%d %d\n", pm(a, 9), __builtin_popcountll(0xf0f0ull));
    return 0;
}
