/* __builtin_assume(e): a builtin (it was an implicit declaration and then an undefined symbol); e is not evaluated. */
#include <stdio.h>
static int n;
static int f(int x)
{
    __builtin_assume(x > 0);
    __builtin_assume(n++ < 5);
    return x + n;
}
int main(void)
{
    int a = f(3), b = f(4);
    __builtin_assume(a == 3 && b == 4);
    printf("%d %d %d\n", a, b, n);
    return 0;
}
