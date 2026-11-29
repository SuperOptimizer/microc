/* scanf's floating conversions on what printf writes for the special values and hexadecimal floats: nan, -nan, inf, -inf,
   infinity, NAN(123), 0x1.8p3, -0X10P-2, besides plain numbers; a name that is no number assigns nothing */
#include <math.h>
#include <stdio.h>

static void one(const char *s)
{
    double d = 12345;
    float f = 12345;
    char rest[16] = "";
    int n = sscanf(s, "%lf%15s", &d, rest);
    int m = sscanf(s, "%f", &f);
    printf("%-12s n %d m %d  ", s, n, m);
    if (isnan(d))
        printf("%s", signbit(d) ? "-nan" : "nan");
    else
        printf("%g", d);
    printf("  rest '%s'\n", rest);
}

int main(void)
{
    const char *t[] = {"nan", "-nan", "inf", "-inf", "infinity", "INF", "NAN(123)", "nanx", "infx", "0x1.8p3", "-0X10P-2", "0x",
                       "1.5e3", "-.25", "nope", "in", "+inf", "2.5e", 0};
    int k;
    double a, b, c;
    for (k = 0; t[k]; k++)
        one(t[k]);
    k = sscanf("1.5 nan 3", "%lf %lf %lf", &a, &b, &c);
    printf("row: %d %g %s %g\n", k, a, isnan(b) ? "nan" : "?", c);
    return 0;
}
