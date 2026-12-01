/* GNU vectors whose elements are 128-bit integers: arithmetic took the elements for 64-bit lanes, the upper half of
   each was left as it happened to be (gcc.dg/torture pr117938.c, pr69613.c, pr69909.c). Each element is worked out
   as the scalar it is. The expected output is gcc's and clang's. */
#include <stdio.h>
#include <string.h>
typedef unsigned __int128 u128;
typedef unsigned __int128 v32u128 __attribute__((vector_size(32)));
typedef __int128 v32s128 __attribute__((vector_size(32)));
__attribute__((noinline)) void dirty(void) { volatile char b[512]; memset((void *)b, 0x5a, sizeof b); }
static void show(const char *s, v32u128 a) { unsigned long long w[4]; memcpy(w, &a, 32); printf("%s %llx %llx %llx %llx\n", s, w[0], w[1], w[2], w[3]); }
__attribute__((noinline)) v32u128 o1(v32u128 a, v32u128 b) { return a | b; }
__attribute__((noinline)) v32u128 o2(v32u128 a, v32u128 b) { a ^= b; return a; }
__attribute__((noinline)) v32u128 o3(v32u128 a, v32u128 b) { return a + b; }
__attribute__((noinline)) v32u128 o4(v32u128 a, v32u128 b) { return a - b * 3; }
__attribute__((noinline)) v32u128 o5(v32u128 a) { return -a; }
__attribute__((noinline)) v32u128 o6(v32u128 a) { return ~a; }
__attribute__((noinline)) v32u128 o7(v32u128 a, int n) { return a << n; }
__attribute__((noinline)) v32u128 o8(v32u128 a, v32u128 b) { return (v32u128)(a < b); }
__attribute__((noinline)) v32u128 o9(v32u128 a) { return a >> 68; }
__attribute__((noinline)) v32u128 oa(v32s128 a) { return (v32u128)(a >> 68); }
int main(void)
{
    v32u128 c = {((u128)7 << 64) | 1, ((u128)9 << 64) | 0xfffffffffffffff2ull}, d = {((u128)16 << 64) | 4, 0x10};
    dirty(); show("or ", o1(c, d));
    dirty(); show("xor", o2(c, d));
    dirty(); show("add", o3(c, d));
    dirty(); show("sub", o4(c, d));
    dirty(); show("neg", o5(c));
    dirty(); show("not", o6(c));
    dirty(); show("shl", o7(c, 60));
    dirty(); show("lt ", o8(c, d));
    dirty(); show("shr", o9(c));
    dirty(); show("sar", oa((v32s128){-((__int128)5 << 70), (__int128)3 << 70}));
    return 0;
}
