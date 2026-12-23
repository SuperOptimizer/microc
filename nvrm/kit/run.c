/* run.c - "cardrun": the checks of a real card, one after the other, each with a limit to its time, and all that they say. A step that
   the others need and that fails ends it. The same program runs on Linux (cardtest.sh calls it) and on micros, as the first program:
   without arguments, on what lies beside it.
     cardrun [DIR [CARD]]     DIR: nvgsp, nvrmtool, vadd.cubin, fw/, and cuda/ with a file `list`; CARD: as nvgsp's
   CARDRUN_SKIP=server,cuda leaves something out; CARDRUN_ONLY=a,b: of the CUDA programs only those. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char dir[256], tmp[64];
static const char *card = "#0";
static char sum[32768];
static int good, bad;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void nap(double s) { struct timespec t = {(time_t)s, (long)((s - (double)(time_t)s) * 1e9)}; nanosleep(&t, 0); }
static void flat(void) { fflush(stdout), nap(0.05), sync(); } /* if the machine stops now, the log should say where */
static int in_list(const char *var, const char *name)
{
    const char *e = getenv(var);
    size_t n = strlen(name);
    for (; e && *e; e += strcspn(e, ","), e += *e == ',') if (strcspn(e, ",") == n && !strncmp(e, name, n)) return 1;
    return 0;
}

/* a program under way */
struct job { int pid, out, err; double t0, end; const char *name; char *text, *wrong; size_t n, nwrong; int status, late, bol[2]; };
static char *path(const char *name) /* four at a time */
{
    static char p[4][384];
    static int i;
    i = (i + 1) % 4;
    snprintf(p[i], sizeof p[i], "%s/%s", dir, name);
    return p[i];
}
static struct job start(const char *name, double limit, char *const argv[])
{
    struct job j = {.name = name, .t0 = now(), .bol = {1, 1}};
    int o[2], e[2];
    j.end = j.t0 + limit;
    printf("   $");
    for (int i = 0; argv[i]; i++) printf(" %s", argv[i] + (strncmp(argv[i], dir, strlen(dir)) ? 0 : strlen(dir) + 1));
    printf("\n"), flat();
    if (pipe(o) || pipe(e) || (j.pid = fork()) < 0) return perror("cardrun"), exit(2), j;
    if (!j.pid) {
        int z = open("/dev/null", O_RDONLY);
        if (z >= 0) dup2(z, 0), close(z);
        dup2(o[1], 1), dup2(e[1], 2), close(o[0]), close(o[1]), close(e[0]), close(e[1]);
        execv(argv[0], argv);
        fprintf(stderr, "%s: %s\n", argv[0], strerror(errno)), _exit(127);
    }
    close(o[1]), close(e[1]), j.out = o[0], j.err = e[0];
    fcntl(j.out, F_SETFD, FD_CLOEXEC), fcntl(j.err, F_SETFD, FD_CLOEXEC);
    j.text = calloc(1, 1), j.wrong = calloc(1, 1);
    return j;
}
static int take(struct job *j, int which, int quiet) /* what it says now; 0: no more will come */
{
    int *f = which ? &j->err : &j->out;
    char b[4096];
    ssize_t n = read(*f, b, sizeof b);
    if (n < 0 && errno == EINTR) return 1;
    if (n <= 0) return close(*f), *f = -1, 0;
    for (ssize_t i = 0; i < n && !quiet; i++) {
        if (j->bol[which]) printf("   %s ", which ? "!" : "|"), j->bol[which] = 0;
        putchar(b[i]);
        if (b[i] == '\n') j->bol[which] = 1;
    }
    char **to = which ? &j->wrong : &j->text, *t;
    size_t *have = which ? &j->nwrong : &j->n;
    if (*have < 4 << 20 && (t = realloc(*to, *have + (size_t)n + 1))) memcpy(t + *have, b, (size_t)n), *to = t, t[*have += (size_t)n] = 0;
    return 1;
}
/* until it has said `what`, or without that, until it ends. 0; or -1: it did not */
static int until(struct job *j, const char *what, int quiet)
{
    while (j->out >= 0 || j->err >= 0) {
        if (what && strstr(j->text, what)) return 0;
        struct pollfd p[2] = {{j->out, POLLIN, 0}, {j->err, POLLIN, 0}};
        double left = j->end - now();
        int k = left > 0 ? poll(p, 2, (int)(left * 1000) + 1) : 0;
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { j->late = 1; break; }
        for (int i = 0; i < 2; i++) if (p[i].revents) take(j, i, quiet);
    }
    if (what) return strstr(j->text, what) ? 0 : -1;
    return 0;
}
static int finish(struct job *j, int quiet) /* its status, as a shell would say it; 124: it took too long */
{
    int s = 0;
    until(j, 0, quiet);
    if (j->late) kill(j->pid, SIGTERM);
    for (double t = now() + (j->late ? 10 : 30); waitpid(j->pid, &s, WNOHANG) == 0; nap(0.01))
        if (now() > t) {
            kill(j->pid, SIGKILL);
            for (t = now() + 20; waitpid(j->pid, &s, WNOHANG) == 0; nap(0.01)) if (now() > t) {
                printf("%s cannot be killed: the machine should be started again\n", j->name), flat();
                exit(3);
            }
            break;
        }
    if (j->out >= 0) close(j->out);
    if (j->err >= 0) close(j->err);
    if (!j->bol[0] || !j->bol[1]) printf("\n");
    return j->status = j->late ? 124 : WIFSIGNALED(s) ? 128 + WTERMSIG(s) : WEXITSTATUS(s);
}
static void done(struct job *j) { free(j->text), free(j->wrong); }
static int verdict(const char *name, int ok, double t0, const char *f, ...)
{
    char why[256] = "", line[400];
    va_list a;
    if (!ok) va_start(a, f), vsnprintf(why, sizeof why, f, a), va_end(a);
    snprintf(line, sizeof line, "%-6s %-14s %7.1f s  %s", ok ? "ok" : "FAILED", name, now() - t0, why);
    printf("%s\n\n", line), flat();
    if (strlen(sum) + strlen(line) + 2 < sizeof sum) strcat(sum, line), strcat(sum, "\n");
    ok ? good++ : bad++;
    return ok;
}
static const char *how(int status) { return status == 124 ? "it took too long" : status > 128 ? "it was killed by a signal" : "it failed"; }
static int simple(const char *name, double limit, char *const argv[])
{
    printf("== %s\n", name);
    struct job j = start(name, limit, argv);
    int s = finish(&j, 0);
    done(&j);
    return verdict(name, !s, j.t0, "%s (status %d)", how(s), s);
}
#define RUN(name, limit, ...) simple(name, limit, (char *[]){__VA_ARGS__, 0})

