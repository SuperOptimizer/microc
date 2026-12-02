/* memcpy, memmove, memset, memcmp, memchr, strlen (libc/linux/sys/x86_64/string_x64.c on x86-64) against byte
   loops: sizes 0 to 520 and some to 100,003 (both sides of 2 KB, where memcpy and memset take the string
   instructions; above 1 MB they take the loop of the sizes below 2 KB again), misalignments of source and destination, overlapping moves both ways at distances 1 to beyond the size,
   strings and blocks that end at an unmapped page, memcmp's result the difference of the first bytes that differ */
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char A[1 << 17], B[1 << 17], R[1 << 17];
static void fill(unsigned char *p, size_t n, unsigned s) { for (size_t i = 0; i < n; i++) p[i] = (unsigned char)(i * 131 + s * 7 + (i >> 8)); }
static void refmove(unsigned char *d, const unsigned char *s, size_t n) { unsigned char t[140000]; for (size_t i = 0; i < n; i++) t[i] = s[i]; for (size_t i = 0; i < n; i++) d[i] = t[i]; }
static int moves(void)
{
    static const size_t big[] = {1000, 4095, 4096, 4097, 8191, 20000, 65536, 100003};
    int bad = 0;
    for (int pass = 0; pass < 2; pass++)
        for (size_t ni = 0; ni < 521 + 8; ni++) {
            size_t n = ni < 521 ? ni : big[ni - 521];
            for (int so = 0; so < 18; so += pass ? 5 : 1)
                for (int dof = 0; dof < 18; dof += pass ? 5 : 1) {
                    fill(A, n + 64, (unsigned)(n + so)), fill(B, n + 64, 99), memcpy(R, B, n + 64);
                    for (size_t i = 0; i < n; i++) R[dof + i] = A[so + i];
                    if (memcpy(B + dof, A + so, n) != B + dof || memcmp(B, R, n + 64)) { if (bad++ < 5) printf("cpy n %zu so %d do %d\n", n, so, dof); }
                    fill(B, n + 64, 5), memcpy(R, B, n + 64);
                    for (size_t i = 0; i < n; i++) R[dof + i] = (unsigned char)(n + so);
                    if (memset(B + dof, (int)(n + so) | 0x100, n) != B + dof || memcmp(B, R, n + 64)) { if (bad++ < 5) printf("set n %zu do %d\n", n, dof); }
                    /* overlapping move within one buffer: src at so, dst at dof (either side) */
                    fill(B, n + 64, 7), memcpy(R, B, n + 64);
                    { unsigned char t[1 << 17]; memcpy(t, B + so, n); memcpy(R + dof, t, n); }
                    if (memmove(B + dof, B + so, n) != B + dof || memcmp(B, R, n + 64)) { if (bad++ < 5) printf("move n %zu so %d do %d\n", n, so, dof); }
                }
        }
    /* moves at large distances and sizes */
    for (size_t n = 60; n < 70000; n = n * 3 + 1)
        for (size_t d = 1; d < n + 70; d = d * 2 + 1) {
            fill(B, 2 * n + 200, 3), memcpy(R, B, 2 * n + 200);
            refmove(R + 50 + d, R + 50, n);
            memmove(B + 50 + d, B + 50, n);
            if (memcmp(B, R, 2 * n + 200)) { if (bad++ < 10) printf("move up n %zu d %zu\n", n, d); }
            fill(B, 2 * n + 200, 4), memcpy(R, B, 2 * n + 200);
            refmove(R + 50, R + 50 + d, n);
            memmove(B + 50, B + 50 + d, n);
            if (memcmp(B, R, 2 * n + 200)) { if (bad++ < 10) printf("move down n %zu d %zu\n", n, d); }
        }
    return bad;
}

static size_t rl_(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int rc(const unsigned char *a, const unsigned char *b, size_t n) { for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return a[i] - b[i]; return 0; }
static const void *rch(const unsigned char *s, int c, size_t n) { for (size_t i = 0; i < n; i++) if (s[i] == (unsigned char)c) return s + i; return 0; }
static int scans(void)
{
    int bad = 0;
    unsigned char *pg = mmap(0, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(pg + 2 * 4096, 4096, PROT_NONE);
    unsigned char *end = pg + 2 * 4096;
    for (size_t len = 0; len < 600; len++)
        for (int al = 0; al < 16; al++) {
            /* string of len bytes ending at the page end (terminator the last byte), start shifted by al */
            char *s = (char *)end - 1 - len - al;
            memset(pg, 'a', 2 * 4096);
            s[len] = 0;
            if (strlen(s) != rl_(s)) { if (bad++ < 5) printf("strlen len %zu al %d\n", len, al); }
            /* memchr up to the page end, the byte present or not */
            unsigned char *m = end - len;
            for (size_t i = 0; i < len; i++) m[i] = (unsigned char)(i * 7 + 1);
            int c = len ? m[len / 2] : 5;
            if (memchr(m, c, len) != rch(m, c, len) || memchr(m, 0x1ff, len) != rch(m, 0xff, len)) { if (bad++ < 5) printf("memchr len %zu\n", len); }
            if (len > 3 && memchr(m + 1, c, len - 3) != rch(m + 1, c, len - 3)) { if (bad++ < 5) printf("memchr2 len %zu\n", len); }
            /* memcmp: two copies at the page ends, one byte changed at each place */
            unsigned char *a = end - len, *b = pg + 4096 - len - al;
            for (size_t i = 0; i < len; i++) a[i] = b[i] = (unsigned char)(i * 13 + al);
            if ((memcmp(a, b, len) != 0) != (rc(a, b, len) != 0)) { if (bad++ < 5) printf("memcmp eq len %zu\n", len); }
            for (size_t p = 0; p < len; p += len / 7 + 1) {
                unsigned char o = b[p];
                b[p] = (unsigned char)(o + 1 + al * 16);
                int x = memcmp(a, b, len), r = rc(a, b, len);
                if ((x > 0) != (r > 0) || (x < 0) != (r < 0) || x != r) { if (bad++ < 5) printf("memcmp len %zu p %zu: %d %d\n", len, p, x, r); }
                b[p] = o;
            }
        }
    return bad;
}

int main(void)
{
    int a = moves(), b = scans();
    printf("moves %d scans %d\n", a, b);
    return 0;
}
