/* The type of "c ? p : q" for two pointers has the qualifiers of what both point to ("c ? (volatile long *)p :
   (const long *)q" is a const volatile long *, it was the first operand's type), and 0 cast to a pointer to
   qualified void is no null pointer constant: with it the result points to void (tcc tests2 94_generic.c: "no
   association matches the type"). */
#include <stdio.h>
#define T(e) _Generic((e), long *: 1, const long *: 2, volatile long *: 3, const volatile long *: 4, void *: 5, \
                      const void *: 6, const volatile void *: 7, volatile void *: 8, int (*)[4]: 9, default: 0)
int main(void)
{
    long *lp = 0;
    void *vp = 0;
    const void *cvp = 0;
    int i = 0;
    printf("%d%d%d%d%d", T(i ? (long *)0 : (long *)0), T(i ? (volatile long *)0 : (const long *)0), T(i ? (long *)0 : 0),
           T(i ? 0 : (long *)0), T(i ? (long *)0 : (void *)0));
    printf("%d%d%d%d%d", T(i ? (long *)0 : vp), T(i ? (const long *)0 : vp), T(i ? lp : cvp),
           T(i ? (volatile long *)0 : (const void *)0), T(i ? (volatile long *)0 : (const void *)1));
    printf("%d%d\n", T(i ? (int (*)[4])0 : (int (*)[])0), T(i ? (const long *)lp : lp));
    return 0;
}
