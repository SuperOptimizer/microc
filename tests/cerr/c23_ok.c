// ok
#include <stddef.h>
#define A 1
#define A 1
#define B(x) x + 1
#define B(x) x + 1
_Alignas(16) int a;
_Alignas(int) char c;
register int rsp_reg __asm__("rsp");
int *restrict rp;
void g(register int r, int *p, void *v, const int *cp, unsigned *u) {
    (void)(p == v); (void)(p == NULL); (void)(p == 0); (void)(p < cp); (void)(p - cp); (void)(r ? p : v); (void)(r ? p : cp);
    (void)(p == (int *)u);
}
