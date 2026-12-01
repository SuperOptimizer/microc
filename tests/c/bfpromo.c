/* Bit-fields in arithmetic, and the type under an enumeration.
   A bit-field narrower than int is an int when it is computed with, whatever it was declared as (gcc.c-torture
   bf-sign-2.c, bitfld-1.c: "x.u3 - 2" was 4294967294). An enumeration without negative values is unsigned, as
   with gcc and clang, so an 8-bit field of one holds 0 to 255 (c-testsuite 00218.c: 149 was read back as -107). */
#include <stdio.h>
struct X {
    unsigned int u3 : 3;
    signed long s31 : 31;
    unsigned long u31 : 31;
    unsigned long u32 : 32;
    unsigned long long ull3 : 3;
    unsigned long long ull35 : 35;
    unsigned u15 : 15;
    signed int i7 : 7;
    unsigned int u7 : 7;
    _Bool b : 1;
};
enum tree_code { SOME_CODE = 148, LAST_CODE };
enum neg { MINUS = -1, PLUS = 1 };
enum big { BIG = 0x100000000 };
struct T { enum tree_code code : 8; unsigned flag : 1; enum neg n : 2; };
enum later;
enum later *lp;
enum later { L0, L1 };
struct X x;
__attribute__((noinline)) int code_of(struct T *t) { return t->code; }
int main(void)
{
    struct T t;
    enum tree_code e = SOME_CODE;
    int i = -13;
    printf("%d %d %d %d %d %d %d\n", (x.u3 - 2) < 0, (x.s31 - 2) < 0, (x.u31 - 2) < 0, (x.u32 - 2) < 0, (x.ull3 - 2) < 0,
           (x.ull35 - 2) < 0, (x.u15 - 2) < 0);
    x.u7 = 61;
    x.i7 = -13;
    x.b = 1;
    printf("%d %d %u %u %d\n", i % x.u7, x.i7 % x.u7, i % (unsigned)x.u7, x.i7 % (unsigned)x.u7, x.b - 2);
    printf("%d %d\n", (int)sizeof(x.u3 + 0), (int)sizeof(x.ull35 + 0));
    t.code = LAST_CODE;
    t.n = MINUS;
    printf("%d %d %d %d\n", (int)t.code, code_of(&t), t.code == LAST_CODE, (int)t.n);
    printf("%d %d %d %d\n", (e - 149) < 0, ((enum neg)0 - 1) < 0, (int)sizeof(enum big), (int)sizeof(enum later));
    return 0;
}
