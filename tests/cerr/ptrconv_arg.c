// warning: argument: incompatible pointer types
#include <stdint.h>
void g(const int64_t *);
struct F { int cv[11]; };
void f(struct F *f) { g(f->cv); }
