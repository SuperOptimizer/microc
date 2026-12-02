/* Large blocks (above 128 KB: mappings of their own): realloc moves a mapping without copying it (mremap), and keeps
   what it held; calloc gives zeros both from a new mapping (not cleared again: the kernel's pages are zero) and from a
   freed one taken again (cleared). A buffer grown 1.5x at a time from 4 KB to 256 MB copied every step and faulted
   every page in afresh (3,800x glibc's time); now it takes faults for the pages written only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static long minflt(void)
{
    char buf[1024], *p;
    long v = -1;
    int field;
    FILE *f = fopen("/proc/self/stat", "r");
    size_t n;
    if (!f)
        return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    p = strrchr(buf, ')');
    if (!p)
        return -1;
    for (field = 2; *p && field < 10; p++)
        if (*p == ' ')
            field++;
    sscanf(p, "%ld", &v);
    return v;
}

static int zeros(const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; i += 997)
        if (p[i])
            return 0;
    return !p[n - 1];
}

int main(void)
{
    /* growth: a mark every 64 KB stays where it was written */
    size_t n = 4096;
    unsigned char *p = malloc(n);
    int ok = 1;
    long f0 = minflt(), df;
    memset(p, 7, n);
    while (n < ((size_t)256 << 20)) {
        size_t m = n + n / 2;
        p = realloc(p, m);
        for (size_t i = n & ~(size_t)0xffff; i < m; i += 0x10000)
            if (i >= n)
                p[i] = (unsigned char)(i >> 16);
        for (size_t i = 0x10000; i < n; i += 0x10000 * 37)
            ok &= p[i] == (unsigned char)(i >> 16);
        ok &= p[0] == 7 && p[4095] == 7;
        n = m;
    }
    df = minflt() - f0;
    printf("grown to %zu MB, contents %s\n", n >> 20, ok ? "kept" : "LOST");
    /* (256 MB is 65,536 pages; the marks are 4,096 of them) */
    printf("%s\n", f0 >= 0 && df < 20000 ? "not copied" : "copied");
    if (!(df < 20000))
        printf("faults %ld\n", df);
    /* shrinking below half, and growing again */
    p = realloc(p, (size_t)1 << 20);
    ok = p[0] == 7 && p[0x10000] == 1 && p[0xf0000] == 15;
    p = realloc(p, (size_t)3 << 20);
    ok &= p[0] == 7 && p[0xf0000] == 15;
    printf("shrunk and grown: %s\n", ok ? "kept" : "LOST");
    free(p);
    /* calloc: new mappings, and freed ones taken again after being written */
    for (int r = 0; r < 3; r++) {
        unsigned char *a[4];
        size_t sz[4] = {(size_t)200 << 10, (size_t)1 << 20, (size_t)5 << 20, (size_t)33 << 20};
        ok = 1;
        for (int k = 0; k < 4; k++) {
            a[k] = calloc(sz[k], 1);
            ok &= a[k] && zeros(a[k], sz[k]);
        }
        for (int k = 0; k < 4; k++)
            memset(a[k], 0x5a, sz[k]), free(a[k]);
        printf("calloc round %d: %s\n", r, ok ? "zero" : "NOT ZERO");
    }
    return 0;
}
