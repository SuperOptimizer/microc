/* __builtin_constant_p of a string literal is 1, as gcc has it (it was 0: gcc.c-torture execute bcp-1.c);
   headers choose between an inline and a called form of the string functions by it. */
#include <stdio.h>
static int k(const char *s) { return __builtin_constant_p(s) ? 100 : 0; }
int (*volatile kp)(const char *) = k;
int main(int argc, char **argv)
{
    printf("%d %d %d %d\n", __builtin_constant_p("hi"), __builtin_constant_p("a" "b"), __builtin_constant_p(argv[0]),
           kp(argv[0]) + __builtin_constant_p((1234 + 45) & ~7) + (argc > 100));
    return 0;
}
