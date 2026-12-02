/* An expression in 20000 pairs of parentheses, and one of 20000 unary operators: the parser goes down a level for
   each, which is more than the 8 MB of stack a shell gives. The compiler raises its own stack limit when it starts
   (os_stack_limit; gcc.c-torture/compile limits-exprparen.c and limits-structnest.c ended in a segmentation fault). */
#include <stdio.h>
#define O1 ((((((((((
#define O2 O1 O1 O1 O1 O1 O1 O1 O1 O1 O1
#define O3 O2 O2 O2 O2 O2 O2 O2 O2 O2 O2
#define O4 O3 O3 O3 O3 O3 O3 O3 O3 O3 O3
#define C1 ))))))))))
#define C2 C1 C1 C1 C1 C1 C1 C1 C1 C1 C1
#define C3 C2 C2 C2 C2 C2 C2 C2 C2 C2 C2
#define C4 C3 C3 C3 C3 C3 C3 C3 C3 C3 C3
#define N1 - - - - - - - - - -
#define N2 N1 N1 N1 N1 N1 N1 N1 N1 N1 N1
#define N3 N2 N2 N2 N2 N2 N2 N2 N2 N2 N2
#define N4 N3 N3 N3 N3 N3 N3 N3 N3 N3 N3
int main(int argc, char **argv)
{
    int a = O4 O4 argc + 41 C4 C4;
    int b = N4 N4 a + 1;
    (void)argv;
    printf("%d %d\n", a, b);
    return 0;
}
