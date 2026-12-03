/* Streams are allocated, not taken from a table of FOPEN_MAX (64): thousands open at once through fopen, fdopen,
   tmpfile, fmemopen and open_memstream (each of the last two had a table of 16 too), freopen of a stream in the
   middle of them and of stdout, popen and pclose among them, a stream freed by fclose and its place reused, and
   at the exit, streams never closed are flushed (a child that exits with data in its buffers). More than 32
   functions given to atexit run, last first. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>

#define N 4096

static char dir[64];
static FILE *fs[N];
static char *mbuf[N];
static size_t msize[N];
static int order[40], norder;

#define AT(k) static void at##k(void) { order[norder++] = k; if (k == 0) { int i, ok = norder == 40; \
    for (i = 0; i < 40; i++) ok &= order[i] == 39 - i; printf("atexit %s\n", ok ? "ok" : "WRONG"); fflush(stdout); } }
AT(0) AT(1) AT(2) AT(3) AT(4) AT(5) AT(6) AT(7) AT(8) AT(9) AT(10) AT(11) AT(12) AT(13) AT(14) AT(15) AT(16)
AT(17) AT(18) AT(19) AT(20) AT(21) AT(22) AT(23) AT(24) AT(25) AT(26) AT(27) AT(28) AT(29) AT(30) AT(31) AT(32)
AT(33) AT(34) AT(35) AT(36) AT(37) AT(38) AT(39)
static void (*ats[40])(void) = { at0, at1, at2, at3, at4, at5, at6, at7, at8, at9, at10, at11, at12, at13, at14,
    at15, at16, at17, at18, at19, at20, at21, at22, at23, at24, at25, at26, at27, at28, at29, at30, at31, at32,
    at33, at34, at35, at36, at37, at38, at39 };

static void path(char *s, int i) { sprintf(s, "%s/w%04d", dir, i); }

int main(void)
{
    struct rlimit rl;
    char p[128], line[64];
    int i, bad = 0, n = N;
    getrlimit(RLIMIT_NOFILE, &rl);
    if (rl.rlim_cur < N + 64) {
        rl.rlim_cur = rl.rlim_max < N + 64 ? rl.rlim_max : N + 64;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
    getrlimit(RLIMIT_NOFILE, &rl);
    if (rl.rlim_cur < N + 64)
        n = (int)rl.rlim_cur - 64; /* (the descriptors bound it; at least 960 on any Linux) */
    strcpy(dir, "/tmp/fopenmanyXXXXXX");
    if (!mkdtemp(dir))
        return 1;

    /* all open at once: fopen, fdopen, tmpfile, fmemopen with a buffer, open_memstream */
    for (i = 0; i < n; i++) {
        switch (i % 5) {
        case 0: case 1:
            path(p, i);
            fs[i] = fopen(p, "w+");
            break;
        case 2:
            path(p, i);
            fs[i] = fdopen(open(p, O_RDWR | O_CREAT | O_TRUNC, 0644), "w+");
            break;
        case 3:
            fs[i] = (i / 5) % 2 ? tmpfile() : open_memstream(&mbuf[i], &msize[i]);
            break;
        case 4:
            mbuf[i] = calloc(1, 32);
            fs[i] = fmemopen(mbuf[i], 32, "w");
            break;
        }
        if (!fs[i]) {
            printf("open %d failed\n", i);
            return 1;
        }
    }
    for (i = 0; i < n; i++)
        fprintf(fs[i], "stream %d\n", i);

    /* popen while they are open */
    {
        FILE *pp = popen("echo piped", "r");
        if (!pp || !fgets(line, sizeof line, pp) || strcmp(line, "piped\n"))
            bad++;
        if (!pp || pclose(pp) != 0)
            bad++;
        pp = popen("cat > /dev/null", "w");
        if (!pp || fputs("x\n", pp) < 0 || pclose(pp) != 0)
            bad++;
    }

    /* freopen of one in the middle: the same FILE, another file */
    path(p, 100000);
    if (freopen(p, "w+", fs[7]) != fs[7])
        bad++;
    fprintf(fs[7], "stream %d\n", 7);
    /* freopen with no path: the same file in another mode */
    fflush(fs[0]);
    if (freopen(0, "r", fs[0]) != fs[0])
        bad++;
    if (!fgets(line, sizeof line, fs[0]) || strcmp(line, "stream 0\n"))
        bad++;
    fclose(fs[0]);
    path(p, 0);
    fs[0] = fopen(p, "a+");

    /* read them all back */
    for (i = 0; i < n; i++) {
        char want[32];
        sprintf(want, "stream %d\n", i);
        if (i % 5 == 4 || (i % 5 == 3 && (i / 5) % 2 == 0)) {
            fflush(fs[i]);
            if (strcmp(mbuf[i], want))
                bad++;
            continue;
        }
        rewind(fs[i]);
        if (!fgets(line, sizeof line, fs[i]) || strcmp(line, want))
            bad++;
    }

    /* close every other one, open as many again: the freed ones are reused */
    for (i = 0; i < n; i += 2) {
        if (fclose(fs[i]))
            bad++;
        if (i % 5 == 4 || (i % 5 == 3 && (i / 5) % 2 == 0))
            free(mbuf[i]);
        mbuf[i] = 0;
    }
    for (i = 0; i < n; i += 2) {
        path(p, i);
        if (!(fs[i] = fopen(p, "a+")))
            bad++;
        else if (i % 5 < 3 && i != 0 && (!fgets(line, sizeof line, fs[i]) || atoi(line + 7) != i))
            bad++;
    }
    for (i = 0; i < n; i++) {
        if (i % 5 == 3 && (i / 5) % 2 == 0 && i % 2) {
            fclose(fs[i]);
            if (!mbuf[i] || atoi(mbuf[i] + 7) != i)
                bad++;
            free(mbuf[i]);
            continue;
        }
        fclose(fs[i]);
        if (i % 5 == 4 && i % 2)
            free(mbuf[i]);
    }
    printf("%s streams: %s\n", n >= N ? "4096" : "fewer", bad ? "WRONG" : "ok");

    /* at the exit, what streams never closed hold is written, stdout freopened in the child included */
    fflush(stdout);
    if (fork() == 0) {
        FILE *a[100];
        for (i = 0; i < 100; i++) {
            path(p, 200000 + i);
            a[i] = fopen(p, "w");
            fprintf(a[i], "kept %d", i);
        }
        path(p, 300000);
        freopen(p, "w", stdout);
        printf("to stdout");
        exit(0);
    } else {
        int st, k = 0;
        wait(&st);
        for (i = 0; i < 100; i++) {
            FILE *f;
            path(p, 200000 + i);
            f = fopen(p, "r");
            if (f && fgets(line, sizeof line, f) && atoi(line + 5) == i)
                k++;
            if (f)
                fclose(f);
        }
        path(p, 300000);
        {
            FILE *f = fopen(p, "r");
            if (f && fgets(line, sizeof line, f) && !strcmp(line, "to stdout"))
                k++;
            if (f)
                fclose(f);
        }
        printf("flushed at exit: %d of 101\n", k);
    }

    /* clean up */
    for (i = 0; i < n; i++) {
        path(p, i);
        unlink(p);
    }
    path(p, 100000); unlink(p);
    path(p, 300000); unlink(p);
    for (i = 0; i < 100; i++) {
        path(p, 200000 + i);
        unlink(p);
    }
    rmdir(dir);

    for (i = 0; i < 40; i++)
        if (atexit(ats[i]))
            printf("atexit %d refused\n", i);
    return 0;
}
