/* A variable length array is given back when a goto leads back to before its declaration, also when the
   label stands in a block that was never entered (gcc.c-torture 20040811-1.c, vla-dealloc-1.c: two million
   rounds ran out of stack). [*] in a prototype. */
#include <stdio.h>
void *volatile sink;
long sum2(int n, int m, long a[*][*]);
void first(int n, char buf[const *]);
__attribute__((noinline)) long vla(int rounds)
{
    int n = 0;
    long sum = 0;
    if (0) {
    lab:;
    }
    {
        int a[n % 1000 + 1];
        a[0] = 1;
        a[n % 1000] = 2;
        sink = a;
        sum += a[0];
    }
    {
        long b[n % 100 + 1];
        b[n % 100] = n;
        sink = b;
        sum += b[n % 100] & 1;
        n++;
        if (n < rounds)
            goto lab;
    }
    return sum;
}
__attribute__((noinline)) long top(int rounds)
{
    int n = 0;
again:;
    long x[n % 1000 + 1];
    x[0] = 1;
    x[n % 1000] = 2;
    sink = x;
    n++;
    if (n < rounds)
        goto again;
    return x[0] + n;
}
int main(void)
{
    printf("%ld %ld\n", vla(2000000), top(2000000));
    return 0;
}
