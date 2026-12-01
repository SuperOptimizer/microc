/* search loops over 64-bit elements (longs, pointers): while (i < n && a[i] != x) i++. The vector form compares 64-bit lanes;
   x86-64's selection read its byte-lane opcode table one past its end for them (pcmpgtb or paddb, by how mcc itself was built),
   which missed equal elements. Keys that differ from an element in the high or only in the low dword, the key 0, every start
   alignment, length and place; against a loop the vectoriser leaves alone (it stores). */
#include <stdio.h>

#define M 200
static long la[M + 8];
static void *pa[M + 8];
static char obj[M + 8];
static volatile int sink;

static int lfind(const long *a, int n, long x) { int i = 0; while (i < n && a[i] != x) i++; return i; }
static int lfind2(const long *a, int n, long x) { int i; for (i = 0; i < n; i++) if (a[i] == x) break; return i; }
static int pfind(void *const *a, int n, const void *x) { int i = 0; while (i < n && a[i] != x) i++; return i; }
static int lref(const long *a, int n, long x) { int i; for (i = 0; i < n; i++) { sink = i; if (a[i] == x) break; } return i; }
static int pref(void *const *a, int n, const void *x) { int i; for (i = 0; i < n; i++) { sink = i; if (a[i] == x) break; } return i; }

int main(void)
{
    int n, s, k, i, bad = 0, runs = 0;
    for (i = 0; i < M + 8; i++) {
        la[i] = (long)((unsigned long)(i + 1) * 0x9e3779b97f4a7c15UL);
        pa[i] = obj + i;
    }
    for (n = 0; n <= 70; n += n < 40 ? 1 : 7)
        for (s = 0; s < 4; s++)
            for (k = -1; k < n; k += k < 20 ? 1 : 5) {
                long *a = la + s, x, keep = 0;
                void **p = pa + s, *px = obj + M + 4;
                if (k >= 0) {
                    keep = a[k];
                    x = keep;
                } else {
                    x = a[0] ^ 1L << 40; /* only the high dword differs from a[0] (no element is x) */
                }
                {
                    long keys[4];
                    int j;
                    keys[0] = x;
                    keys[1] = k >= 0 ? x ^ 1L << 33 : x;   /* high dword differs */
                    keys[2] = k >= 0 ? x ^ 1L : x;         /* low dword differs */
                    keys[3] = 0;
                    if (k >= 0)
                        a[k] = k % 3 == 0 ? 0 : a[k];       /* some places hold 0 */
                    for (j = 0; j < 4; j++) {
                        long y = j == 0 && k >= 0 ? a[k] : keys[j];
                        int r1 = lfind(a, n, y), r2 = lfind2(a, n, y), r0 = lref(a, n, y);
                        runs++;
                        if (r1 != r0 || r2 != r0) {
                            if (bad++ < 5)
                                printf("long n %d s %d k %d key %d: %d %d, want %d\n", n, s, k, j, r1, r2, r0);
                        }
                    }
                    if (k >= 0)
                        a[k] = keep;
                }
                if (k >= 0)
                    px = p[k];
                {
                    int r1 = pfind(p, n, px), r0 = pref(p, n, px);
                    runs++;
                    if (r1 != r0 && bad++ < 5)
                        printf("ptr n %d s %d k %d: %d, want %d\n", n, s, k, r1, r0);
                }
            }
    printf("%d runs, %d wrong\n", runs, bad);
    return bad != 0;
}
