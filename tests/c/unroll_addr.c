/* A counted loop whose body takes the counter's address is not unrolled with the counter made a constant in each copy
   (dropbear's svr-auth.c: for (ngroups = 32; ngroups <= MAX; ngroups *= 2) getgrouplist(.., &ngroups) gave "cannot take
   the address of this expression"). A binary & of the counter still unrolls. */
#include <stdio.h>

static int grow(int *n)
{
    if (*n == 64)
        *n = 48; /* (getgrouplist: the count it needs) */
    return *n;
}

int main(void)
{
    int n, s = 0, m = 0, i;
    for (n = 32; n <= 128; n *= 2)
        s += grow(&n);
    for (i = 0; i < 4; i++)
        m += 6 & i;
    for (i = 0; i < 3; i++) {
        int *p = &i;
        m += *p;
    }
    printf("%d %d %d\n", s, n, m);
    return 0;
}
