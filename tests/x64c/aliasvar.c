/* An object under a second name (alias), and a function compiled without type-based aliasing
   (gcc.c-torture alias-1.c, alias-2.c, pr79043.c: all three wrong from -O1 on). */
#include <stdio.h>
int a[10] = {0};
extern int b[10] __attribute__((alias("a")));
int off;
int val;
int *ptr = &val;
float *ptr2 = (float *)&val;
__attribute__((optimize("-fno-strict-aliasing"))) void typepun(void) { *ptr2 = 0; }
static inline __attribute__((always_inline, optimize("-fno-strict-aliasing"))) void typepun2(void) { *ptr2 = 0; }
int main(void)
{
    int r1, r2;
    b[off] = 1;
    a[off] = 2;
    printf("%d\n", b[off]);
    *ptr = 1;
    typepun();
    r1 = *ptr;
    *ptr = 1;
    typepun2();
    r2 = *ptr;
    printf("%d %d\n", r1, r2);
    return 0;
}
