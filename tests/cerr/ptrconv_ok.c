// ok
// flags: -std=c23 -Werror=incompatible-pointer-types
#include <stdint.h>
struct A { int x; };
void g(const int64_t *); void h(unsigned *); void k(const void *); void m(char *);
int fn(int); typedef int (*Fp)(int);
void f(int64_t *p, int *q, struct A *a, unsigned char *u, long long *ll, const char *const *cc, char **c, int (*arr)[4], int m4[3][4])
{
    void *v = a; struct A *b = v; (void)b;
    g(p); g(ll); h(q); k(a); k(q); m((char *)u); g((void *)0); g(0);
    const char *const *d = c; (void)d; (void)cc;
    int (*r)[4] = m4; (void)r; (void)arr;
    Fp fp = fn; (void)fp;
    const int *ci = q; (void)ci;
}
