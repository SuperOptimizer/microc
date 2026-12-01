/* Statements in an expression that is not evaluated (the dead arm of ?: or && with a constant, sizeof) open blocks
   that nothing leads to; the last was left with no terminator and the others with predecessors that were emptied,
   and the simplifier of the flow graph died on them (gcc.c-torture compile/pr33382.c at -O0, pr17913.c at -O1 and
   up: SIGSEGV in simplify_cfg). */
#include <stdio.h>
void *L;
static int f(char *arg, long s1, long s2)
{
    return __builtin_constant_p(L) && 4
               ? (__builtin_constant_p(arg) && 1 ?: ({ int r = 1; if (s1 == 0) { if (s1 == 0) { r = 3; } } r; }))
               : (__builtin_constant_p(arg) ? (__builtin_constant_p(L) ?: ({ char r = arg[0]; if (s2 > 0 && r == 0) { if (s2 > 1 && r == 0) { r = 9; } } r; }))
                                            : (int)s1 + arg[1]);
}
static int g(int x)
{
    int n = 0;
    n += 0 ? ({ int r = 1; while (x) { if (x & 1) r++; x >>= 1; } r; }) : 5;
    n += 1 || ({ int r = 0; for (;;) { if (x) break; r++; } r; });
    n += 0 && ({ int r; if (x) r = 1; else r = 2; r; });
    n += (int)sizeof(({ int r = 0; if (x) r = 1; r; }));
    n += 1 ? 7 : ({ int r = 2; switch (x) { case 1: r = 3; break; default: r = 4; } r; });
    return n;
}
int main(void)
{
    char s[] = "ab";
    printf("%d %d\n", f(s, 2, 3), g(5));
    return 0;
}
