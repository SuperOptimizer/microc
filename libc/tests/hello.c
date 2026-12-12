#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

int main(void)
{
    char buf[64];
    double x = strtod("2.5", NULL);
    snprintf(buf, sizeof buf, "%s %d %.3f", "hello", (int)strlen("microlibc"), sqrt(x * x));
    puts(buf);
    return 0;
}
