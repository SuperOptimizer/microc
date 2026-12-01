/* va_start with the list alone, as C23 has it (the second argument was never used: gcc.c-torture execute/pr117432.c
   said "macro 'va_start' takes 2 arguments, 1 given"); and alloca called with no declaration is the builtin, as with
   gcc and clang, not an undefined function int alloca() (execute/20020314-1.c, 20040223-1.c: "undefined symbol"). */
#include <stdarg.h>
#include <stdio.h>
static int sum(int z, ...)
{
    va_list ap;
    int s = z, v;
    va_start(ap);
    while ((v = va_arg(ap, int)) != 0)
        s += v;
    va_end(ap);
    return s;
}
static double mix(int n, ...)
{
    va_list ap;
    double s = 0;
    va_start(ap, n);
    while (n--)
        s += va_arg(ap, double) + va_arg(ap, long);
    va_end(ap);
    return s;
}
int main(void)
{
    char *p = alloca(16);
    p[0] = 'x';
    printf("%d %g %c\n", sum(1, 2, 3, 0), mix(2, 1.5, 2L, 2.5, 3L), p[0]);
    return 0;
}
