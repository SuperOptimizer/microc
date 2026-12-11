// error: incompatible pointer types
// flags: -std=c23 -Werror=incompatible-pointer-types
struct A { int x; }; struct B { int x; };
struct B *f(struct A *a) { float *q = (int *)0 + 0; (void)q; return a; }
