#define _GNU_SOURCE
#include <dlfcn.h>
extern int events;
extern int one_state;
int one_value(void);
int shadowed(void);
__attribute__((constructor)) static void two_ctor(void) { events += 10; }
__attribute__((destructor)) static void two_dtor(void) { events += 1000; }
int two_value(void) { return one_value() + one_state; }
int two_shadowed(void) { return shadowed(); }
int main_fn(void) { return -1; } /* the program's comes first */
int two_next(void)
{
    int (*next)(void) = (int (*)(void))dlsym(RTLD_NEXT, "main_fn");
    int (*first)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "main_fn");
    return (next ? 1 : 0) + (first && first() == 1234 ? 10 : 0);
}
