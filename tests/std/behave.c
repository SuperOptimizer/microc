/* What a program can see of the standard it is compiled for (tests/std.sh: every -std, against behave.expect,
   which is what gcc 15 and clang 22 print). */
#include <stdio.h>
#if defined __STDC_VERSION__ && __STDC_VERSION__ >= 199901L
#include <stdbool.h>
#endif
int main(void)
{
    int slash = 4 //**/ 2
        ;
#ifdef __STDC_VERSION__
    printf("version %ld", (long)__STDC_VERSION__);
#else
    printf("version none");
#endif
#ifdef __STRICT_ANSI__
    printf(" strict");
#endif
    printf(" stdc %d", __STDC__);
    printf(" slash %d", slash);
    printf(" trigraph %d", (int)sizeof "??=");
#ifdef true
    printf(" true %d", (int)sizeof(true));
#elif defined __STDC_VERSION__ && __STDC_VERSION__ >= 202311L
    printf(" true %d", (int)sizeof(true));
#endif
    printf("\n");
    return 0;
}
