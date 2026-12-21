/* what a kernel is compiled from (tests/x64kern.sh) */
typedef unsigned long u64;
struct big { u64 a[12]; };
struct big g1, g2;
int counter;
u64 table[4] = {1, 2, 3, 4};
extern char image_end[];
void *memcpy(void *d, const void *s, u64 n) /* what a copy of a structure calls */
{
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
void copy(void) { g1 = g2; }
int leaf(int a, int b) { return a * 3 + b; }
u64 sum(const u64 *p, u64 n)
{
    u64 s = 0, i;
    for (i = 0; i < n; i++) s += p[i];
    return s;
}
void fill(int *p, u64 n)
{
    u64 i;
    for (i = 0; i < n; i++) p[i] = 7;
}
int say(const char *fmt, ...)
{
    __builtin_va_list ap;
    int r;
    __builtin_va_start(ap, fmt);
    r = __builtin_va_arg(ap, int) + *fmt;
    __builtin_va_end(ap);
    return r;
}
u64 start(void) { copy(), fill(&counter, 1); return sum(table, 4) + (u64)leaf(counter, 1) + (u64)say("x", 2) + (u64)image_end; }
#ifdef FLOAT
double half(double x) { return x / 2; }
#endif
