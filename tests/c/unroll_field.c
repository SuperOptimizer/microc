/* for (p->n = 0; ..): the loop counts with a field, not with the variable of the same name, which the unroller set to
   the loop's first value (n was 0 after the loop: nothing said so). */
#include <stdio.h>
#include <stdlib.h>

typedef struct { int n, v[64]; } list;
__attribute__((noinline)) static int odd(list *l, const int *s) { l->v[l->n] = *s; return *s & 1; }

int main(int argc, char **argv)
{
    const long n = argc > 5 ? atol(argv[1]) : 10;
    int s[10], at[64], k = 7;
    list a = {0}, *l = &a;
    struct { int k; } b;
    for (long i = 0; i < n; i++)
        s[i] = (int)(i * 3);
    for (long i = 0; i < n;) {
        for (l->n = 0; i < n && l->n < 3; i++)
            if (odd(l, &s[i]))
                at[l->n++] = (int)i;
        printf("%ld %d %d\n", n, l->n, at[0]);
    }
    for (b.k = 2; b.k < 5 && k < 100; b.k++) /* (a dot, and the step a field's too) */
        k += b.k;
    printf("%ld %d %d\n", n, k, b.k);
    return 0;
}