static int killed(void) /* a program that dies in the middle of its work: the next one must get the card */
{
    double t0 = now();
    printf("== killed\n");
    struct job j = start("killed", 120, (char *[]){path("nvrmtool"), "run", path("vadd.cubin"), "100000000", 0});
    int e = until(&j, "vadd,", 0);
    if (!e) nap(0.3), kill(j.pid, SIGKILL);
    int s = finish(&j, 0);
    done(&j);
    if (e) return verdict("killed", 0, t0, "it did not come to its work (status %d)", s);
    if (s != 128 + SIGKILL) return verdict("killed", 0, t0, "it ended before it was killed: status %d", s);
    printf("   (killed)\n");
    j = start("after", 120, (char *[]){path("nvgsp"), (char *)card, path("fw"), 0}), s = finish(&j, 0), done(&j);
    return verdict("killed", !s, t0, "the next program: %s (status %d)", how(s), s);
}

static struct job srv;
static int serving(void)
{
    srv = start("server", 3600, (char *[]){path("nvgsp"), "serve", (char *)card, path("fw"), 0});
    double end = srv.end;
    srv.end = now() + 120;
    int e = until(&srv, "is there for all", 0);
    srv.end = end;
    return e;
}
static int served(void) /* its status */
{
    kill(srv.pid, SIGTERM), srv.end = now() + 60;
    int s = finish(&srv, 0);
    done(&srv);
    return s;
}
static void hear(void) /* what the server said meanwhile */
{
    for (;;) {
        struct pollfd p[2] = {{srv.out, POLLIN, 0}, {srv.err, POLLIN, 0}};
        if (poll(p, 2, 0) <= 0) return;
        for (int i = 0; i < 2; i++) if (p[i].revents) take(&srv, i, 0);
        if (srv.out < 0 && srv.err < 0) return;
    }
}
static int several(void) /* three at once, of which one is killed */
{
    enum { N = 3 };
    double t0 = now();
    struct job j[N];
    int s[N], e = -1;
    printf("== several\n");
    if (serving()) return s[0] = served(), verdict("several", 0, t0, "the server does not start (status %d)", s[0]), 0;
    for (int i = 0; i < N; i++) j[i] = start("several", 120, (char *[]){path("nvrmtool"), "run", path("vadd.cubin"), i ? "2000" : "100000000", 0});
    e = until(&j[0], "vadd,", 0);
    if (!e) nap(0.3);
    kill(j[0].pid, SIGKILL);
    for (int i = 0; i < N; i++) s[i] = finish(&j[i], 0), done(&j[i]);
    hear();
    if (e || s[1] || s[2]) return served(), verdict("several", 0, t0, "%s; the others' status is %d and %d", e ? "the first did not come to its work" : "the first was killed", s[1], s[2]), 0;
    return verdict("several", 1, t0, "");
}
static char *slurp(const char *name, size_t *n)
{
    int f = open(name, O_RDONLY);
    struct stat st;
    if (f < 0) return 0;
    char *t = fstat(f, &st) ? 0 : malloc((size_t)st.st_size + 1);
    ssize_t k = 0, r;
    while (t && k < st.st_size && (r = read(f, t + k, (size_t)(st.st_size - k))) > 0) k += r;
    close(f);
    if (t) t[*n = (size_t)k] = 0;
    return t;
}
/* cuda/list: a line for each program: its name, and `exp` (it must say what NAME.exp has) or `ok` (its last line is that) */
static int cuda(int alone)
{
    char name[64], kind[8], p[128];
    int tried = 0, failed = 0, row = 0;
    double t0 = now();
    FILE *l = fopen(path("cuda/list"), "r");
    if (!l) return printf("== cuda: there is no cuda/list\n\n"), 0;
    printf("== cuda: each program by %s\n", alone ? "itself" : "way of the server");
    while (fscanf(l, "%63s %7s", name, kind) == 2) {
        size_t n = 0;
        int same;
        if (getenv("CARDRUN_ONLY") && !in_list("CARDRUN_ONLY", name)) continue;
        snprintf(p, sizeof p, "cuda/%s", name);
        struct job j = start(name, 180, (char *[]){path(p), 0});
        int s = finish(&j, 1);
        if (!strcmp(kind, "exp")) {
            snprintf(p, sizeof p, "cuda/%s.exp", name);
            char *want = slurp(path(p), &n);
            same = want && j.n == n && !memcmp(j.text, want, n);
            if (!same && want) { /* the first line that is another */
                size_t a = 0, i;
                for (i = 0; i < n && i < j.n && want[i] == j.text[i]; i++) if (want[i] == '\n') a = i + 1;
                printf("   it says: %.*s\n   not:     %.*s\n", (int)strcspn(j.text + (a < j.n ? a : j.n), "\n"), j.text + (a < j.n ? a : j.n), (int)strcspn(want + a, "\n"), want + a);
            }
            free(want);
        } else same = j.n >= 3 && !memcmp(j.text + j.n - 3, "ok\n", 3) && (j.n == 3 || j.text[j.n - 4] == '\n') && !strstr(j.text, "SKIP");
        tried++;
        if (!s && same) row = 0;
        else {
            if (strcmp(kind, "exp")) printf("%s", j.text);
            if (j.nwrong) printf("   !: %.4000s\n", j.nwrong > 4000 ? j.wrong + j.nwrong - 4000 : j.wrong);
            verdict(name, 0, j.t0, "%s (status %d)", s ? how(s) : "it says something else", s), failed++, row++;
        }
        done(&j);
        if (!alone) hear();
        if (row == 8) { printf("eight in a row: that is enough\n"); break; }
    }
    fclose(l);
    snprintf(p, sizeof p, "cuda (%d)", tried);
    return verdict(p, !failed && tried, t0, "%d of them", failed);
}

