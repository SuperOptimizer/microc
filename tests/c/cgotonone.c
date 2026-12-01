/* "goto *p" in a function that takes the address of none of its labels was an error; such code is written in
   branches that are never run (gcc.c-torture compile 920502-1.c and seven more). Going there ends the program. */
#include <stdio.h>
static void *tab[2];
static int f(int k, void *p)
{
    if (k > 5)
        goto *p; /* never run */
    return k + 1;
}
static int g(int k)
{
    if (!tab[0]) { tab[0] = &&a; tab[1] = &&b; }
    goto *tab[k & 1];
a:  return 10;
b:  return 20;
}
int main(void)
{
    printf("%d %d %d\n", f(1, 0), g(0), g(1));
    return 0;
}
