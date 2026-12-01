/* C23: a label (a name, case, default) before a declaration and at the end of a block; they were for C++ and, at
   the end of a block, for plain labels only ("expected expression before int": gcc.dg c11-labels-1.c,
   c23-labels-1.c). */
#include <stdio.h>
typedef int T;
static int f(int x)
{
    goto b;
a:  int i = 2 * x;
    goto c;
b:  T j = x + 1;
    x = j;
    goto a;
c:  switch (x) {
    case 3: int k = i + 1;
        return k;
    case 5: T m = 9; i += m;
    default:
    }
    {
        if (i > 100)
            goto end;
        i *= 3;
    end:
    }
    return i;
}
int main(void)
{
    printf("%d %d %d\n", f(2), f(4), f(7));
    return 0;
}