int main(int argc, char **argv)
{
    char *s;
    setvbuf(stdout, 0, _IOLBF, 0), signal(SIGPIPE, SIG_IGN);
    snprintf(dir, sizeof dir, "%s", argc > 1 ? argv[1] : argv[0]);
    if (argc < 2) (s = strrchr(dir, '/')) ? (void)(*s = 0) : (void)strcpy(dir, ".");
    if (dir[0] != '/') { /* (some programs go elsewhere) */
        char at[128], t[sizeof dir];
        strcpy(t, dir);
        if (getcwd(at, sizeof at)) snprintf(dir, sizeof dir, "%.120s/%.130s", at, t);
    }
    if (argc > 2) card = argv[2];
    strcpy(tmp, "/tmp/cardrunXXXXXX");
    if (!mkdtemp(tmp)) return perror("cardrun: /tmp"), 2;
    if (!getenv("NVRM_GSP_LOG")) setenv("NVRM_GSP_LOG", tmp, 1);
    setenv("NVRM_FW", path("fw"), 1), setenv("NVRM_GSP", "1", 1), setenv("NVRM_SERVE", tmp, 1), setenv("NVRM_VERBOSE", "1", 0);
    setenv("MCUDA_BACKEND", "gpu", 1), setenv("MCUDA_DRIVER", "nvrm", 1), setenv("MCUDA_SASS", "own", 1), setenv("MCUDA_CACHE", tmp, 1);
    int go = 1, server = 0;
    /* CUDA programs and nvrmtool take the first card that VFIO has: cardtest.sh sees to it that it is this one */
    if (RUN("look", 60, path("nvgsp"), "look", (char *)card) && (go = RUN("start", 180, path("nvgsp"), (char *)card, path("fw")))) {
        RUN("again", 180, path("nvgsp"), (char *)card, path("fw")); /* after an orderly end */
        go = RUN("nvrm", 120, path("nvrmtool"), "info") & RUN("launches", 180, path("nvrmtool"), "run", path("vadd.cubin"), "20000");
        killed();
        if (go && !in_list("CARDRUN_SKIP", "server")) server = several();
        int alone = !access(path("fake"), F_OK); /* the made-up card runs such programs only in their own process */
        if (alone) setenv("GSPCARD_VRAM", "2048", 1);
        if (server && !alone && !in_list("CARDRUN_SKIP", "cuda")) cuda(0);
        if (server) {
            double t0 = now();
            int st = served();
            verdict("server's end", !st, t0, "status %d", st);
        }
        if (go && (!server || alone) && !in_list("CARDRUN_SKIP", "cuda")) setenv("NVRM_SERVE", "0", 1), cuda(1);
    } else printf("The rest needs what failed, and is left out.\n\n");
    printf("==== summary ====\n%scardrun: %d ok, %d failed\n", sum, good, bad), flat();
    return !!bad;
}
