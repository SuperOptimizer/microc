#include "tls.h"
__thread int lib_tls = 20;
static __thread int lib_static = 300;
static __thread char pad[100];
int lib_get_tls(void) { return lib_tls; }
int *lib_tls_addr(void) { return &lib_tls; }
void lib_bump_static(void) { lib_static += 5; pad[99]++; }
int lib_get_static(void) { return lib_static + pad[99]; }
