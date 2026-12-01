/* The checked forms fortified headers call, __builtin___memcpy_chk (d, s, n, size) and the rest of the family:
   compiled as the plain functions' calls, without the size (and flag) arguments; they were undeclared functions
   (gcc.c-torture compile and gcc.dg/torture: 15 tests). The expected output is gcc's. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#define os(p) __builtin_object_size(p, 0)
static int vp(char *d, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = __builtin___vsnprintf_chk(d, 32, 0, os(d), fmt, ap);
    va_end(ap);
    return r;
}
int main(void)
{
    char a[32], b[32] = {0}, c[64];
    int n;
    __builtin___memset_chk(a, 'x', 31, os(a));
    a[31] = 0;
    __builtin___strcpy_chk(a, "hello", os(a));
    __builtin___memcpy_chk(b, a, 6, os(b));
    __builtin___strcat_chk(b, ", w", os(b));
    __builtin___strncat_chk(b, "orld!!!", 4, os(b));
    __builtin___memmove_chk(b + 1, b, 12, os(b));
    n = __builtin___sprintf_chk(c, 0, os(c), "%s|%d", b, 42);
    n += __builtin___snprintf_chk(c + n, 10, 0, os(c), "|%s", "0123456789abc");
    n += vp(a, "%d-%s", 7, "z");
    __builtin___printf_chk(0, "%s %s %d %s\n", c, a, n, (char *)__builtin___stpcpy_chk(b, "ab", os(b)) - 2);
    __builtin___fprintf_chk(stdout, 0, "%d %s\n", (int)strlen((char *)__builtin___strncpy_chk(b, "abcdef", 3, os(b))), "end");
    return 0;
}
