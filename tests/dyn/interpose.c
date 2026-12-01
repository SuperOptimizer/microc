/* Which definition a name means. The program defines hook() and so does the shared object: the object's own calls
   reach the program's (unless the object was linked -Bsymbolic, or the function is hidden or protected there).
   A weak definition in the object gives way to the program's; an object named in LD_PRELOAD comes before the
   objects the program needs. */
#include <stdio.h>
#include <string.h>
int hook(void) { return 1; }
int weak_fn(void) { return 10; }
int call_hook(void);
int call_weak(void);
int call_hidden(void);
int call_protected(void);
int prot(void) { return 5; }
int sym_call_hook(void);
int pre_value(void);
int call_pre(void);
int main(void)
{
    printf("hook via lib: %d\n", call_hook());
    printf("weak via lib: %d\n", call_weak());
    printf("hidden via lib: %d\n", call_hidden());
    printf("protected via lib: %d\n", call_protected());
    printf("symbolic lib: %d\n", sym_call_hook());
    printf("preloadable: %d %d\n", pre_value(), call_pre());
    return 0;
}
