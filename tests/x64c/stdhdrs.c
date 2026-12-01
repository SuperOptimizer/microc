/* The small headers of C99 and C11 that mcc's C library for Linux lacked (<iso646.h>, <stdalign.h>,
   <stdnoreturn.h>, <uchar.h>), DECIMAL_DIG and the rest of C11's <float.h>, what <float.h> says under the
   names gcc and clang predefine (__DBL_MAX__ ...), and __TIMESTAMP__ (8cc and chibicc's tests of them;
   gcc.c-torture's ieee tests use the predefined names). */
#include <float.h>
#include <iso646.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdnoreturn.h>
#include <string.h>
#include <uchar.h>
noreturn void stop(int c);
alignas(32) char buf[3];
int main(void)
{
    char16_t c = u'x';
    char32_t d = U'y';
    printf("%d %d %d %d %d %d\n", DECIMAL_DIG, FLT_DECIMAL_DIG, DBL_DECIMAL_DIG, FLT_EVAL_METHOD, (int)alignof(double), (int)(sizeof c + sizeof d));
    printf("%d %d %d %d\n", __DBL_MAX__ == DBL_MAX, __FLT_MIN__ == FLT_MIN, __DBL_EPSILON__ == DBL_EPSILON, __DBL_MANT_DIG__ + __FLT_MANT_DIG__ + __DBL_MIN_EXP__);
    printf("%g %g %d\n", (double)FLT_TRUE_MIN, DBL_TRUE_MIN, (int)(strlen(__TIMESTAMP__) > 10));
    if (c == 'x' and not (d == 'x') and ((unsigned long)buf bitand 31) == 0)
        stop(0);
    return 1;
}
#include <stdlib.h>
void stop(int c) { exit(c); }
