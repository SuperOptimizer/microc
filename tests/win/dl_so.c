#include <math.h>
#include <stdlib.h>
#include <string.h>
static _Thread_local int calls;
_Thread_local long shown = 7;
static int inited;
__attribute__((constructor)) static void c(void) { inited = 42; }
int bump(void) { return ++calls; }
long *where(void) { return &shown; }
double f(double x)
{
    char *p = malloc(100);
    memset(p, 3, 100);
    const double r = sin(x) + p[50];
    free(p);
    return r;
}
int init_seen(void) { return inited; }
