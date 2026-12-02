/* [[mcc::static]]: a function made anew for each value of its first parameter. In the body the parameter is a
   constexpr object (it sizes an array, stands in static_assert and case); equal values share an instance; a table
   row at an index of the run chooses among the instances of all rows. */
#include <stdio.h>
typedef struct { short ci, co; bool relu; int k[2]; } row;
constexpr row TAB[4] = {{32, 64, true, {3, 3}}, {64, 64, false, {1, 1}}, {32, 64, true, {3, 3}}, {8, 16, false, {5, 7}}};
static const row OLD[2] = {{8, 8, false, {1, 2}}, {16, 8, true, {2, 2}}};
constexpr row ONE = {8, 16, false, {5, 7}};
constexpr row made(int c) { row r = {(short)c, (short)(2 * c), c > 8, {1, c / 8}}; return r; }

int conv(const row s [[mcc::static]], int *out, int n)
{
    int w[s.k[0] * s.k[1]];
    int t = 0;
    static_assert(s.ci % 8 == 0);
    for (int i = 0; i < s.k[0] * s.k[1]; i++)
        w[i] = i * s.co;
    for (int i = 0; i < (int)(sizeof w / sizeof w[0]); i++)
        t += w[i];
    switch (n) {
    case s.k[1]: t += 1000; break;
    }
    if (s.relu)
        t = -t;
    for (int i = 0; i < n; i++)
        out[i] = t + s.ci;
    return (int)(sizeof w / sizeof w[0]);
}
int scale(int f [[mcc::static]], int x) { return x * f; }
static double gain(double g [[mcc::static]], double x) { return g * x; }
/* an instance that calls another: the value goes on as a constant */
int twice(const row s [[mcc::static]], int *out) { return conv(s, out, 1) + scale(s.k[0], 2); }
int pick(int j, int *o) { return conv(TAB[j], o, 1); } /* (j is not known here) */
int older(int j, int *o) { return conv(OLD[j], o, 2); }

int main(int argc, char **argv)
{
    volatile int v = 0;
    int o[2], r;
    (void)argv;
    r = conv(TAB[0], o, 2);
    printf("%d %d %d\n", r, o[0], o[1]);
    r = conv(ONE, o, 1);
    printf("%d %d\n", r, o[0]);
    r = conv(made(16), o, 2);
    printf("%d %d\n", r, o[0]);
    for (int j = 0; j < 4; j++) {
        r = pick(j + v, o);
        printf("%d:%d,%d ", j, r, o[0]);
    }
    printf("\n%d %d %d %d\n", older(v, o), o[1], older(v + 1, o), o[0]);
    printf("%d %d %d %g\n", scale(3, argc), scale(3, 5), scale(1 + 6, argc), gain(0.5, 3));
    printf("%d %d\n", twice(TAB[3], o), o[0]);
    return 0;
}
