/* Functions that are not taken into their callers: one that takes stack with alloca (or a variable length
   array), which a caller's loop would pile up (llvm-test-suite 2004-08-12-InlinerAndAllocas.c ran out of
   stack at -O3), and one that calls setjmp, whose second return must find the caller's variables as the
   call left them (2008-07-13-InlineSetjmp.c printed 1 for 10). */
#include <alloca.h>
#include <setjmp.h>
#include <stdio.h>
static int callee(int i)
{
    if (i != 0) {
        char *x = alloca(4000);
        sprintf(x, "%d\n", i);
        return x[0];
    }
    return 0;
}
static int vcallee(int i)
{
    char x[i % 7 + 4000];
    sprintf(x, "%d\n", i);
    return x[0];
}
jmp_buf g;
static int a(void) { longjmp(g, 1); }
static void b(int *x)
{
    if (setjmp(g))
        return;
    *x = 10;
    a();
}
int main(void)
{
    int i, j = 0, k = 0, v = 1;
    for (i = 0; i < 10000; ++i)
        j += callee(i);
    for (i = 0; i < 10000; ++i)
        k += vcallee(i);
    b(&v);
    printf("%d %d %d\n", j, k, v);
    return 0;
}
