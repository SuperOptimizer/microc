/* Large blocks freed and taken again are reused, not mapped afresh: 32 blocks of 1 and 2 MB held at once (more than
   a handful: threads working side by side each hold a few), all freed, all taken again. After the first round the
   rounds take next to no page faults (minor faults from /proc/self/stat; with 8 mappings kept, each round faulted
   in about 3/4 of its 48 MB again: 465,000 faults in 50 rounds for 12,300 now). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NB = 32, R = 20 };

static long minflt(void)
{
    char buf[1024], *p;
    long v = -1;
    int field = 1;
    FILE *f = fopen("/proc/self/stat", "r");
    size_t n;
    if (!f)
        return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    p = strrchr(buf, ')'); /* (the name may hold spaces) */
    if (!p)
        return -1;
    for (field = 2; *p && field < 10; p++)
        if (*p == ' ')
            field++;
    sscanf(p, "%ld", &v);
    return v;
}

int main(void)
{
    static char *b[NB];
    unsigned s = 0;
    long f0 = 0, pages = 0;
    for (int r = 0; r < R; r++) {
        if (r == 1)
            f0 = minflt();
        for (int k = 0; k < NB; k++) {
            size_t n = (size_t)(1 + k % 2) << 20;
            b[k] = malloc(n);
            memset(b[k], r + k, n);
            if (!r)
                pages += (long)(n / 4096);
        }
        for (int k = 0; k < NB; k++)
            s += (unsigned char)b[k][r * 4099], free(b[k]);
    }
    long df = minflt() - f0;
    /* (rounds 1 to R-1 touch (R - 1) * pages pages: allow a tenth of one round) */
    printf("%s %u\n", f0 >= 0 && df >= 0 && df < pages / 10 ? "kept" : "mapped again", s % 7);
    if (!(df < pages / 10))
        printf("faults %ld for %ld pages a round\n", df, pages);
    return 0;
}
