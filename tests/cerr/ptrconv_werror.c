// error: argument: incompatible pointer types
// flags: -std=c23 -Werror=incompatible-pointer-types
#include <stdint.h>
void g(const int64_t *);
void f(int *p) { g(p); }
