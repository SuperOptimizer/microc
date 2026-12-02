/* C99: the size of an array in a parameter is any expression, of the parameters before it too: "double a[n][m]"
   after "int n, int m" was "'n' undeclared" (or, of a global, "integer constant expression required"). The sizes
   are worked out once, in order, when the function is entered ("int array[i++]" counts i up); and sizeof of a type
   with such a size computes it (sizeof(int[m]) was refused). gcc.c-torture execute/970217-1.c, pr77767.c,
   pr22061-1.c, tcc tests2 100_c99array-decls.c, chibicc test/vla.c. The expected output is gcc's. */
#include <stdio.h>
int N = 3;
double sum2(int n, int m, double a[n][m]);
double sum2(int n, int m, double a[n][m])
{
    double s = 0;
    int i, j;
    for (i = 0; i < n; i++)
        for (j = 0; j < m; j++)
            s += a[i][j] * (i + 1);
    return s + (double)sizeof(a[0]) + (double)sizeof(*a) / sizeof(a[0][0]);
}
static int sub(int i, int array[i++]) { return i + (int)sizeof(array); }
void bar(char a[2][N]) { a[1][0] = (char)N; }
static long tr(int n, int a[n][n][n + 1]) { return a[1][1][1] + (long)sizeof(a[0]) + (long)sizeof(a[0][0]); }
static int vp(int n, int (*p)[n], int k) { return p[1][k] + (int)sizeof *p; }
static int cnt(const int n, const char s[static n + 1]) { int c = 0, i; for (i = 0; i < n; i++) c += s[i] == 'a'; return c; }
static int fp(int n, int (*f)(int m, int a[m]), int a[__restrict n]) { return f(n, a); }
static int tot(int m, int a[m]) { int s = 0, i; for (i = 0; i < m; i++) s += a[i]; return s + (int)sizeof(int[m]); }
int old(int a, int b) { return a + b; } /* (as a K&R definition: tests/c89/knr.c) */
int none() { return 5; }
int main(void)
{
    double a[2][3] = {{1, 2, 3}, {4, 5, 6}};
    int arr[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    char c[2][3] = {{0}};
    int t[2][2][3] = {{{1, 2, 3}, {4, 5, 6}}, {{7, 8, 9}, {10, 11, 12}}};
    int q[3][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}, {9, 10, 11, 12}};
    bar(c);
    printf("%g %d %d %ld %d %d %d %d %d\n", sum2(2, 3, a), sub(10, arr), c[1][0], tr(2, t), vp(4, q, 2), cnt(5, "banana"), fp(10, tot, arr), old(1, 2), none());
    return 0;
}
