/* tests/gsp_vadd.c: gsp_vadd CUBIN: is vadd's code in it that of gsp_vadd.h, all of a section of it, and
   is vadd_cubin.h all of it? (gsp_check.sh) */
#include "../gsp_vadd.h"
#include "vadd_cubin.h"
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
    static unsigned char b[1 << 16];
    FILE *f = argc == 2 ? fopen(argv[1], "rb") : 0;
    size_t n = f ? fread(b, 1, sizeof b, f) : 0;
    unsigned long long at, off, size;
    if (n < 64) return printf("FAIL gsp_vadd.h: no cubin\n"), 1;
    if (n != sizeof vadd_cubin || memcmp(b, vadd_cubin, n)) return printf("FAIL tests/vadd_cubin.h is not what nvrmtool makes of t/vadd.ptx\n"), 1;
    memcpy(&at, b + 0x28, 8);
    for (unsigned i = 0, k = b[0x3c]; i < k && at + 64 * (i + 1) <= n; i++) { /* its sections: 64 bytes each */
        memcpy(&off, b + at + 64 * i + 0x18, 8), memcpy(&size, b + at + 64 * i + 0x20, 8);
        if (size == sizeof vadd_code && off + size <= n && !memcmp(b + off, vadd_code, sizeof vadd_code)) return printf("ok gsp_vadd.h: as nvrmtool makes it\n"), 0;
    }
    printf("FAIL gsp_vadd.h is not what nvrmtool makes of t/vadd.ptx\n");
    return 1;
}
