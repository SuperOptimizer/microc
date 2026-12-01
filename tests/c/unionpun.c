/* Reads and writes through members of a union, or through a may_alias type, may be of the same memory as
   another type: the int stores below, at an index that is not a constant, change the double and the floats
   (gcc.c-torture/execute/cbrt.c: "ut.pt[n0] += 1" was lost at -O1 and above, the double read back as stored). */
#include <stdio.h>
typedef union { double t; unsigned pt[2]; } U;
__attribute__((noinline)) double h(double x, int n0)
{
    U ut;
    ut.t = x;
    ut.pt[1 - n0] = 0;
    ut.pt[n0] += 1;
    return ut.t;
}
__attribute__((noinline)) double hp(U *p, int n0)
{
    p->t = 27.0;
    p->pt[1 - n0] = 0;
    p->pt[n0] += 1;
    return p->t;
}
struct A { int k; union { float f[4]; unsigned u[4]; }; };
__attribute__((noinline)) float an(struct A *a, int i, int j)
{
    a->f[i] = 1.0f;
    a->u[j] ^= 0x80000000u;
    return a->f[i];
}
typedef unsigned __attribute__((may_alias)) ua;
__attribute__((noinline)) float ma(float *f, void *q)
{
    ua *u = q;
    *f = 2.0f;
    *u |= 0x80000000u;
    return *f;
}
/* the union's value is still kept in a register where nothing else can reach it */
__attribute__((noinline)) unsigned bits(float f)
{
    union { float f; unsigned u; } v;
    v.f = f;
    return v.u;
}
int main(void)
{
    U u;
    struct A a;
    float f;
    __builtin_printf("%a %a %g %g %x\n", h(27.0, 1), hp(&u, 1), an(&a, 2, 2), ma(&f, &f), bits(1.0f));
    if (bits(-0.0f) != 0x80000000u)
        __builtin_abort(); /* (declared by being builtins: no <stdlib.h> asked for) */
    return 0;
}
