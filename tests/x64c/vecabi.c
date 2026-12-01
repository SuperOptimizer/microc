/* The System V convention for 16-byte vectors: one xmm register (classes SSE, SSEUP) as an argument and as a result,
   also inside a structure or union that is nothing else, whatever -m options are given; not the two registers a
   record of four floats takes. Checked against functions written in assembly, which is what a library built by
   another compiler looks like from here. */
#include <stdarg.h>
#include <stdio.h>
typedef float V __attribute__((vector_size(16)));
typedef int I __attribute__((vector_size(16)));
typedef struct { V v; } SV;
typedef union { V v; I i; } UV;
typedef struct { float f[4]; } SF;

/* V asm_add(V a, V b): xmm0 + xmm1; SV asm_third(int, SV a, V b, SV c): xmm2; float asm_hi(V a): lane 3;
   float asm_call(void): c_sum((1 2 3 4), (10 20 30 40)) through xmm0 and xmm1; SF asm_sf(SF a): as it came */
__asm__(".text\n"
        ".globl asm_add\nasm_add:\n\taddps %xmm1, %xmm0\n\tret\n"
        ".globl asm_third\nasm_third:\n\tmovaps %xmm2, %xmm0\n\tret\n"
        ".globl asm_hi\nasm_hi:\n\tshufps $0xff, %xmm0, %xmm0\n\tret\n"
        ".globl asm_iadd\nasm_iadd:\n\tpaddd %xmm1, %xmm0\n\tret\n"
        ".globl asm_call\nasm_call:\n\tsubq $8, %rsp\n\tmovaps vabi_a(%rip), %xmm0\n\tmovaps vabi_b(%rip), %xmm1\n"
        "\tcall c_sum\n\taddq $8, %rsp\n\tret\n"
        ".globl asm_mk\nasm_mk:\n\tsubq $8, %rsp\n\tcall c_mk\n\tshufps $0xaa, %xmm0, %xmm0\n\taddq $8, %rsp\n\tret\n"
        ".globl asm_sf\nasm_sf:\n\tret\n");
V asm_add(V a, V b);
SV asm_third(int k, SV a, V b, SV c);
float asm_hi(V a);
UV asm_iadd(UV a, I b);
float asm_call(void);
float asm_mk(float x);
SF asm_sf(SF a);

V vabi_a = {1, 2, 3, 4}, vabi_b = {10, 20, 30, 40};

__attribute__((noinline)) float c_sum(V a, V b)
{
    return a[0] + a[1] + a[2] + a[3] + (b[0] + b[1] + b[2] + b[3]) * 100;
}

__attribute__((noinline)) V c_mk(float x)
{
    V v = {x, x + 1, x + 2, x + 3};
    return v;
}

__attribute__((noinline)) float c_va(int n, ...)
{
    va_list ap;
    float s = 0;
    va_start(ap, n);
    while (n--) {
        V v = va_arg(ap, V);
        s += v[0] + 2 * v[3] + (float)va_arg(ap, double) + (float)va_arg(ap, int);
    }
    va_end(ap);
    return s;
}

int main(void)
{
    V a = {1, 2, 3, 4}, b = {5, 6, 7, 8}, r;
    SV s = {{9, 10, 11, 12}}, t = {{13, 14, 15, 16}}, u;
    UV w;
    SF f = {{1.5f, 2.5f, 3.5f, 4.5f}};
    I k = {100, 200, 300, 400};
    r = asm_add(a, b);
    printf("%g %g %g %g\n", r[0], r[1], r[2], r[3]);
    u = asm_third(7, s, a, t);
    printf("%g %g %g %g\n", u.v[0], u.v[1], u.v[2], u.v[3]);
    printf("%g\n", asm_hi(b));
    w.i = k;
    w = asm_iadd(w, k);
    printf("%d %d %d %d\n", w.i[0], w.i[1], w.i[2], w.i[3]);
    printf("%g\n", asm_call());
    printf("%g\n", asm_mk(20));
    f = asm_sf(f);
    printf("%g %g %g %g\n", f.f[0], f.f[1], f.f[2], f.f[3]);
    printf("%g\n", c_va(9, a, 0.5, 1, b, 0.25, 2, a, 1.0, 3, b, 2.0, 4, a, 3.0, 5, b, 4.0, 6, a, 5.0, 7, b, 6.0, 8, a, 7.0, 9));
    return 0;
}
