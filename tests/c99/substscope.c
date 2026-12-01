/* C99: the statements an if, a switch and a loop govern are blocks of their own, "if (x) c = sizeof(struct foo { int
   a; });" declares a struct foo that ends with that statement (gcc.dg c99-scope-2.c: "redefinition of 'foo'"). A
   loop's condition and body are read once for each copy made of them: the record they declare is no redefinition. */
#include <stdio.h>
int main(void)
{
    struct foo { int i0; };
    int a, b, c, d, r = 0;
    a = sizeof(struct foo);
    if (b = sizeof(struct foo { int i0; int i1; }))
        c = sizeof(struct foo { int i0; int i1; int i2; });
    else
        c = sizeof(struct foo { int i0; int i1; int i2; int i3; });
    r += a * 100 + b * 10 + c;
    r += (int)sizeof(struct foo) * 1000;
    switch (b = sizeof(struct foo { int i0; int i1; }))
    default:
        c = sizeof(struct foo { int i0; int i1; int i2; });
    r += b + c;
    do
        c = sizeof(struct foo { int i0; int i1; int i2; });
    while ((b = sizeof(struct foo { int i0; int i1; })), 0);
    r += b + c;
    d = 2;
    while ((b = sizeof(struct foo { int i0; int i1; })), d)
        (c = sizeof(struct foo { int i0; int i1; int i2; })), d--;
    r += b + c;
    for (d = 0; d < 3 && (b = sizeof(struct foo { int i0; int i1; })); d++)
        c = sizeof(struct foo { int i0; int i1; int i2; }) + d;
    r += b + c;
    for (d = 0; d < 3 && (b = sizeof(struct foo { int i0; int i1; })); d++)
        c = sizeof(struct foo);
    r += b + c;
    printf("%d %d\n", r, (int)sizeof(struct foo));
    return 0;
}
