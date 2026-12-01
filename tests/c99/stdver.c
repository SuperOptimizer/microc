/* -std=iso9899:1999 is C99: it was taken for C89 (the "89" of "iso9899"), restrict was no keyword then and
   "int *restrict *p" a syntax error (gcc.dg c99-condexpr-1.c, c99-restrict-2.c, c99-restrict-4.c).
   __STDC_VERSION__ is the standard's that -std names, 199901L here (it was 201710L for every one before C23). */
#include <stdio.h>
int *restrict *r_ipp;
int *restrict x[2];
void *restrict const a[2];
static int f(int *restrict p, const int *restrict q) { *p = *q + 1; return *p; }
int main(void)
{
    int v = 0, w = 41;
    printf("%ld %d\n", __STDC_VERSION__, f(&v, &w));
    return 0;
}
