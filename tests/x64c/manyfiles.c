/* Streams are as many as the descriptors allow: the C library had a table of FOPEN_MAX (64) streams and the 62nd
   fopen failed. 4096 files open at once (the descriptor limit raised to its hard limit first, and fewer where
   that is lower), each written, all flushed by fflush(NULL), read back through other streams, closed; then as
   many again, so that the closed ones were given back; freopen and popen-free paths of the same stream. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
int main(void)
{
    static FILE *f[4096];
    struct rlimit rl;
    int n = 4096, i, round, ok = 1;
    char path[64], line[64];
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < (rlim_t)n + 16) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
        getrlimit(RLIMIT_NOFILE, &rl);
        if (rl.rlim_cur < (rlim_t)n + 16)
            n = (int)rl.rlim_cur - 16;
    }
    for (round = 0; round < 2; round++) {
        for (i = 0; i < n; i++) {
            sprintf(path, "mf%d.tmp", i);
            if (!(f[i] = fopen(path, "w"))) {
                printf("fopen %d failed\n", i);
                return 1;
            }
            fprintf(f[i], "file %d round %d\n", i, round);
        }
        fflush(NULL);
        for (i = 0; i < n && ok; i++) {
            FILE *r;
            sprintf(path, "mf%d.tmp", i);
            r = fopen(path, "r");
            ok = r && fgets(line, sizeof line, r) && atoi(line + 5) == i && strstr(line, round ? "round 1" : "round 0");
            if (r)
                fclose(r);
        }
        for (i = 0; i < n; i++)
            fclose(f[i]);
    }
    /* (freopen keeps the stream) */
    f[0] = fopen("mf0.tmp", "w");
    ok = ok && f[0] && freopen("mf1.tmp", "w", f[0]) == f[0] && fputs("again\n", f[0]) >= 0 && fclose(f[0]) == 0;
    for (i = 0; i < n; i++) {
        sprintf(path, "mf%d.tmp", i);
        remove(path);
    }
    printf("%s, %s\n", ok ? "all read back" : "wrong", n >= 4096 ? "4096 at once" : "fewer: the descriptor limit");
    return 0;
}
