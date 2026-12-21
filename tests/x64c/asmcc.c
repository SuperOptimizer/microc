/* x86-64 only: "=@ccCOND" outputs (a flag as the template leaves it), beside others, in several widths; and attributes
   written [[gnu::name(a, b)]] with a comma between their arguments */
#include <stdarg.h>
#include <stdio.h>
[[gnu::format(printf, 1, 2)]] static int say(const char *fmt, ...);
[[noreturn, gnu::format(printf, 1, 2), gnu::cold]] void never(const char *fmt, ...);
static int say(const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}
static _Bool add_carry(unsigned long a, unsigned long b, unsigned long *sum)
{
    _Bool c;
    __asm__("addq %2, %0" : "=r"(*sum), "=@ccc"(c) : "r"(b), "0"(a));
    return c;
}
static int below(long a, long b)
{
    int l, z;
    __asm__("cmpq %3, %2" : "=@ccl"(l), "=@ccz"(z) : "r"(a), "r"(b));
    return l * 10 + z;
}
static unsigned long bit(const unsigned *p, unsigned n)
{
    unsigned long r;
    __asm__("btl %2, %1" : "=@ccnc"(r) : "m"(*p), "r"(n));
    return r;
}
int main(void)
{
    unsigned long s;
    unsigned w = 0xa5;
    int k;
    say("%d", add_carry(~0ul, 1, &s));
    say(" %lu", s);
    say(" %d", add_carry(40, 2, &s));
    say(" %lu\n", s);
    say("%d %d %d\n", below(-1, 1), below(1, -1), below(7, 7));
    for (k = 0; k < 8; k++)
        say("%lu", bit(&w, (unsigned)k));
    say("\n");
    return 0;
}
