/* C99: an if, a switch, a while and a do statement are blocks, as a for statement is: what their conditions declare
   (a tag, an enumeration constant) ends with the statement. "if (sizeof(struct foo { int a; double b; }))" left the
   new struct foo in scope after the if (gcc.dg c99-scope-1.c, tcc tests2 129_scopes.c). */
#include <stdio.h>
enum { in = 0 };
struct foo { char a; };
static int sfoo(void)
{
    if (sizeof(struct foo { int a; double b; char *c; void *d; }))
        (void)0;
    return sizeof(struct foo);
}
int main(void)
{
    int r = 0, n = 0;
    if (sizeof(enum { in = 1 }))
        r |= in ? 0 : 1;
    else
        r |= in ? 0 : 2;
    r |= in ? 4 : 0;
    switch (sizeof(enum { in = 1 })) {
    default: r |= in ? 0 : 8;
    }
    r |= in ? 16 : 0;
    while (sizeof(enum { in = 1 })) {
        r |= in ? 0 : 32;
        break;
    }
    r |= in ? 64 : 0;
    do {
        r |= in ? 128 : 0;
        n++;
    } while (n < 2 * (int)sizeof(enum { in = 1 }) && in);
    r |= in ? 256 : 0;
    for (; sizeof(enum { in = 1 });) {
        r |= in ? 0 : 512;
        break;
    }
    r |= in ? 1024 : 0;
    printf("%d %d %d\n", r, n, sfoo() == (int)sizeof(struct foo));
    return 0;
}
