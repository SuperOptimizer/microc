/* What C99 and C23 took away, under -std=gnu89: K&R definitions, "f()" that takes anything, implicit int, a function
   called without a declaration, bool / true / false as the program's own names. (The default is gnu23.) */
int printf(const char *, ...);
int old(a, b, c)
int a;
char c;
long b;
{
    return a + (int)b + c;
}
int two(a, b) int a, b; { return a + b; }
int any();
static count;
implicit(x) { return x + 1; }
int true = 7, false = 8;
typedef int bool;
int main()
{
    bool b = 3;
    register r = 4;
    count = undeclared(5);
    printf("%d %d %d %d %d %d %d %d\n", old(1, 2L, 3), two(4, 5), any(1, 2, 3), implicit(9), true + false, b, r, count);
    return 0;
}
int any(a, b, c) int a, b, c; { return a * b * c; }
int undeclared(int x) { return x * 2; }
