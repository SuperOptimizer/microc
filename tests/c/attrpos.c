/* __attribute__ in a declarator before the '*' it goes with (c-testsuite 00210.c, tcc tests2 82_attribs_position.c:
   "int (ATTR *)(void)" in a cast was "expected ')' before '*'"). */
#include <stdio.h>
#define ATTR __attribute__((__unused__))
int fp(void) { return 7; }
int (ATTR *gp)(void) = fp;
int main(void)
{
    int a = ((ATTR int (*)(void))fp)();
    int b = ((int (ATTR *)(void))fp)();
    int (ATTR * ATTR lp)(void) = fp;
    printf("%d %d %d %d\n", a, b, gp(), lp());
    return 0;
}
