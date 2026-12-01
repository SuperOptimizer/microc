/* max_align_t in <stddef.h> (C11) and the predefined names of the least, fast and sig_atomic types that headers
   and programs build their own <stdint.h> from ('max_align_t' undeclared, '__INT_LEAST8_TYPE__' undeclared: gcc.dg
   c11-align-2.c, c99-stdint-5.c). */
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#define SAME(a, b) _Generic((a)0, b: 1, default: 0)
int main(void)
{
    printf("%d %d\n", (int)(_Alignof(max_align_t) >= _Alignof(long long)), (int)(sizeof(max_align_t) >= sizeof(long double)));
    printf("%d%d%d%d%d%d%d%d", SAME(__INT_LEAST8_TYPE__, int_least8_t), SAME(__INT_LEAST16_TYPE__, int_least16_t),
           SAME(__INT_LEAST32_TYPE__, int_least32_t), SAME(__INT_LEAST64_TYPE__, int_least64_t),
           SAME(__UINT_LEAST8_TYPE__, uint_least8_t), SAME(__UINT_LEAST16_TYPE__, uint_least16_t),
           SAME(__UINT_LEAST32_TYPE__, uint_least32_t), SAME(__UINT_LEAST64_TYPE__, uint_least64_t));
    printf("%d%d%d%d%d%d%d%d%d\n", SAME(__INT_FAST8_TYPE__, int_fast8_t), SAME(__INT_FAST16_TYPE__, int_fast16_t),
           SAME(__INT_FAST32_TYPE__, int_fast32_t), SAME(__INT_FAST64_TYPE__, int_fast64_t),
           SAME(__UINT_FAST8_TYPE__, uint_fast8_t), SAME(__UINT_FAST16_TYPE__, uint_fast16_t),
           SAME(__UINT_FAST32_TYPE__, uint_fast32_t), SAME(__UINT_FAST64_TYPE__, uint_fast64_t),
           SAME(__SIG_ATOMIC_TYPE__, sig_atomic_t));
    return 0;
}
