/* "x |= f ()" reads x after f has run, as with gcc and clang: programs are written against that order,
   though the language leaves it open (gcc PR c/58943, gcc.c-torture pr58943.c: 3 here, 131 there). */
#include <stdio.h>
unsigned x[1] = {2};
int n = 1;
__attribute__((noinline)) unsigned f(void) { x[0] |= 128; return 1; }
__attribute__((noinline)) int g(void) { n *= 10; return 5; }
int main(void)
{
    x[0] |= f();
    n += g();
    printf("%u %d\n", x[0], n);
    return 0;
}
