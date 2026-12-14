/* Process and file-system tools for the pod scripts that run in the hostfs image (rootfs/mkhostfs.sh): timeout, flock, nice, du, df,
   ps, pgrep, md5sum. The forms the ufsm pod scripts use, as coreutils / util-linux / procps write them:
     timeout [-k DUR] [-s SIG] [--foreground] DUR CMD...   exit 124 on time out (128 + 9 when -k had to kill), else CMD's status
     flock [-s|-x|-e] [-n] [-w SECS] [-E CODE] [-o] FILE|DIR CMD... | FILE -c CMD | FD     (-u FD: unlock)
     nice [-n N] [CMD...]                                    no CMD: prints the niceness
     du [-s] [-a] [-b] [-k] [-m] [-h] [-c] [--apparent-size] PATH...
     df [-h] [-k] [-B SIZE] [-P] [--output=FIELD,...] [PATH...]   fields: source size used avail pcent target
     ps [-e|-A] [-p PID,...] [-o FIELD,...]   fields: pid ppid pgid sid etime etimes time args cmd command comm stat rss vsz nice
     pgrep [-x] [-f] [-l] [-a] [-n] [-o] [-P PPID] [-d DELIM] PATTERN   (ERE; never matches itself)
     md5sum [FILE...]
   ps / pgrep read /proc, df reads /proc/self/mounts: Linux. On another host (the --hosted mbox of macOS) those say so and exit 2,
   and flock / nice / df need calls the macOS host library does not have. */
#include "box.h"
#ifdef __linux__
#include <poll.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <termios.h>
#endif

static void nap(double s)
{
    struct timeval tv;
    if (s <= 0)
        return;
    tv.tv_sec = (long)s;
    tv.tv_usec = (long)((s - (double)tv.tv_sec) * 1e6);
    select(0, 0, 0, 0, &tv);
}

static double now_s(void)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    return (double)tv.tv_sec + tv.tv_usec * 1e-6;
}

/* 10, 1.5, 2m, 1h, 1d */
static double duration(const char *s)
{
    char *e;
    double v = strtod(s, &e);
    if (e == s || v < 0)
        die("invalid time interval '%s'", s);
    if (*e == 's')
        e++;
    else if (*e == 'm')
        v *= 60, e++;
    else if (*e == 'h')
        v *= 3600, e++;
    else if (*e == 'd')
        v *= 86400, e++;
    if (*e)
        die("invalid time interval '%s'", s);
    return v;
}

static const struct {
    const char *name;
    int sig;
} sigs[] = {{"HUP", SIGHUP}, {"INT", SIGINT}, {"QUIT", SIGQUIT}, {"KILL", SIGKILL}, {"TERM", SIGTERM}, {"USR1", SIGUSR1},
            {"USR2", SIGUSR2}, {"ALRM", SIGALRM}, {"CONT", SIGCONT}, {"STOP", SIGSTOP}, {0, 0}};

static int signum(const char *s)
{
    int i;
    if (isdigit((unsigned char)*s))
        return atoi(s);
    if (!strncmp(s, "SIG", 3))
        s += 3;
    for (i = 0; sigs[i].name; i++)
        if (!strcmp(s, sigs[i].name))
            return sigs[i].sig;
    die("invalid signal '%s'", s);
    return 0;
}

static volatile int got_sig;
static void on_sig(int s) { got_sig = s; }

int timeout_main(int argc, char **argv)
{
    int i = 1, sig = SIGTERM, pid, st = 0, killed = 0, timed = 0, r;
    double kafter = -1, t, end;
    struct sigaction sa;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--"))  {
            i++;
            break;
        }
        if (!strcmp(a, "--foreground") || !strcmp(a, "--preserve-status") || !strcmp(a, "-v") || !strcmp(a, "--verbose"))
            continue;
        if (!strcmp(a, "-k") || !strcmp(a, "--kill-after")) {
            if (++i >= argc)
                die("option requires an argument -- k");
            kafter = duration(argv[i]);
        } else if (!strncmp(a, "-k", 2))
            kafter = duration(a + 2);
        else if (!strncmp(a, "--kill-after=", 13))
            kafter = duration(a + 13);
        else if (!strcmp(a, "-s") || !strcmp(a, "--signal")) {
            if (++i >= argc)
                die("option requires an argument -- s");
            sig = signum(argv[i]);
        } else if (!strncmp(a, "--signal=", 9))
            sig = signum(a + 9);
        else
            die("invalid option '%s'", a);
    }
    if (i + 1 >= argc)
        die("usage: timeout [-k DUR] [-s SIG] DUR CMD...");
    t = duration(argv[i++]);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigaction(SIGTERM, &sa, 0);
    sigaction(SIGINT, &sa, 0);
    sigaction(SIGHUP, &sa, 0);
    fflush(stdout);
    pid = fork();
    if (pid < 0)
        die("fork: %s", strerror(errno));
    if (pid == 0) {
        sa.sa_handler = SIG_DFL;
        sigaction(SIGTERM, &sa, 0);
        sigaction(SIGINT, &sa, 0);
        sigaction(SIGHUP, &sa, 0);
        box_exec(argv + i, environ);
    }
    end = t > 0 ? now_s() + t : 1e300;
    for (;;) {
        r = waitpid(pid, &st, WNOHANG);
        if (r == pid)
            break;
        if (r < 0 && errno != EINTR)
            die("waitpid: %s", strerror(errno));
        if (got_sig) { /* passed on, as coreutils does */
            kill(pid, got_sig);
            got_sig = 0;
        }
        if (now_s() >= end) {
            if (!timed) {
                timed = 1;
                kill(pid, sig);
                end = kafter >= 0 ? now_s() + kafter : 1e300;
            } else if (!killed) {
                killed = 1;
                kill(pid, SIGKILL);
                end = 1e300;
            }
        }
        nap(0.01);
    }
    if (killed)
        return 128 + SIGKILL;
    if (timed)
        return 124;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

#ifdef __linux__
int flock_main(int argc, char **argv)
{
    int i = 1, op = LOCK_EX, nb = 0, unlock = 0, close_fd = 0, fd = -1, conflict = 1, st, pid;
    double wait = -1, end;
    char *file = 0, *cmd = 0, *e;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-s") || !strcmp(a, "--shared"))
            op = LOCK_SH;
        else if (!strcmp(a, "-x") || !strcmp(a, "-e") || !strcmp(a, "--exclusive"))
            op = LOCK_EX;
        else if (!strcmp(a, "-n") || !strcmp(a, "--nonblock"))
            nb = 1;
        else if (!strcmp(a, "-u") || !strcmp(a, "--unlock"))
            unlock = 1;
        else if (!strcmp(a, "-o") || !strcmp(a, "--close"))
            close_fd = 1;
        else if (!strcmp(a, "-w") || !strcmp(a, "--timeout")) {
            if (++i >= argc)
                die("option requires an argument -- w");
            wait = duration(argv[i]);
        } else if (!strcmp(a, "-E") || !strcmp(a, "--conflict-exit-code")) {
            if (++i >= argc)
                die("option requires an argument -- E");
            conflict = atoi(argv[i]);
        } else if (!strcmp(a, "-c") || !strcmp(a, "--command"))
            break;
        else if (!strcmp(a, "--"))
            break;
        else
            die("invalid option '%s'", a);
    }
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    if (i >= argc)
        die("usage: flock [-s|-x] [-n] [-w SECS] [-E CODE] FILE CMD... | FILE -c CMD | FD");
    /* FD form: a number and nothing after it */
    if (i + 1 == argc && (fd = (int)strtol(argv[i], &e, 10), *argv[i] && !*e))
        ;
    else {
        fd = -1;
        file = argv[i++];
        if (i < argc && !strcmp(argv[i], "-c")) {
            if (++i >= argc)
                die("-c needs a command");
            cmd = argv[i++];
        }
        if (!cmd && i >= argc)
            die("no command for %s", file);
        fd = open(file, O_RDONLY | O_CREAT | O_NOCTTY, 0666);
        if (fd < 0 && (errno == EISDIR || errno == EACCES))
            fd = open(file, O_RDONLY | O_NOCTTY);
        if (fd < 0)
            die("cannot open lock file %s: %s", file, strerror(errno));
    }
    if (unlock)
        op = LOCK_UN;
    end = wait > 0 ? now_s() + wait : 0;
    while (flock(fd, op | ((nb || wait >= 0) && !unlock ? LOCK_NB : 0)) < 0) {
        if (errno == EINTR)
            continue;
        if (errno != EWOULDBLOCK && errno != EAGAIN)
            die("%s: %s", file ? file : argv[i], strerror(errno));
        if (nb || wait == 0 || (wait > 0 && now_s() >= end))
            return conflict;
        nap(0.05);
    }
    if (!file)
        return 0;
    fflush(stdout);
    pid = fork();
    if (pid < 0)
        die("fork: %s", strerror(errno));
    if (pid == 0) {
        if (close_fd)
            close(fd);
        if (cmd) {
            char *av[4];
            av[0] = "sh";
            av[1] = "-c";
            av[2] = cmd;
            av[3] = 0;
            box_exec(av, environ);
        }
        box_exec(argv + i, environ);
    }
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return 127;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

int nice_main(int argc, char **argv)
{
    int i = 1, inc = 10;
    char *e;
    if (i < argc && !strcmp(argv[i], "-n")) {
        if (i + 1 >= argc)
            die("option requires an argument -- n");
        inc = (int)strtol(argv[i + 1], &e, 10);
        if (*e)
            die("invalid adjustment '%s'", argv[i + 1]);
        i += 2;
    } else if (i < argc && !strncmp(argv[i], "-n", 2) && argv[i][2]) {
        inc = atoi(argv[i] + 2);
        i++;
    } else if (i < argc && argv[i][0] == '-' && isdigit((unsigned char)argv[i][1])) {
        inc = atoi(argv[i] + 1);
        i++;
    }
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    errno = 0;
    if (i >= argc) {
        printf("%d\n", getpriority(PRIO_PROCESS, 0));
        return 0;
    }
    errno = 0;
    if (nice(inc) == -1 && errno)
        warn("cannot set niceness: %s", strerror(errno));
    box_exec(argv + i, environ);
    return 127;
}

/* setsid [-f] [-w] CMD...: CMD in a new session, away from the terminal and the caller's process group (a group leader
   forks first, as util-linux does; -f always forks; -w waits and returns CMD's status) */
int setsid_main(int argc, char **argv)
{
    int i = 1, fork_always = 0, wait_it = 0, st;
    pid_t pid;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--fork"))
            fork_always = 1;
        else if (!strcmp(argv[i], "-w") || !strcmp(argv[i], "--wait"))
            wait_it = 1;
        else if (!strcmp(argv[i], "-c") || !strcmp(argv[i], "--ctty"))
            ;
        else
            die("invalid option '%s'", argv[i]);
    }
    if (i >= argc)
        die("usage: setsid [-f] [-w] CMD...");
    if (fork_always || getpgrp() == getpid()) {
        fflush(stdout);
        pid = fork();
        if (pid < 0)
            die("fork: %s", strerror(errno));
        if (pid > 0) {
            if (!wait_it)
                return 0;
            while (waitpid(pid, &st, 0) < 0)
                if (errno != EINTR)
                    return 127;
            return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        }
    }
    if (setsid() < 0)
        die("setsid: %s", strerror(errno));
    box_exec(argv + i, environ);
    return 127;
}

/* nohup CMD...: CMD with SIGHUP ignored; output that would go to a terminal goes to nohup.out (or $HOME/nohup.out) */
int nohup_main(int argc, char **argv)
{
    int i = 1, fd;
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    if (i >= argc)
        die("usage: nohup CMD...");
    signal(SIGHUP, SIG_IGN);
    if (isatty(0)) {
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0 && fd != 0) {
            dup2(fd, 0);
            close(fd);
        }
    }
    if (isatty(1)) {
        fd = open("nohup.out", O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0 && getenv("HOME")) {
            Buf b = {0};
            bputs(&b, getenv("HOME"));
            bputs(&b, "/nohup.out");
            fd = open(bstr(&b), O_WRONLY | O_CREAT | O_APPEND, 0600);
            if (fd >= 0)
                fprintf(stderr, "nohup: appending output to %s\n", b.s);
            free(b.s);
        } else if (fd >= 0)
            fprintf(stderr, "nohup: appending output to nohup.out\n");
        if (fd < 0)
            die("cannot open nohup.out: %s", strerror(errno));
        dup2(fd, 1);
        close(fd);
    }
    if (isatty(2))
        dup2(1, 2);
    box_exec(argv + i, environ);
    return 127;
}
#else
static int not_here(const char *name)
{
    fprintf(stderr, "%s: not on this host (Linux only)\n", name);
    return 2;
}
int flock_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("flock"); }
int nice_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("nice"); }
int setsid_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("setsid"); }
int nohup_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("nohup"); }
#endif

/* sizes: -h powers of 1024 with one decimal below 10 (as coreutils), else in units of `unit` bytes, rounded up */
static void put_size(unsigned long long bytes, int human, unsigned long long unit)
{
    if (human) {
        static const char *suf = "KMGTPE";
        double v = (double)bytes;
        int k = -1;
        if (bytes < 1024) {
            printf("%llu", bytes);
            return;
        }
        while (v >= 1024 && k < 5)
            v /= 1024, k++;
        if (v < 10) {
            v = (double)(long long)(v * 10 + 0.999999) / 10;
            if (v >= 10)
                printf("%.0f%c", v, suf[k]);
            else
                printf("%.1f%c", v, suf[k]);
        } else
            printf("%.0f%c", (double)(long long)(v + 0.999999), suf[k]);
        return;
    }
    printf("%llu", (bytes + unit - 1) / unit);
}

static unsigned long long block_size_of(const char *s)
{
    char *e;
    unsigned long long v = strtoull(s, &e, 10);
    if (e == s)
        v = 1;
    return v * (*e == 'K' || *e == 'k' ? 1024ULL : *e == 'M' ? 1048576ULL : *e == 'G' ? 1073741824ULL : 1ULL);
}
typedef struct {
    int all, summary, apparent, human, total, maxdepth, separate, end, letter;
    unsigned long long unit;
    dev_t *dev;
    ino_t *ino;
    size_t n, cap;
} Du;

static int du_seen(Du *d, const struct stat *s)
{
    size_t i;
    if (s->st_nlink < 2 || S_ISDIR(s->st_mode))
        return 0;
    for (i = 0; i < d->n; i++)
        if (d->ino[i] == s->st_ino && d->dev[i] == s->st_dev)
            return 1;
    if (d->n == d->cap) {
        d->cap = d->cap ? 2 * d->cap : 64;
        d->dev = xrealloc(d->dev, d->cap * sizeof *d->dev);
        d->ino = xrealloc(d->ino, d->cap * sizeof *d->ino);
    }
    d->dev[d->n] = s->st_dev;
    d->ino[d->n++] = s->st_ino;
    return 0;
}

static void du_line(Du *d, unsigned long long b, const char *path)
{
    put_size(b, d->human, d->unit);
    if (d->letter && !d->human)
        putchar(d->letter); /* -BM: 1M */
    printf("\t%s%c", path, d->end);
}

static unsigned long long du_walk(Du *d, const char *path, int depth, int *err)
{
    struct stat s;
    unsigned long long sum;
    if (lstat(path, &s) < 0) {
        warn("cannot access '%s': %s", path, strerror(errno));
        *err = 1;
        return 0;
    }
    if (du_seen(d, &s))
        return 0;
    /* (apparent sizes count a directory as 0, as coreutils 9) */
    sum = d->apparent ? (S_ISDIR(s.st_mode) ? 0 : (unsigned long long)s.st_size) : (unsigned long long)s.st_blocks * 512;
    if (S_ISDIR(s.st_mode)) {
        DIR *dp = opendir(path);
        struct dirent *e;
        if (!dp) {
            warn("cannot read directory '%s': %s", path, strerror(errno));
            *err = 1;
        } else {
            while ((e = readdir(dp)) != 0) {
                Buf b = {0};
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                    continue;
                bputs(&b, path);
                if (b.n && b.s[b.n - 1] != '/')
                    bputc(&b, '/');
                bputs(&b, e->d_name);
                {
                    struct stat cs;
                    unsigned long long sub = du_walk(d, bstr(&b), depth + 1, err);
                    if (!(d->separate && lstat(b.s, &cs) == 0 && S_ISDIR(cs.st_mode)))
                        sum += sub; /* (-S: a directory without those under it) */
                }
                free(b.s);
            }
            closedir(dp);
        }
        if (depth <= d->maxdepth)
            du_line(d, sum, path);
    } else if (depth == 0 || (d->all && depth <= d->maxdepth))
        du_line(d, sum, path);
    return sum;
}

int du_main(int argc, char **argv)
{
    Du d;
    int i = 1, err = 0, any = 0, depth_set = 0;
    unsigned long long tot = 0;
    memset(&d, 0, sizeof d);
    d.unit = 1024;
    d.maxdepth = 1 << 30;
    d.end = '\n';
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) {
            i++;
            break;
        }
        if (!strncmp(a, "--max-depth=", 12)) {
            d.maxdepth = atoi(a + 12);
            depth_set = 1;
            continue;
        }
        if (!strcmp(a, "--all")) {
            d.all = 1;
            continue;
        }
        if (!strcmp(a, "--total")) {
            d.total = 1;
            continue;
        }
        if (!strcmp(a, "--one-file-system") || !strcmp(a, "--si") || !strncmp(a, "--block-size=", 13)) {
            if (a[2] == 'b')
                d.unit = block_size_of(a + 13);
            continue;
        }
        if (!strcmp(a, "--apparent-size")) {
            d.apparent = 1;
            continue;
        }
        if (!strcmp(a, "--summarize")) {
            d.summary = 1;
            continue;
        }
        if (!strcmp(a, "--human-readable")) {
            d.human = 1;
            continue;
        }
        if (!strcmp(a, "--bytes")) {
            d.apparent = 1, d.unit = 1;
            continue;
        }
        if (!strcmp(a, "--separate-dirs")) {
            d.separate = 1;
            continue;
        }
        if (!strcmp(a, "--null")) {
            d.end = 0;
            continue;
        }
        if (a[1] == '-') {
            warn("unrecognized option '%s'", a);
            return 1;
        }
        for (a++; *a; a++)
            switch (*a) {
            case 'S': d.separate = 1; break;
            case '0': d.end = 0; break;
            case 's': d.summary = 1; break;
            case 'a': d.all = 1; break;
            case 'd': {
                const char *v = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : "";
                if (!*v || v[strspn(v, "0123456789")]) {
                    warn("invalid maximum depth '%s'", v);
                    return 1;
                }
                d.maxdepth = atoi(v);
                depth_set = 1;
                a += strlen(a) - 1;
                break;
            }
            case 'b': d.apparent = 1, d.unit = 1; break;
            case 'k': d.unit = 1024; break;
            case 'm': d.unit = 1024 * 1024; break;
            case 'h': d.human = 1; break;
            case 'c': d.total = 1; break;
            case 'x': case 'L': case 'P': break;
            case 'B': { /* -B N / -BN, N[K|M|G]: units of N bytes (-sB1: bytes on disk; ufsm's test_dcache_cap) */
                const char *v = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : "";
                char *end;
                long long u = strtoll(v, &end, 10);
                if (end == v && *v)
                    u = 1, d.letter = *v; /* -BM: units of one megabyte, and the letter after each number */
                if (*end == 'K' || *end == 'k') u *= 1024;
                else if (*end == 'M') u *= 1024 * 1024;
                else if (*end == 'G') u *= 1024LL * 1024 * 1024;
                else if (*end) u = 0;
                if (u < 1)
                    die("invalid -B size '%s'", v);
                d.unit = u;
                a += strlen(a) - 1; /* (the rest of this argument was the size) */
                break;
            }
            default: die("invalid option -- '%c'", *a);
            }
    }
    if (d.summary) {
        if (depth_set && d.maxdepth != 0) {
            warn("warning: summarizing conflicts with --max-depth=%d", d.maxdepth);
            return 1;
        }
        d.maxdepth = 0;
    }
    for (; i < argc; i++, any = 1)
        tot += du_walk(&d, argv[i], 0, &err);
    if (!any)
        tot += du_walk(&d, ".", 0, &err);
    if (d.total)
        du_line(&d, tot, "total");
    free(d.dev);
    free(d.ino);
    return err;
}

#ifdef __linux__
typedef struct {
    char *src, *dir, *type;
} Mnt;

static Mnt *mounts(size_t *n)
{
    FILE *f = fopen("/proc/self/mounts", "r");
    Mnt *m = 0;
    size_t cap = 0;
    Buf b = {0};
    *n = 0;
    if (!f)
        return 0;
    while (readline(f, &b)) {
        char *s = bstr(&b), *sp = strchr(s, ' '), *d, *dp;
        if (!sp)
            continue;
        *sp = 0;
        d = sp + 1;
        if ((dp = strchr(d, ' ')) != 0) {
            char *te;
            *dp = 0;
            if ((te = strchr(dp + 1, ' ')) != 0)
                *te = 0;
        }
        if (*n == cap) {
            cap = cap ? 2 * cap : 32;
            m = xrealloc(m, cap * sizeof *m);
        }
        m[*n].src = xstrdup(s);
        m[*n].type = xstrdup(dp ? dp + 1 : "-");
        m[(*n)++].dir = xstrdup(d);
        b.n = 0;
    }
    free(b.s);
    fclose(f);
    return m;
}

/* the mount a path is on: the longest mount point that is a prefix of its real path (the last one when mounted over) */
static int mount_of(Mnt *m, size_t n, const char *path)
{
    char real[PATH_MAX];
    size_t i, best = 0, len;
    int at = -1;
    if (!realpath(path, real))
        return -1;
    for (i = 0; i < n; i++) {
        len = strlen(m[i].dir);
        if (!strncmp(real, m[i].dir, len) && (real[len] == '/' || !real[len] || len == 1) && len >= best)
            best = len, at = (int)i;
    }
    return at;
}

static unsigned long long block_size(const char *s)
{
    char *e;
    unsigned long long v = strtoull(s, &e, 10);
    if (e == s)
        v = 1;
    switch (*e) {
    case 'K': case 'k': v *= 1024ULL; break;
    case 'M': v *= 1024ULL * 1024; break;
    case 'G': v *= 1024ULL * 1024 * 1024; break;
    case 'T': v *= 1024ULL * 1024 * 1024 * 1024; break;
    case 0: break;
    default: die("invalid block size '%s'", s);
    }
    return v ? v : 1;
}

static void size_text(char *out, size_t n, unsigned long long bytes, int human, unsigned long long unit)
{
    if (human) {
        static const char *suf = "KMGTPE";
        double v = (double)bytes, base = human == 2 ? 1000 : 1024;
        int k = -1;
        if (v < base) {
            snprintf(out, n, "%llu", bytes);
            return;
        }
        while (v >= base && k < 5)
            v /= base, k++;
        if (v < 10) {
            v = (double)(long long)(v * 10 + 0.999999) / 10;
            if (v >= 10)
                snprintf(out, n, "%.0f%c", v, suf[k]);
            else
                snprintf(out, n, "%.1f%c", v, suf[k]);
        } else {
            v = (double)(long long)(v + 0.999999);
            if (v >= base && k < 5)
                snprintf(out, n, "1.0%c", suf[k + 1]);
            else
                snprintf(out, n, "%.0f%c", v, suf[k]);
        }
        return;
    }
    snprintf(out, n, "%llu", (bytes + unit - 1) / unit);
}
/* df [-h] [-H] [-k] [-m] [-T] [-i] [-a] [-l] [-P] [-B SIZE] [-t TYPE] [-x TYPE] [--total] [--output[=FIELDS]] [FILE...]: columns as GNU df sets them */
int df_main(int argc, char **argv)
{
    int i, human = 0, err = 0, nf = 0, k, posix = 0, output_asked = 0, unit_letter = 0, inodes = 0, show_type = 0, all = 0, total = 0, nops = 0, only = 0, ntypes = 0, nxtypes = 0, nrows = 0;
    unsigned long long unit = 1024, tot[3] = { 0, 0, 0 };
    char *fields[16], *outp = 0, **ops = xmalloc((size_t)(argc + 1) * sizeof *ops), ***rows = 0;
    const char *types[16], *xtypes[16];
    static const char *const names[] = { "source", "fstype", "size", "used", "avail", "pcent", "itotal", "iused", "iavail", "ipcent", "target", "file", 0 };
    size_t nm = 0, j;
    int width[16];
    Mnt *m;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            only = 1;
            continue;
        }
        if (a[1] == '-') {
            if (!strcmp(a, "--human-readable")) human = 1;
            else if (!strcmp(a, "--si")) human = 2;
            else if (!strcmp(a, "--portability")) posix = 1;
            else if (!strcmp(a, "--print-type")) show_type = 1;
            else if (!strcmp(a, "--inodes")) inodes = 1;
            else if (!strcmp(a, "--all")) all = 1;
            else if (!strcmp(a, "--local") || !strcmp(a, "--sync") || !strcmp(a, "--no-sync")) ;
            else if (!strcmp(a, "--total")) total = 1;
            else if (!strncmp(a, "--block-size=", 13)) unit = block_size(a + 13), unit_letter = isdigit((unsigned char)a[13]) ? 0 : a[13];
            else if (!strcmp(a, "--block-size") && i + 1 < argc) unit = block_size(argv[++i]), unit_letter = isdigit((unsigned char)argv[i][0]) ? 0 : argv[i][0];
            else if (!strncmp(a, "--type=", 7) && ntypes < 16) types[ntypes++] = a + 7;
            else if (!strncmp(a, "--exclude-type=", 15) && nxtypes < 16) xtypes[nxtypes++] = a + 15;
            else if (!strcmp(a, "--output")) outp = (char *)"source,fstype,itotal,iused,iavail,ipcent,size,used,avail,pcent,file,target", output_asked = 1;
            else if (!strncmp(a, "--output=", 9)) outp = (char *)a + 9, output_asked = 1;
            else
                die("unrecognized option '%s'", a);
            continue;
        }
        for (a++; *a; a++)
            switch (*a) {
            case 'h': human = 1; break;
            case 'H': human = 2; break;
            case 'k': unit = 1024; break;
            case 'm': unit = 1024 * 1024; break;
            case 'P': posix = 1; break;
            case 'T': show_type = 1; break;
            case 'i': inodes = 1; break;
            case 'a': all = 1; break;
            case 'l': break;
            case 'B': case 't': case 'x': {
                const char *v = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!v)
                    die("option requires an argument -- '%c'", *a);
                if (*a == 'B')
                    unit = block_size(v), unit_letter = isdigit((unsigned char)v[0]) ? 0 : v[0];
                else if (*a == 't' && ntypes < 16)
                    types[ntypes++] = v;
                else if (*a == 'x' && nxtypes < 16)
                    xtypes[nxtypes++] = v;
                a = "x";
                break;
            }
            default: die("invalid option -- '%c'", *a);
            }
    }
    if (!outp)
        outp = (char *)(inodes ? (show_type ? "source,fstype,itotal,iused,iavail,ipcent,target" : "source,itotal,iused,iavail,ipcent,target") :
                        show_type ? "source,fstype,size,used,avail,pcent,target" : "source,size,used,avail,pcent,target");
    outp = xstrdup(outp);
    for (fields[nf] = strtok(outp, ","); fields[nf] && nf < 15; fields[++nf] = strtok(0, ",")) {
        for (k = 0; names[k] && strcmp(names[k], fields[nf]); k++) {}
        if (!names[k])
            die("option --output: field '%s' unknown", fields[nf]);
    }
    m = mounts(&nm);
    /* the head line */
    rows = xmalloc(sizeof *rows);
    rows[0] = xmalloc((size_t)nf * sizeof **rows);
    nrows = 1;
    for (k = 0; k < nf; k++) {
        const char *f = fields[k], *h;
        char buf[32];
        if (!strcmp(f, "source")) h = "Filesystem";
        else if (!strcmp(f, "fstype")) h = "Type";
        else if (!strcmp(f, "size")) {
            if (human)
                h = "Size";
            else if (unit_letter) {
                snprintf(buf, sizeof buf, "1%c-blocks", unit_letter);
                h = buf;
            } else if (unit == 1024)
                h = posix ? "1024-blocks" : "1K-blocks";
            else if (unit == 1024 * 1024)
                h = "1M-blocks";
            else {
                snprintf(buf, sizeof buf, "%llu-blocks", unit);
                h = buf;
            }
        } else if (!strcmp(f, "used")) h = "Used";
        else if (!strcmp(f, "avail")) h = human || posix || output_asked ? "Avail" : "Available";
        else if (!strcmp(f, "pcent")) h = posix ? "Capacity" : "Use%";
        else if (!strcmp(f, "itotal")) h = "Inodes";
        else if (!strcmp(f, "iused")) h = "IUsed";
        else if (!strcmp(f, "iavail")) h = "IFree";
        else if (!strcmp(f, "ipcent")) h = "IUse%";
        else if (!strcmp(f, "file")) h = "File";
        else h = "Mounted on";
        if (posix && !strcmp(f, "avail") && !human)
            h = "Available";
        rows[0][k] = xstrdup(h);
    }
    for (j = 0;; j++) {
        struct statvfs v;
        const char *path;
        int at, t, skip = 0;
        unsigned long long fr, size, avail, used;
        char cell[64], **row;
        if (nops) {
            if (j >= (size_t)nops)
                break;
            path = ops[j];
            at = mount_of(m, nm, path);
        } else {
            size_t later;
            if (j >= nm)
                break;
            path = m[j].dir;
            at = (int)j;
            /* (one line a mount point: the mount that lies on top) */
            for (later = j + 1; later < nm; later++)
                if (!strcmp(m[later].dir, m[j].dir))
                    skip = 1;
        }
        if (skip)
            continue;
        if (statvfs(path, &v) < 0) {
            if (nops) {
                warn("%s: %s", path, strerror(errno));
                err = 1;
            }
            continue;
        }
        if (!nops && !all && v.f_blocks == 0)
            continue; /* (proc, sysfs and such) */
        if (at >= 0 && ntypes) {
            for (t = 0; t < ntypes && strcmp(types[t], m[at].type); t++) {}
            if (t == ntypes)
                continue;
        }
        for (t = 0; at >= 0 && t < nxtypes; t++)
            if (!strcmp(xtypes[t], m[at].type))
                skip = 1;
        if (skip)
            continue;
        fr = v.f_frsize ? v.f_frsize : v.f_bsize;
        size = (unsigned long long)v.f_blocks * fr;
        avail = (unsigned long long)v.f_bavail * fr;
        used = ((unsigned long long)v.f_blocks - v.f_bfree) * fr;
        tot[0] += size, tot[1] += used, tot[2] += avail;
        row = xmalloc((size_t)nf * sizeof *row);
        for (k = 0; k < nf; k++) {
            const char *f = fields[k];
            cell[0] = 0;
            if (!strcmp(f, "source")) row[k] = xstrdup(at >= 0 ? m[at].src : "-");
            else if (!strcmp(f, "fstype")) row[k] = xstrdup(at >= 0 ? m[at].type : "-");
            else if (!strcmp(f, "target")) row[k] = xstrdup(at >= 0 ? m[at].dir : path);
            else if (!strcmp(f, "file")) row[k] = xstrdup(nops ? path : "-");
            else {
                if (!strcmp(f, "size")) size_text(cell, sizeof cell, size, human, unit);
                else if (!strcmp(f, "used")) size_text(cell, sizeof cell, used, human, unit);
                else if (!strcmp(f, "avail")) size_text(cell, sizeof cell, avail, human, unit);
                if (unit_letter && !human && (!strcmp(f, "size") || !strcmp(f, "used") || !strcmp(f, "avail"))) {
                    size_t cl = strlen(cell);
                    cell[cl] = (char)unit_letter, cell[cl + 1] = 0;
                }
                if (!strcmp(f, "size") || !strcmp(f, "used") || !strcmp(f, "avail"))
                    ;
                else if (!strcmp(f, "pcent")) {
                    if (used + avail)
                        snprintf(cell, sizeof cell, "%llu%%", (used * 100 + used + avail - 1) / (used + avail));
                    else
                        snprintf(cell, sizeof cell, "-");
                } else if (!strcmp(f, "itotal")) size_text(cell, sizeof cell, (unsigned long long)v.f_files, human, 1);
                else if (!strcmp(f, "iused")) size_text(cell, sizeof cell, (unsigned long long)(v.f_files - v.f_ffree), human, 1);
                else if (!strcmp(f, "iavail")) size_text(cell, sizeof cell, (unsigned long long)v.f_ffree, human, 1);
                else if (!strcmp(f, "ipcent")) {
                    unsigned long long iu = (unsigned long long)(v.f_files - v.f_ffree), it = (unsigned long long)v.f_files;
                    if (it)
                        snprintf(cell, sizeof cell, "%llu%%", (iu * 100 + it - 1) / it);
                    else
                        snprintf(cell, sizeof cell, "-");
                }
                row[k] = xstrdup(cell);
            }
        }
        rows = xrealloc(rows, (size_t)(nrows + 2) * sizeof *rows);
        rows[nrows++] = row;
    }
    if (total) {
        char cell[64], **row = xmalloc((size_t)nf * sizeof *row);
        for (k = 0; k < nf; k++) {
            const char *f = fields[k];
            cell[0] = '-', cell[1] = 0;
            if (!strcmp(f, "source")) snprintf(cell, sizeof cell, "total");
            else if (!strcmp(f, "size")) size_text(cell, sizeof cell, tot[0], human, unit);
            else if (!strcmp(f, "used")) size_text(cell, sizeof cell, tot[1], human, unit);
            else if (!strcmp(f, "avail")) size_text(cell, sizeof cell, tot[2], human, unit);
            else if (!strcmp(f, "pcent") && tot[1] + tot[2])
                snprintf(cell, sizeof cell, "%llu%%", (tot[1] * 100 + tot[1] + tot[2] - 1) / (tot[1] + tot[2]));
            row[k] = xstrdup(cell);
        }
        rows[nrows++] = row;
    }
    /* each column as wide as its widest cell; names to the left, numbers to the right, the last column as it comes */
    for (k = 0; k < nf; k++) {
        const char *f = fields[k];
        width[k] = !strcmp(f, "source") ? 14 : !strcmp(f, "size") || !strcmp(f, "used") || !strcmp(f, "avail") ? 5 : 0;
        for (i = 0; i < nrows; i++)
            if ((int)strlen(rows[i][k]) > width[k])
                width[k] = (int)strlen(rows[i][k]);
    }
    for (i = 0; i < nrows && nrows > 1; i++) {
        for (k = 0; k < nf; k++) {
            const char *f = fields[k];
            int left = !strcmp(f, "source") || !strcmp(f, "fstype") || !strcmp(f, "target") || !strcmp(f, "file");
            if (k)
                putchar(' ');
            if (k == nf - 1 && left)
                fputs(rows[i][k], stdout);
            else
                printf(left ? "%-*s" : "%*s", width[k], rows[i][k]);
        }
        putchar('\n');
    }
    return err;
}

/* ---- /proc ---- */
typedef struct {
    int pid, ppid, pgid, sid, nice, tty, tpgid, prio, nlwp;
    unsigned uid;
    char state;
    char comm[64];
    unsigned long long start, utime, stime, vsz, rss;
    char *args; /* the command line, spaces between the arguments; [comm] when empty */
} Proc;

static long clk_tck(void)
{
    long t = sysconf(_SC_CLK_TCK);
    return t > 0 ? t : 100;
}

static int proc_read(int pid, Proc *p)
{
    char path[64], *s, *e;
    size_t n, k;
    long long v[40];
    int i;
    memset(p, 0, sizeof *p);
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    if (!(s = readfile(path, &n)))
        return -1;
    /* pid (comm) state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime cutime cstime prio nice
       nthreads itreal starttime vsize rss */
    e = strrchr(s, ')');
    if (!e || !strchr(s, '(')) {
        free(s);
        return -1;
    }
    *e = 0;
    k = (size_t)(e - strchr(s, '(') - 1);
    if (k >= sizeof p->comm)
        k = sizeof p->comm - 1;
    memcpy(p->comm, strchr(s, '(') + 1, k);
    p->comm[k] = 0;
    p->pid = pid;
    e += 2;
    p->state = *e++;
    for (i = 0; i < 22 && *e; i++)
        v[i] = strtoll(e, &e, 10);
    p->ppid = (int)v[0], p->pgid = (int)v[1], p->sid = (int)v[2];
    p->utime = (unsigned long long)v[10], p->stime = (unsigned long long)v[11], p->nice = (int)v[15];
    p->tty = (int)v[3], p->tpgid = (int)v[4], p->prio = (int)v[14], p->nlwp = (int)v[16];
    p->start = (unsigned long long)v[18], p->vsz = (unsigned long long)v[19], p->rss = (unsigned long long)v[20] * (unsigned long long)getpagesize();
    free(s);
    {
        struct stat st;
        snprintf(path, sizeof path, "/proc/%d", pid);
        if (stat(path, &st) == 0)
            p->uid = (unsigned)st.st_uid;
    }
    snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
    if ((s = readfile(path, &n)) != 0 && n) {
        for (k = 0; k + 1 < n; k++)
            if (!s[k])
                s[k] = ' ';
        while (n && (!s[n - 1] || s[n - 1] == ' '))
            s[--n] = 0;
        p->args = s;
    } else {
        free(s);
        p->args = xmalloc(strlen(p->comm) + 3);
        sprintf(p->args, "[%s]", p->comm);
    }
    return 0;
}

static int *all_pids(size_t *n)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int *v = 0;
    size_t cap = 0;
    *n = 0;
    if (!d)
        die("/proc: %s", strerror(errno));
    while ((e = readdir(d)) != 0) {
        char *x;
        long pid = strtol(e->d_name, &x, 10);
        if (*x || pid <= 0)
            continue;
        if (*n == cap) {
            cap = cap ? 2 * cap : 256;
            v = xrealloc(v, cap * sizeof *v);
        }
        v[(*n)++] = (int)pid;
    }
    closedir(d);
    return v;
}

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return x < y ? -1 : x > y;
}

/* seconds since the process started */
static long long age_s(const Proc *p)
{
    static double up = -1;
    if (up < 0) {
        size_t n;
        char *s = readfile("/proc/uptime", &n);
        up = s ? strtod(s, 0) : 0;
        free(s);
    }
    return (long long)(up - (double)p->start / (double)clk_tck());
}

static void fmt_etime(long long t, char *b, size_t n)
{
    long long d = t / 86400, h = t / 3600 % 24, m = t / 60 % 60, s = t % 60;
    if (t < 0)
        t = 0;
    if (d)
        snprintf(b, n, "%lld-%02lld:%02lld:%02lld", d, h, m, s);
    else if (h)
        snprintf(b, n, "%02lld:%02lld:%02lld", h, m, s);
    else
        snprintf(b, n, "%02lld:%02lld", m, s);
}

/* ---- ps, in the layouts of procps ---- */
enum { F_PID, F_PPID, F_PGID, F_SID, F_USER, F_UID, F_PCPU, F_PMEM, F_VSZ, F_RSS, F_TTY, F_STAT, F_S, F_START, F_STIME, F_BSDSTART, F_LSTART, F_TIME,
       F_BSDTIME, F_ETIME, F_ETIMES, F_NLWP, F_NI, F_PRI, F_COMM, F_ARGS, F_C };
typedef struct {
    const char *name, *head;
    int width, left, id; /* width -1: as wide as a process id */
} PsField;
static const PsField ps_fields[] = {
    { "pid", "PID", -1, 0, F_PID }, { "tgid", "TGID", -1, 0, F_PID }, { "ppid", "PPID", -1, 0, F_PPID }, { "pgid", "PGID", -1, 0, F_PGID }, { "pgrp", "PGRP", -1, 0, F_PGID },
    { "sid", "SID", -1, 0, F_SID }, { "sess", "SID", -1, 0, F_SID }, { "session", "SID", -1, 0, F_SID },
    { "user", "USER", 8, 1, F_USER }, { "euser", "EUSER", 8, 1, F_USER }, { "uname", "USER", 8, 1, F_USER }, { "ruser", "RUSER", 8, 1, F_USER },
    { "uid", "UID", 5, 0, F_UID }, { "euid", "EUID", 5, 0, F_UID }, { "ruid", "RUID", 5, 0, F_UID },
    { "%cpu", "%CPU", 4, 0, F_PCPU }, { "pcpu", "%CPU", 4, 0, F_PCPU }, { "c", "C", 2, 0, F_C }, { "%mem", "%MEM", 4, 0, F_PMEM }, { "pmem", "%MEM", 4, 0, F_PMEM },
    { "vsz", "VSZ", 6, 0, F_VSZ }, { "vsize", "VSZ", 6, 0, F_VSZ }, { "rss", "RSS", 5, 0, F_RSS }, { "rssize", "RSS", 5, 0, F_RSS }, { "rsz", "RSZ", 5, 0, F_RSS },
    { "tty", "TT", 8, 1, F_TTY }, { "tt", "TT", 8, 1, F_TTY }, { "tname", "TTY", 8, 1, F_TTY }, { "stat", "STAT", 4, 1, F_STAT }, { "s", "S", 1, 1, F_S },
    { "state", "S", 1, 1, F_S }, { "start", "STARTED", 8, 0, F_START }, { "stime", "STIME", 5, 0, F_STIME }, { "start_time", "START", 5, 0, F_STIME },
    { "bsdstart", "START", 5, 0, F_BSDSTART }, { "lstart", "STARTED", 24, 0, F_LSTART }, { "time", "TIME", 8, 0, F_TIME }, { "cputime", "TIME", 8, 0, F_TIME },
    { "bsdtime", "TIME", 6, 0, F_BSDTIME }, { "etime", "ELAPSED", 11, 0, F_ETIME }, { "etimes", "ELAPSED", 7, 0, F_ETIMES }, { "nlwp", "NLWP", 4, 0, F_NLWP },
    { "thcount", "THCNT", 5, 0, F_NLWP }, { "ni", "NI", 3, 0, F_NI }, { "nice", "NI", 3, 0, F_NI }, { "pri", "PRI", 3, 0, F_PRI },
    { "comm", "COMMAND", 15, 1, F_COMM }, { "ucmd", "CMD", 15, 1, F_COMM }, { "ucomm", "COMMAND", 15, 1, F_COMM }, { "args", "COMMAND", 27, 1, F_ARGS },
    { "command", "COMMAND", 27, 1, F_ARGS }, { "cmd", "CMD", 27, 1, F_ARGS },
};
static const PsField *ps_field(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof ps_fields / sizeof *ps_fields; i++)
        if (!strcasecmp(ps_fields[i].name, name))
            return &ps_fields[i];
    return 0;
}
typedef struct {
    const PsField *f;
    const char *head;
    int width; /* as asked for with FIELD:WIDTH, or 0 */
} PsCol;
static PsCol ps_cols[40];
static int ps_ncols, ps_pidw = 5;
static long long ps_boot, ps_memtotal;

static void ps_add(const char *name_w, const char *head)
{
    char name[64];
    const PsField *f;
    int width = 0;
    snprintf(name, sizeof name, "%s", name_w);
    if (strchr(name, ':')) {
        width = atoi(strchr(name, ':') + 1);
        *strchr(name, ':') = 0;
    }
    f = ps_field(name);
    if (!f)
        die("unknown field '%s' (pid ppid pgid sid user uid %%cpu %%mem vsz rss tty stat s start stime lstart time etime etimes nlwp ni pri comm args)", name);
    if (ps_ncols < 40) {
        ps_cols[ps_ncols].f = f;
        ps_cols[ps_ncols].width = width;
        ps_cols[ps_ncols++].head = head ? head : f->head;
    }
}
/* -o FIELD[=HEADER],...: the rest of the word after a '=' is that field's header (an empty one ends at the comma) */
static void ps_format(const char *spec)
{
    char *c = xstrdup(spec), *s = c;
    while (s && *s) {
        char *e = s + strcspn(s, ", ="), *next, *head = 0;
        if (*e == '=' && (e[1] == ',' || e[1] == ' ')) { /* FIELD=,: no header, and more fields follow */
            *e = 0;
            head = "";
            next = e + 2;
        } else if (*e == '=') {
            *e = 0;
            head = e + 1;
            next = 0;
        } else {
            next = *e ? e + 1 : 0;
            *e = 0;
        }
        if (*s)
            ps_add(s, head);
        s = next;
    }
}
static void ps_preset(const char *names, const char *heads)
{
    char *c = xstrdup(names), *h = xstrdup(heads), *s, *t, *sh, *th;
    for (s = c, sh = h; s; s = t, sh = th) {
        t = strchr(s, ',');
        th = strchr(sh, ',');
        if (t)
            *t++ = 0;
        if (th)
            *th++ = 0;
        ps_add(s, sh);
    }
}
static const char *ps_tty(int nr, char *b, size_t n)
{
    int major = (nr >> 8) & 0xfff, minor = (nr & 0xff) | ((nr >> 12) & 0xfff00);
    if (!nr)
        snprintf(b, n, "?");
    else if (major >= 136 && major <= 143)
        snprintf(b, n, "pts/%d", minor + (major - 136) * 256);
    else if (major == 4 && minor < 64)
        snprintf(b, n, "tty%d", minor);
    else if (major == 4)
        snprintf(b, n, "ttyS%d", minor - 64);
    else if (major == 5 && minor == 1)
        snprintf(b, n, "console");
    else
        snprintf(b, n, "?");
    return b;
}
static const char *ps_user(unsigned uid, int width, char *b, size_t n)
{
    static unsigned last = ~0u;
    static char name[64];
    if (uid != last) {
        struct passwd *pw = getpwuid((uid_t)uid);
        if (pw)
            snprintf(name, sizeof name, "%s", pw->pw_name);
        else
            snprintf(name, sizeof name, "%u", uid);
        last = uid;
    }
    if ((int)strlen(name) > width && width > 1)
        snprintf(b, n, "%.*s+", width - 1, name);
    else
        snprintf(b, n, "%s", name);
    return b;
}
static double ps_pcpu(const Proc *p)
{
    static double up = -1;
    double el, used = (double)(p->utime + p->stime) / (double)clk_tck();
    if (up < 0) {
        size_t n;
        char *s = readfile("/proc/uptime", &n);
        up = s ? strtod(s, 0) : 0;
        free(s);
    }
    el = up - (double)p->start / (double)clk_tck();
    if (el < 1)
        el = 1;
    return used * 100.0 / el;
}
/* the number a field sorts by, or (for the fields that are text) nothing */
static int ps_numeric(int id) { return id != F_USER && id != F_TTY && id != F_STAT && id != F_S && id != F_COMM && id != F_ARGS; }
static double ps_number(const Proc *p, int id)
{
    switch (id) {
    case F_PID: return p->pid;
    case F_PPID: return p->ppid;
    case F_PGID: return p->pgid;
    case F_SID: return p->sid;
    case F_UID: return p->uid;
    case F_PCPU: case F_C: return ps_pcpu(p);
    case F_PMEM: case F_RSS: return (double)p->rss;
    case F_VSZ: return (double)p->vsz;
    case F_START: case F_STIME: case F_BSDSTART: case F_LSTART: return (double)p->start;
    case F_ETIME: case F_ETIMES: return -(double)p->start;
    case F_TIME: case F_BSDTIME: return (double)(p->utime + p->stime);
    case F_NLWP: return p->nlwp;
    case F_NI: return p->nice;
    case F_PRI: return 39 - p->prio;
    }
    return 0;
}
static void ps_value(const Proc *p, const PsField *f, int width, Buf *out)
{
    char b[128], t[64];
    time_t started = (time_t)(ps_boot + (long long)(p->start / (unsigned long long)clk_tck())), now = time(0);
    struct tm tm_s = *localtime(&started), tm_n = *localtime(&now);
    long long cpu = (long long)((p->utime + p->stime) / (unsigned long long)clk_tck());
    b[0] = 0;
    switch (f->id) {
    case F_PID: snprintf(b, sizeof b, "%d", p->pid); break;
    case F_PPID: snprintf(b, sizeof b, "%d", p->ppid); break;
    case F_PGID: snprintf(b, sizeof b, "%d", p->pgid); break;
    case F_SID: snprintf(b, sizeof b, "%d", p->sid); break;
    case F_USER: ps_user(p->uid, width, b, sizeof b); break;
    case F_UID: snprintf(b, sizeof b, "%u", p->uid); break;
    case F_PCPU: { /* (tenths, cut and not rounded, as procps) */
        long long t = (long long)(ps_pcpu(p) * 10.0);
        if (t > 9999)
            snprintf(b, sizeof b, "%lld", t / 10);
        else
            snprintf(b, sizeof b, "%lld.%lld", t / 10, t % 10);
        break;
    }
    case F_C: snprintf(b, sizeof b, "%d", ps_pcpu(p) > 99 ? 99 : (int)ps_pcpu(p)); break;
    case F_PMEM: {
        long long t = ps_memtotal > 0 ? (long long)((double)p->rss * 1000.0 / (double)ps_memtotal) : 0;
        snprintf(b, sizeof b, "%lld.%lld", t / 10, t % 10);
        break;
    }
    case F_VSZ: snprintf(b, sizeof b, "%llu", p->vsz / 1024); break;
    case F_RSS: snprintf(b, sizeof b, "%llu", p->rss / 1024); break;
    case F_TTY: ps_tty(p->tty, b, sizeof b); break;
    case F_S: snprintf(b, sizeof b, "%c", p->state); break;
    case F_STAT:
        snprintf(b, sizeof b, "%c%s%s%s%s", p->state, p->nice < 0 ? "<" : p->nice > 0 ? "N" : "", p->sid == p->pid ? "s" : "", p->nlwp > 1 ? "l" : "",
                 p->tpgid == p->pgid && p->tpgid > 0 ? "+" : "");
        break;
    case F_START:
        strftime(b, sizeof b, now - started > 86400 ? "%b %d" : "%H:%M:%S", &tm_s);
        break;
    case F_STIME:
        strftime(b, sizeof b, tm_s.tm_year != tm_n.tm_year ? "%Y" : tm_s.tm_yday != tm_n.tm_yday ? "%b%d" : "%H:%M", &tm_s);
        break;
    case F_BSDSTART: strftime(b, sizeof b, now - started > 86400 ? "%b%d" : "%H:%M", &tm_s); break;
    case F_LSTART: strftime(b, sizeof b, "%a %b %e %H:%M:%S %Y", &tm_s); break;
    case F_TIME:
        if (cpu >= 86400)
            snprintf(b, sizeof b, "%lld-%02lld:%02lld:%02lld", cpu / 86400, cpu / 3600 % 24, cpu / 60 % 60, cpu % 60);
        else
            snprintf(b, sizeof b, "%02lld:%02lld:%02lld", cpu / 3600, cpu / 60 % 60, cpu % 60);
        break;
    case F_BSDTIME: snprintf(b, sizeof b, "%lld:%02lld", cpu / 60, cpu % 60); break;
    case F_ETIME:
        fmt_etime(age_s(p), t, sizeof t);
        snprintf(b, sizeof b, "%s", t);
        break;
    case F_ETIMES: snprintf(b, sizeof b, "%lld", age_s(p) < 0 ? 0 : age_s(p)); break;
    case F_NLWP: snprintf(b, sizeof b, "%d", p->nlwp); break;
    case F_NI: snprintf(b, sizeof b, "%d", p->nice); break;
    case F_PRI: snprintf(b, sizeof b, "%d", 39 - p->prio); break;
    case F_COMM: bputs(out, p->comm); return;
    case F_ARGS: bputs(out, p->args); return;
    }
    bputs(out, b);
}
static const PsField *ps_sortf[8];
static int ps_sortdir[8], ps_nsort;
static int ps_cmp(const void *a, const void *b)
{
    const Proc *x = a, *y = b;
    int k;
    for (k = 0; k < ps_nsort; k++) {
        int id = ps_sortf[k]->id, c;
        if (ps_numeric(id)) {
            double u = ps_number(x, id), v = ps_number(y, id);
            c = u < v ? -1 : u > v;
        } else if (id == F_USER)
            c = x->uid < y->uid ? -1 : x->uid > y->uid;
        else
            c = strcmp(id == F_COMM ? x->comm : id == F_ARGS ? x->args : "", id == F_COMM ? y->comm : id == F_ARGS ? y->args : "");
        if (c)
            return c * ps_sortdir[k];
    }
    return x->pid < y->pid ? -1 : x->pid > y->pid;
}
static void ps_sort_keys(const char *spec)
{
    char *c = xstrdup(spec), *t;
    for (t = strtok(c, ","); t && ps_nsort < 8; t = strtok(0, ",")) {
        int dir = 1;
        if (*t == '-')
            dir = -1, t++;
        else if (*t == '+')
            t++;
        if (!(ps_sortf[ps_nsort] = ps_field(t)))
            die("unknown sort key '%s'", t);
        ps_sortdir[ps_nsort++] = dir;
    }
}
typedef struct {
    int *v, n;
} PsList;
static void ps_list_add(PsList *l, const char *spec, int users)
{
    char *c = xstrdup(spec), *t;
    for (t = strtok(c, ", "); t; t = strtok(0, ", ")) {
        int v;
        if (users && t[strspn(t, "0123456789")]) {
            struct passwd *pw = getpwnam(t);
            if (!pw)
                die("user name does not exist: %s", t);
            v = (int)pw->pw_uid;
        } else if (!users && t[strspn(t, "0123456789")])
            die("process ID list syntax error: %s", t);
        else
            v = atoi(t);
        l->v = xrealloc(l->v, (size_t)(l->n + 1) * sizeof *l->v);
        l->v[l->n++] = v;
    }
    free(c);
}
static int ps_in(const PsList *l, int v)
{
    int i;
    for (i = 0; i < l->n; i++)
        if (l->v[i] == v)
            return 1;
    return 0;
}

int ps_main(int argc, char **argv)
{
    int i, k, all = 0, with_tty = 0, own_all = 0, full = 0, bsd_user = 0, bsd = 0, headers = 1, wide = 0, have_o = 0, not_leaders = 0, cols = 0;
    PsList pids = { 0, 0 }, users = { 0, 0 }, ppids = { 0, 0 };
    char **names = 0;
    int nnames = 0;
    size_t np, j, nrows = 0;
    int *all_p;
    Proc *rows, self;
    Buf line = { 0 };
    ps_ncols = 0, ps_nsort = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
#define PS_ARG(v) ((v) = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : 0, (v) ? (v) : (die("option requires an argument -- '%c'", *a), ""))
        if (!strncmp(a, "--", 2)) {
            const char *eq = strchr(a, '='), *v = eq ? eq + 1 : 0;
            size_t nl = eq ? (size_t)(eq - a) : strlen(a);
#define PS_L(name) (strlen(name) == nl && !strncmp(a, name, nl))
#define PS_V() (v ? v : i + 1 < argc ? argv[++i] : (die("option %s needs an argument", a), ""))
            if (PS_L("--no-headers") || PS_L("--no-heading") || PS_L("--noheader") || PS_L("--noheaders") || PS_L("--noheading")) headers = 0;
            else if (PS_L("--sort")) ps_sort_keys(PS_V());
            else if (PS_L("--pid")) ps_list_add(&pids, PS_V(), 0);
            else if (PS_L("--ppid")) ps_list_add(&ppids, PS_V(), 0);
            else if (PS_L("--user") || PS_L("--User")) ps_list_add(&users, PS_V(), 1);
            else if (PS_L("--format")) ps_format(PS_V()), have_o = 1;
            else if (PS_L("--forest") || PS_L("--headers")) ;
            else if (PS_L("--cols") || PS_L("--columns") || PS_L("--width")) cols = atoi(PS_V());
            else if (PS_L("--help")) {
                puts("usage: ps [-e | -A | a x | -u USER | -p PID,... | -C NAME | --ppid PID] [-f | u | -o FIELD[=HEAD],...] [--sort [-]FIELD,...] [--no-headers] [-w]");
                return 0;
            } else if (PS_L("--version")) {
                puts("ps (mbox)");
                return 0;
            } else
                die("unknown option %s", a);
            continue;
        }
        if (a[0] != '-') { /* BSD style: ps aux, ps ax, ps u, ps axo pid,comm */
            bsd = 1;
            for (; *a; a++) {
                const char *v;
                if (*a == 'a') with_tty = 1;
                else if (*a == 'x') own_all = 1;
                else if (*a == 'u') bsd_user = 1;
                else if (*a == 'w') wide = 1;
                else if (*a == 'h') headers = 0;
                else if (*a == 'e' || *a == 'f' || *a == 'c' || *a == 'S' || *a == 'n' || *a == 'l' || *a == 'j') ;
                else if (*a == 'o') { ps_format(PS_ARG(v)); have_o = 1; break; }
                else if (*a == 'p' || *a == 'q') { ps_list_add(&pids, PS_ARG(v), 0); break; }
                else if (*a == 'U') { ps_list_add(&users, PS_ARG(v), 1); break; }
                else if (*a == 'k') { ps_sort_keys(PS_ARG(v)); break; }
                else if (isdigit((unsigned char)*a)) { ps_list_add(&pids, a, 0); break; }
                else die("unsupported option '%c' (BSD style)", *a);
            }
            continue;
        }
        for (a++; *a; a++) {
            const char *v;
            if (*a == 'e' || *a == 'A') all = 1;
            else if (*a == 'a') with_tty = not_leaders = 1;
            else if (*a == 'd') all = not_leaders = 1;
            else if (*a == 'x') own_all = 1;
            else if (*a == 'f' || *a == 'F') full = 1;
            else if (*a == 'w') wide = 1;
            else if (*a == 'l' || *a == 'H' || *a == 'L' || *a == 'T' || *a == 'j' || *a == 'y' || *a == 'c' || *a == 'M' || *a == 'Z') ;
            else if (*a == 'o') { ps_format(PS_ARG(v)); have_o = 1; break; }
            else if (*a == 'p' || *a == 'q') { ps_list_add(&pids, PS_ARG(v), 0); break; }
            else if (*a == 'u' || *a == 'U') { ps_list_add(&users, PS_ARG(v), 1); break; }
            else if (*a == 'C') {
                char *c = xstrdup(PS_ARG(v)), *t;
                for (t = strtok(c, ","); t; t = strtok(0, ",")) {
                    names = xrealloc(names, (size_t)(nnames + 1) * sizeof *names);
                    names[nnames++] = t;
                }
                break;
            } else if (*a == 'k') { ps_sort_keys(PS_ARG(v)); break; }
            else if (*a == 'g' || *a == 's' || *a == 't' || *a == 'G') { (void)PS_ARG(v); break; }
            else die("invalid option -- '%c'", *a);
        }
    }
    if (!have_o) {
        if (bsd_user)
            ps_preset("user,pid,%cpu,%mem,vsz,rss,tname,stat,bsdstart,bsdtime,args", "USER,PID,%CPU,%MEM,VSZ,RSS,TTY,STAT,START,TIME,COMMAND");
        else if (full)
            ps_preset("user,pid,ppid,c,stime,tname,time,args", "UID,PID,PPID,C,STIME,TTY,TIME,CMD");
        else if (bsd)
            ps_preset("pid,tname,stat,bsdtime,args", "PID,TTY,STAT,TIME,COMMAND");
        else
            ps_preset("pid,tname,time,ucmd", "PID,TTY,TIME,CMD");
    }
    {
        size_t n;
        char *s = readfile("/proc/sys/kernel/pid_max", &n), *t;
        if (s) {
            ps_pidw = (int)strspn(s, "0123456789");
            free(s);
        }
        if (ps_pidw < 5)
            ps_pidw = 5;
        s = readfile("/proc/stat", &n);
        ps_boot = s && (t = strstr(s, "\nbtime ")) != 0 ? atoll(t + 7) : 0;
        free(s);
        s = readfile("/proc/meminfo", &n);
        ps_memtotal = s && (t = strstr(s, "MemTotal:")) != 0 ? atoll(t + 9) * 1024 : 0;
        free(s);
    }
    if (proc_read((int)getpid(), &self) < 0)
        memset(&self, 0, sizeof self), self.uid = (unsigned)geteuid();
    all_p = all_pids(&np);
    qsort(all_p, np, sizeof *all_p, cmp_int);
    rows = xmalloc((np + 1) * sizeof *rows);
    for (j = 0; j < np; j++) {
        Proc p;
        int take;
        if (proc_read(all_p[j], &p) < 0)
            continue;
        if (pids.n || users.n || ppids.n || nnames) {
            take = (pids.n && ps_in(&pids, p.pid)) || (users.n && ps_in(&users, (int)p.uid)) || (ppids.n && ps_in(&ppids, p.ppid));
            for (k = 0; k < nnames && !take; k++)
                take = !strcmp(names[k], p.comm);
        } else if (all || (with_tty && own_all))
            take = 1;
        else if (with_tty)
            take = p.tty != 0;
        else if (own_all)
            take = p.uid == self.uid;
        else if (bsd) /* (ps u, ps w: mine, on any terminal) */
            take = p.uid == self.uid && p.tty != 0;
        else
            take = p.uid == self.uid && p.tty == self.tty;
        if (take && not_leaders && p.sid == p.pid && !(pids.n || users.n || ppids.n || nnames))
            take = 0;
        if (take)
            rows[nrows++] = p;
        else
            free(p.args);
    }
    if (ps_nsort)
        qsort(rows, nrows, sizeof *rows, ps_cmp);
    if (!cols && !wide && isatty(1)) {
        struct winsize ws;
        cols = ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col ? ws.ws_col : 80;
    }
    if (wide)
        cols = 0;
    for (k = 0; k < ps_ncols && headers; k++)
        if (*ps_cols[k].head)
            break;
    if (headers && k < ps_ncols) {
        line.n = 0;
        for (k = 0; k < ps_ncols; k++) {
            const PsField *f = ps_cols[k].f;
            int w = ps_cols[k].width ? ps_cols[k].width : f->width < 0 ? ps_pidw : f->width, hl = (int)strlen(ps_cols[k].head), pad;
            if (k)
                bputc(&line, ' ');
            if (f->left) {
                bputs(&line, ps_cols[k].head);
                if (k < ps_ncols - 1)
                    for (pad = hl; pad < w; pad++)
                        bputc(&line, ' ');
            } else {
                for (pad = hl; pad < w; pad++)
                    bputc(&line, ' ');
                bputs(&line, ps_cols[k].head);
            }
        }
        if (cols && line.n > (size_t)cols)
            line.n = (size_t)cols;
        fwrite(line.s, 1, line.n, stdout);
        putchar('\n');
    }
    for (j = 0; j < nrows; j++) {
        Buf v = { 0 };
        line.n = 0;
        for (k = 0; k < ps_ncols; k++) {
            const PsField *f = ps_cols[k].f;
            int w = ps_cols[k].width ? ps_cols[k].width : f->width < 0 ? ps_pidw : f->width, pad, last = k == ps_ncols - 1;
            v.n = 0;
            ps_value(&rows[j], f, w, &v);
            if (k)
                bputc(&line, ' ');
            if (f->left) {
                if (!last && (f->id == F_COMM || f->id == F_ARGS) && v.n > (size_t)w)
                    v.n = (size_t)w;
                bput(&line, v.s ? v.s : "", v.n);
                if (!last)
                    for (pad = (int)v.n; pad < w; pad++)
                        bputc(&line, ' ');
            } else {
                for (pad = (int)v.n; pad < w; pad++)
                    bputc(&line, ' ');
                bput(&line, v.s ? v.s : "", v.n);
            }
        }
        free(v.s);
        if (cols && line.n > (size_t)cols)
            line.n = (size_t)cols;
        fwrite(line.s, 1, line.n, stdout);
        putchar('\n');
        free(rows[j].args);
    }
    free(rows);
    free(all_p);
    free(line.s);
    /* (as procps: nothing chosen by a list is a failure) */
    return nrows ? 0 : 1;
}

/* a signal named as pkill takes it (-9, -KILL, -SIGKILL, -kill), or -1 */
static int sig_by_name(const char *s)
{
    int i;
    char up[16];
    if (isdigit((unsigned char)*s)) {
        char *e;
        long v = strtol(s, &e, 10);
        return *e || v < 0 || v > 64 ? -1 : (int)v;
    }
    for (i = 0; s[i] && i < 15; i++)
        up[i] = (char)toupper((unsigned char)s[i]);
    up[i] = 0;
    s = !strncmp(up, "SIG", 3) ? up + 3 : up;
    for (i = 0; sigs[i].name; i++)
        if (!strcmp(s, sigs[i].name))
            return sigs[i].sig;
    return -1;
}

/* pgrep / pkill: the processes whose name (-f: command line) matches PATTERN (ERE; -x: all of it), of the parents -P PPID,...
   (PATTERN may then be left out). pkill sends them SIGNAL (-SIGNAL first, or --signal SIGNAL; TERM by default), -e names
   each. Neither matches itself. */
int pgrep_main(int argc, char **argv)
{
    int i = 1, exact = 0, full = 0, list = 0, listfull = 0, newest = 0, oldest = 0, found = 0, self = getpid(), ic = 0, echo = 0;
    int best = -1, kill_mode, sig = SIGTERM, nppid = 0, *ppids = 0, k;
    unsigned long long bstart = 0;
    const char *delim = "\n", *pat = 0, *me = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    regex_t re;
    size_t np, j;
    int *pids;
    kill_mode = !strcmp(me, "pkill");
    if (kill_mode && argc > 1 && argv[1][0] == '-' && sig_by_name(argv[1] + 1) >= 0)
        sig = sig_by_name(argv[i++] + 1);
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            if (pat)
                die("only one pattern");
            pat = a;
            continue;
        }
        if (!strcmp(a, "-P") || !strcmp(a, "-d") || !strcmp(a, "--signal") || !strncmp(a, "-P", 2)) {
            const char *v = a[1] == 'P' && a[2] ? a + 2 : i + 1 < argc ? argv[++i] : 0;
            if (!v)
                die("option %s needs an argument", a);
            if (a[1] == 'P') {
                char *c = xstrdup(v), *t;
                for (t = strtok(c, ","); t; t = strtok(0, ",")) {
                    ppids = xrealloc(ppids, (size_t)(nppid + 1) * sizeof *ppids);
                    ppids[nppid++] = atoi(t);
                }
                free(c);
            } else if (a[1] == 'd')
                delim = v;
            else if ((sig = sig_by_name(v)) < 0)
                die("unknown signal '%s'", v);
            continue;
        }
        if (!strcmp(a, "--exact") || !strcmp(a, "--full")) {
            if (a[2] == 'e') exact = 1; else full = 1;
            continue;
        }
        for (a++; *a; a++)
            switch (*a) {
            case 'x': exact = 1; break;
            case 'f': full = 1; break;
            case 'l': list = 1; break;
            case 'a': listfull = 1; break;
            case 'n': newest = 1; break;
            case 'o': oldest = 1; break;
            case 'i': ic = 1; break;
            case 'e': echo = 1; break;
            default: die("invalid option -- '%c'", *a);
            }
    }
    if (!pat && !nppid)
        die(kill_mode ? "usage: pkill [-SIGNAL] [-x] [-f] [-n] [-o] [-e] [-P PPID,...] [PATTERN]"
                      : "usage: pgrep [-x] [-f] [-l] [-a] [-n] [-o] [-d DELIM] [-P PPID,...] [PATTERN]");
    if (pat) {
        Buf b = {0};
        if (exact)
            bputc(&b, '^'), bputc(&b, '(');
        bputs(&b, pat);
        if (exact)
            bputc(&b, ')'), bputc(&b, '$');
        if (regcomp(&re, bstr(&b), REG_EXTENDED | REG_NOSUB | (ic ? REG_ICASE : 0)))
            die("invalid pattern '%s'", pat);
        free(b.s);
    }
    pids = all_pids(&np);
    qsort(pids, np, sizeof *pids, cmp_int);
    for (j = 0; j < np; j++) {
        Proc p;
        int ok = 1;
        if (pids[j] == self || proc_read(pids[j], &p) < 0)
            continue;
        if (nppid) {
            for (ok = 0, k = 0; k < nppid; k++)
                ok |= p.ppid == ppids[k];
        }
        if (ok && pat) {
            /* the name: the kernel's 15 characters, or, when those are the start of the program's own name, all of that */
            const char *nm = p.comm, *sp = strchr(p.args, ' '), *base;
            char longname[256];
            size_t al = sp ? (size_t)(sp - p.args) : strlen(p.args);
            for (base = p.args + al; base > p.args && base[-1] != '/'; base--) {}
            if (!full && strlen(p.comm) == 15 && (size_t)(p.args + al - base) > 15 && (size_t)(p.args + al - base) < sizeof longname &&
                !strncmp(base, p.comm, 15)) {
                memcpy(longname, base, (size_t)(p.args + al - base));
                longname[p.args + al - base] = 0;
                nm = longname;
            }
            ok = !regexec(&re, full ? p.args : nm, 0, 0, 0);
        }
        if (ok) {
            if (newest || oldest) {
                if (best < 0 || (newest ? p.start >= bstart : p.start < bstart))
                    best = p.pid, bstart = p.start;
            } else if (kill_mode) {
                if (kill(p.pid, sig) == 0) {
                    found = 1;
                    if (echo)
                        printf("%s killed (pid %d)\n", p.comm, p.pid);
                } else
                    warn("killing pid %d failed: %s", p.pid, strerror(errno));
            } else {
                if (found)
                    fputs(delim, stdout);
                if (listfull)
                    printf("%d %s", p.pid, p.args);
                else if (list)
                    printf("%d %s", p.pid, p.comm);
                else
                    printf("%d", p.pid);
                found = 1;
            }
        }
        free(p.args);
    }
    if (best >= 0) {
        if (kill_mode) {
            if (kill(best, sig) == 0) {
                found = 1;
                if (echo)
                    printf("killed (pid %d)\n", best);
            }
        } else {
            printf("%d", best);
            found = 1;
        }
    }
    if (found && !kill_mode)
        printf("\n");
    if (pat)
        regfree(&re);
    free(pids);
    free(ppids);
    return found ? 0 : 1;
}

/* lslocks [-n] [-u] [-o COL,...] [-p PID]: the file locks of /proc/locks, the path found from the holder's open files
   (/proc/PID/fd; a lock whose holder cannot be read has an empty path). Columns COMMAND PID TYPE SIZE MODE M START END PATH;
   ufsm's run_suite asks lslocks -n -o PID,MODE,PATH to name a GPU lock's holder. */
static void lock_path(int pid, unsigned long long ino, char *out, size_t n)
{
    char d[64], p[PATH_MAX], q[PATH_MAX];
    DIR *dp;
    struct dirent *e;
    struct stat s;
    out[0] = 0;
    snprintf(d, sizeof d, "/proc/%d/fd", pid);
    if (!(dp = opendir(d)))
        return;
    while ((e = readdir(dp)) != 0) {
        long k;
        if (e->d_name[0] == '.')
            continue;
        snprintf(p, sizeof p, "%s/%s", d, e->d_name);
        if (stat(p, &s) < 0 || (unsigned long long)s.st_ino != ino)
            continue;
        k = readlink(p, q, sizeof q - 1);
        if (k > 0) {
            q[k] = 0;
            snprintf(out, n, "%s", q);
            break;
        }
    }
    closedir(dp);
}

int lslocks_main(int argc, char **argv)
{
    static const char *const all[] = {"COMMAND", "PID", "TYPE", "SIZE", "MODE", "M", "START", "END", "PATH", 0};
    int i, k, nc = 0, head = 1, only = -1, cols[16];
    FILE *f;
    Buf b = {0};
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-n") || !strcmp(a, "--noheadings"))
            head = 0;
        else if (!strcmp(a, "-u") || !strcmp(a, "--notruncate") || !strcmp(a, "-r") || !strcmp(a, "--raw"))
            ;
        else if (!strcmp(a, "-p") || !strcmp(a, "--pid")) {
            if (++i >= argc)
                die("-p needs a PID");
            only = atoi(argv[i]);
        } else if (!strcmp(a, "-o") || !strncmp(a, "--output=", 9)) {
            char *c = xstrdup(a[1] == 'o' ? (++i < argc ? argv[i] : "") : a + 9), *t;
            for (t = strtok(c, ","); t && nc < 16; t = strtok(0, ",")) {
                char up[16];
                for (k = 0; t[k] && k < 15; k++)
                    up[k] = (char)toupper((unsigned char)t[k]);
                up[k] = 0;
                for (k = 0; all[k] && strcmp(all[k], up); k++)
                    ;
                if (!all[k])
                    die("unknown column: %s", t);
                cols[nc++] = k;
            }
            free(c);
        } else
            die("invalid option '%s'", a);
    }
    if (!nc)
        for (; all[nc]; nc++)
            cols[nc] = nc;
    if (!(f = fopen("/proc/locks", "r")))
        die("/proc/locks: %s", strerror(errno));
    if (head) {
        for (k = 0; k < nc; k++)
            printf(k ? " %s" : "%s", all[cols[k]]);
        printf("\n");
    }
    while (readline(f, &b)) {
        /* "1: FLOCK  ADVISORY  WRITE 12345 08:02:1234567 0 EOF" ("->" lines are waiters: skipped) */
        char type[16], adv[16], mode[16], devino[64], start[32], end[32], path[PATH_MAX], comm[64] = "", *ln = bstr(&b);
        int pid;
        unsigned long long ino = 0;
        char *c;
        if (strstr(ln, "->") || sscanf(ln, "%*s %15s %15s %15s %d %63s %31s %31s", type, adv, mode, &pid, devino, start, end) != 7) {
            b.n = 0;
            continue;
        }
        b.n = 0;
        if (only >= 0 && pid != only)
            continue;
        if ((c = strrchr(devino, ':')) != 0)
            ino = strtoull(c + 1, 0, 10);
        {
            char p[64];
            size_t n;
            char *s;
            snprintf(p, sizeof p, "/proc/%d/comm", pid);
            if ((s = readfile(p, &n)) != 0) {
                while (n && s[n - 1] == '\n')
                    s[--n] = 0;
                snprintf(comm, sizeof comm, "%s", s);
                free(s);
            }
        }
        lock_path(pid, ino, path, sizeof path);
        for (k = 0; k < nc; k++) {
            if (k)
                putchar(' ');
            switch (cols[k]) {
            case 0: printf("%s", comm); break;
            case 1: printf("%d", pid); break;
            case 2: printf("%s", type); break;
            case 3: printf("-"); break;
            case 4: printf("%s", mode); break;
            case 5: printf("%d", !strcmp(adv, "MANDATORY")); break;
            case 6: printf("%s", start); break;
            case 7: printf("%s", !strcmp(end, "EOF") ? "0" : end); break;
            default: printf("%s", path); break;
            }
        }
        putchar('\n');
    }
    free(b.s);
    fclose(f);
    return 0;
}

/* ---- top, uptime, lscpu, pidof, killall: /proc again ---- */
static int ncpu_online(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}
static double uptime_s(void)
{
    char *t = readfile("/proc/uptime", 0);
    double v = t ? atof(t) : 0;
    free(t);
    return v;
}
static void uptime_line(char *out, size_t n)
{
    time_t now = time(0);
    struct tm *tm = localtime(&now);
    long up = (long)uptime_s(), days = up / 86400, hours = up / 3600 % 24, mins = up / 60 % 60;
    char *l = readfile("/proc/loadavg", 0), dur[64];
    double a = 0, b = 0, c = 0;
    if (l)
        sscanf(l, "%lf %lf %lf", &a, &b, &c);
    free(l);
    if (days)
        snprintf(dur, sizeof dur, "%ld day%s, %2ld:%02ld", days, days == 1 ? "" : "s", hours, mins);
    else if (hours)
        snprintf(dur, sizeof dur, "%2ld:%02ld", hours, mins);
    else
        snprintf(dur, sizeof dur, "%ld min", mins);
    snprintf(out, n, "%02d:%02d:%02d up %s,  load average: %.2f, %.2f, %.2f", tm->tm_hour, tm->tm_min, tm->tm_sec, dur, a, b, c);
}
int uptime_main(int argc, char **argv)
{
    char line[256];
    if (argc > 1 && (!strcmp(argv[1], "-s") || !strcmp(argv[1], "--since"))) {
        time_t t = time(0) - (time_t)uptime_s();
        strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S", localtime(&t));
        puts(line);
        return 0;
    }
    if (argc > 1 && (!strcmp(argv[1], "-p") || !strcmp(argv[1], "--pretty"))) {
        long up = (long)uptime_s();
        printf("up %ld days, %ld hours, %ld minutes\n", up / 86400, up / 3600 % 24, up / 60 % 60);
        return 0;
    }
    uptime_line(line, sizeof line);
    printf(" %s\n", line);
    return 0;
}

static long long mem_kb(const char *text, const char *key)
{
    const char *p = text;
    size_t n = strlen(key);
    while (p && *p) {
        if (!strncmp(p, key, n) && p[n] == ':')
            return atoll(p + n + 1);
        p = strchr(p, '\n');
        if (p)
            p++;
    }
    return 0;
}
typedef struct TopRow {
    Proc p;
    unsigned long long ticks, before;
    double cpu;
    unsigned uid;
} TopRow;
static int top_by_mem;
static int top_cmp(const void *a, const void *b)
{
    const TopRow *x = a, *y = b;
    if (top_by_mem && x->p.rss != y->p.rss)
        return x->p.rss < y->p.rss ? 1 : -1;
    if (x->cpu != y->cpu)
        return x->cpu < y->cpu ? 1 : -1;
    return x->p.pid < y->p.pid ? -1 : x->p.pid > y->p.pid;
}
static void cpu_times(unsigned long long *v)
{
    char *t = readfile("/proc/stat", 0), *p = t;
    int i;
    memset(v, 0, 8 * sizeof *v);
    if (t && !strncmp(t, "cpu ", 4))
        for (i = 0, p += 4; i < 8; i++)
            v[i] = strtoull(p, &p, 10);
    free(t);
}
static const char *user_of(unsigned uid)
{
    static unsigned last = (unsigned)-1;
    static char name[32];
    struct passwd *pw;
    if (uid == last)
        return name;
    pw = getpwuid((uid_t)uid);
    if (pw)
        snprintf(name, sizeof name, "%s", pw->pw_name);
    else
        snprintf(name, sizeof name, "%u", uid);
    last = uid;
    return name;
}
/* top [-b] [-n TIMES] [-d SECONDS] [-o %MEM] [-p PID]: the processes that use the processor most, again every 2 seconds;
   at a terminal q leaves, M sorts by memory, P by processor; -b writes plain text (for a file or a pipe), -n 1 once */
int top_main(int argc, char **argv)
{
    int i, batch = !isatty(1), times = -1, raw = 0, only = 0, iter;
    double delay = 2;
    struct termios orig;
    TopRow *prev = 0;
    size_t nprev = 0;
    unsigned long long c0[8], c1[8];
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-b"))
            batch = 1;
        else if (!strncmp(a, "-n", 2))
            times = atoi(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "1");
        else if (!strncmp(a, "-d", 2))
            delay = atof(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "2");
        else if (!strncmp(a, "-p", 2))
            only = atoi(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "0");
        else if (!strncmp(a, "-o", 2))
            top_by_mem = strstr(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "", "MEM") != 0;
        else if (!strcmp(a, "-bn1") || !strcmp(a, "-bn") )
            batch = 1, times = a[3] ? atoi(a + 3) : i + 1 < argc ? atoi(argv[++i]) : 1;
        else if (strcmp(a, "-c") && strcmp(a, "-H") && strcmp(a, "-i"))
            die("unknown option %s (-b, -n TIMES, -d SECONDS, -o %%MEM, -p PID are here)", a);
    }
    if (delay < 0.1)
        delay = 0.1;
    if (!batch && tcgetattr(0, &orig) == 0) {
        struct termios t = orig;
        t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
        t.c_cc[VMIN] = 0, t.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &t);
        raw = 1;
        fputs("\033[?1049h\033[?25l", stdout);
    }
    cpu_times(c0);
    for (iter = 0; times < 0 || iter <= times; iter++) {
        size_t n, np = 0, k, j;
        int *pids = all_pids(&n), rows = 24, cols = batch ? 512 : 80, running = 0, shown;
        TopRow *cur = xmalloc((n + 1) * sizeof *cur);
        char head[256], *mi;
        double dt, total;
        struct winsize w;
        long long mt, mf, ma, mc;
        qsort(pids, n, sizeof *pids, cmp_int);
        for (k = 0; k < n; k++) {
            struct stat st;
            char path[64];
            if (only && pids[k] != only)
                continue;
            if (proc_read(pids[k], &cur[np].p) < 0)
                continue;
            snprintf(path, sizeof path, "/proc/%d", pids[k]);
            cur[np].uid = stat(path, &st) == 0 ? (unsigned)st.st_uid : 0;
            cur[np].ticks = cur[np].p.utime + cur[np].p.stime;
            cur[np].before = cur[np].ticks;
            cur[np].cpu = 0;
            for (j = 0; j < nprev; j++)
                if (prev[j].p.pid == pids[k] && prev[j].p.start == cur[np].p.start) {
                    cur[np].before = prev[j].ticks;
                    break;
                }
            if (cur[np].p.state == 'R')
                running++;
            np++;
        }
        free(pids);
        cpu_times(c1);
        for (total = 0, k = 0; k < 8; k++)
            total += (double)(c1[k] - c0[k]);
        dt = total / (double)ncpu_online();
        for (k = 0; k < np; k++)
            cur[k].cpu = dt > 0 ? (double)(cur[k].ticks - cur[k].before) * 100.0 / dt : 0;
        if (iter == 0) {
            /* (nothing to compare with yet: a short first look, not shown) */
            struct timeval tv;
            tv.tv_sec = 0, tv.tv_usec = 300000;
            select(0, 0, 0, 0, &tv);
            for (k = 0; k < nprev; k++)
                free(prev[k].p.args);
            free(prev);
            prev = cur, nprev = np;
            continue;
        }
        qsort(cur, np, sizeof *cur, top_cmp);
        if (!batch && ioctl(1, TIOCGWINSZ, &w) == 0 && w.ws_row > 8)
            rows = w.ws_row, cols = w.ws_col;
        uptime_line(head, sizeof head);
        mi = readfile("/proc/meminfo", 0);
        mt = mem_kb(mi ? mi : "", "MemTotal"), mf = mem_kb(mi ? mi : "", "MemFree"), ma = mem_kb(mi ? mi : "", "MemAvailable");
        mc = mem_kb(mi ? mi : "", "Cached") + mem_kb(mi ? mi : "", "Buffers") + mem_kb(mi ? mi : "", "SReclaimable");
        free(mi);
        if (!batch)
            fputs("\033[H\033[J", stdout);
        printf("top - %s\n", head);
        printf("Tasks: %lu total, %d running\n", (unsigned long)np, running);
        if (total > 0)
            printf("%%Cpu(s): %5.1f us, %5.1f sy, %5.1f ni, %5.1f id, %5.1f wa\n", (double)(c1[0] - c0[0]) * 100 / total,
                   (double)(c1[2] - c0[2]) * 100 / total, (double)(c1[1] - c0[1]) * 100 / total, (double)(c1[3] - c0[3]) * 100 / total,
                   (double)(c1[4] - c0[4]) * 100 / total);
        printf("MiB Mem : %9.1f total, %9.1f free, %9.1f used, %9.1f buff/cache, %9.1f avail\n\n", (double)mt / 1024, (double)mf / 1024,
               (double)(mt - mf - mc) / 1024, (double)mc / 1024, (double)ma / 1024);
        printf("%s%7s %-8s %3s %9s %9s S %5s %5s %9s COMMAND%s\n", batch ? "" : "\033[7m", "PID", "USER", "NI", "VIRT", "RES", "%CPU", "%MEM", "TIME+",
               batch ? "" : "\033[K\033[m");
        shown = batch ? (int)np : rows - 7;
        for (k = 0; k < np && (int)k < shown; k++) {
            Proc *p = &cur[k].p;
            unsigned long long t = cur[k].ticks * 100 / (unsigned long long)clk_tck();
            char line[640];
            int len = snprintf(line, sizeof line, "%7d %-8.8s %3d %9llu %9llu %c %5.1f %5.1f %3llu:%02llu.%02llu %s", p->pid, user_of(cur[k].uid),
                               p->nice, p->vsz / 1024, p->rss / 1024, p->state, cur[k].cpu, mt ? (double)p->rss * 100 / 1024 / (double)mt : 0,
                               t / 6000, t / 100 % 60, t % 100, p->args);
            if (len > cols)
                line[cols] = 0;
            puts(line);
        }
        fflush(stdout);
        memcpy(c0, c1, sizeof c0);
        for (k = 0; k < nprev; k++)
            free(prev[k].p.args);
        free(prev);
        prev = cur, nprev = np;
        if (times >= 0 && iter >= times)
            break;
        {
            /* until the next look: a key may come */
            struct pollfd pf;
            int ms = (int)(delay * 1000), c = 0;
            unsigned char ch;
            pf.fd = 0, pf.events = POLLIN, pf.revents = 0;
            if (raw) {
                if (poll(&pf, 1, ms) > 0 && read(0, &ch, 1) == 1)
                    c = ch;
            } else
                poll(0, 0, ms);
            if (c == 'q' || c == 3)
                break;
            if (c == 'M')
                top_by_mem = 1;
            if (c == 'P')
                top_by_mem = 0;
            if (batch)
                putchar('\n');
        }
    }
    if (raw) {
        fputs("\033[?25h\033[?1049l", stdout);
        tcsetattr(0, TCSANOW, &orig);
    }
    return 0;
}

/* lscpu: what /proc/cpuinfo says of the processors, as lscpu lays it out */
int lscpu_main(int argc, char **argv)
{
    char *t = readfile("/proc/cpuinfo", 0), *p, model[256] = "", vendor[64] = "", flags[8192] = "", mhz[32] = "", cache[64] = "";
    int ncpu = 0, cores = 0, siblings = 0, maxphys = -1;
    struct utsname u;
    (void)argc;
    (void)argv;
    if (!t)
        die("/proc/cpuinfo: %s", strerror(errno));
    for (p = t; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        char *colon = strchr(p, ':'), *eol = strchr(p, '\n');
        size_t vl;
        const char *v;
        if (!colon || (eol && colon > eol))
            continue;
        v = colon + 1 + (colon[1] == ' ');
        vl = eol ? (size_t)(eol - v) : strlen(v);
#define TAKE(dst) snprintf(dst, sizeof dst, "%.*s", (int)vl, v)
        if (!strncmp(p, "processor", 9))
            ncpu++;
        else if (!strncmp(p, "model name", 10) && !model[0])
            TAKE(model);
        else if (!strncmp(p, "vendor_id", 9) && !vendor[0])
            TAKE(vendor);
        else if ((!strncmp(p, "flags", 5) || !strncmp(p, "Features", 8)) && !flags[0])
            TAKE(flags);
        else if (!strncmp(p, "cpu MHz", 7) && !mhz[0])
            TAKE(mhz);
        else if (!strncmp(p, "cache size", 10) && !cache[0])
            TAKE(cache);
        else if (!strncmp(p, "cpu cores", 9))
            cores = atoi(v);
        else if (!strncmp(p, "siblings", 8))
            siblings = atoi(v);
        else if (!strncmp(p, "physical id", 11) && atoi(v) > maxphys)
            maxphys = atoi(v);
#undef TAKE
    }
    uname(&u);
    printf("%-24s%s\n", "Architecture:", u.machine);
    printf("%-24s%d\n", "CPU(s):", ncpu);
    printf("%-24s%d (what this process may use)\n", "On-line for this:", ncpu_online());
    if (vendor[0])
        printf("%-24s%s\n", "Vendor ID:", vendor);
    if (model[0])
        printf("%-24s%s\n", "Model name:", model);
    if (cores && siblings) {
        printf("%-24s%d\n", "Thread(s) per core:", siblings / cores);
        printf("%-24s%d\n", "Core(s) per socket:", cores);
        printf("%-24s%d\n", "Socket(s):", maxphys + 1 > 0 ? maxphys + 1 : 1);
    }
    if (mhz[0])
        printf("%-24s%s\n", "CPU MHz:", mhz);
    if (cache[0])
        printf("%-24s%s\n", "Cache size:", cache);
    if (flags[0])
        printf("%-24s%s\n", "Flags:", flags);
    free(t);
    return 0;
}

/* does the process bear this name: its command's name, or the last part of the program it was started as */
static int named(const Proc *p, const char *name)
{
    const char *a = p->args, *sp = strchr(a, ' '), *base;
    size_t n = sp ? (size_t)(sp - a) : strlen(a), bl;
    if (p->state == 'Z') /* (gone, only not yet waited for) */
        return 0;
    /* the kernel keeps 15 characters of a name: a longer one is known by the command line alone */
    if (strlen(name) < 15 ? !strcmp(p->comm, name) : !strncmp(p->comm, name, 15) && a[0] == '[')
        return 1;
    for (base = a + n; base > a && base[-1] != '/'; base--) {}
    bl = (size_t)(a + n - base);
    return bl == strlen(name) && !strncmp(base, name, bl);
}
/* pidof [-s] NAME...   killall [-SIGNAL | -s SIGNAL] [-q] [-v] NAME... */
int pidof_main(int argc, char **argv)
{
    int kill_them = !strcmp(argv[0], "killall"), i, sig = SIGTERM, single = 0, quiet = 0, verbose = 0, found = 0, first = 1, st = 0;
    size_t n, k;
    int *pids = all_pids(&n), me = (int)getpid();
    qsort(pids, n, sizeof *pids, cmp_int);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        int here = 0;
        if (a[0] == '-' && a[1]) {
            if (!kill_them) {
                if (!strcmp(a, "-s"))
                    single = 1;
                else if (strcmp(a, "-x") && strcmp(a, "-c"))
                    die("unknown option %s", a);
            } else if (!strcmp(a, "-q") || !strcmp(a, "--quiet"))
                quiet = 1;
            else if (!strcmp(a, "-v") || !strcmp(a, "--verbose"))
                verbose = 1;
            else if (!strcmp(a, "-l") || !strcmp(a, "--list")) {
                puts("HUP INT QUIT KILL TERM USR1 USR2 STOP CONT");
                return 0;
            } else {
                const char *sn = !strcmp(a, "-s") && i + 1 < argc ? argv[++i] : a + 1;
                if ((sig = sig_by_name(sn)) < 0)
                    die("%s: not a signal", sn);
            }
            continue;
        }
        for (k = n; k-- > 0;) {
            Proc p;
            if (pids[k] == me || proc_read(pids[k], &p) < 0)
                continue;
            if (named(&p, a)) {
                here = found = 1;
                if (kill_them) {
                    if (kill(p.pid, sig) < 0) {
                        warn("%s(%d): %s", a, p.pid, strerror(errno));
                        st = 1;
                    } else if (verbose)
                        printf("Killed %s(%d) with signal %d\n", a, p.pid, sig);
                } else if (!single || first) {
                    printf(first ? "%d" : " %d", p.pid);
                    first = 0;
                }
            }
            free(p.args);
        }
        if (kill_them && !here && !quiet)
            warn("%s: no process found", a);
        if (kill_them && !here)
            st = 1;
    }
    if (!kill_them && found)
        putchar('\n');
    return kill_them ? st : !found;
}
#else
int top_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("top"); }
int uptime_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("uptime"); }
int lscpu_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("lscpu"); }
int pidof_main(int argc, char **argv) { (void)argc; (void)argv; return not_here(argv[0]); }
int df_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("df"); }
int ps_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("ps"); }
int pgrep_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("pgrep"); }
int lslocks_main(int argc, char **argv) { (void)argc; (void)argv; return not_here("lslocks"); }
#endif

/* ---- MD5 (RFC 1321) ---- */
static void md5_block(unsigned int *h, const unsigned char *p)
{
    static const unsigned int k[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
    static const unsigned char r[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20,
                                        5, 9, 14, 20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    unsigned int w[16], a = h[0], b = h[1], c = h[2], d = h[3], f, t;
    int i, g;
    for (i = 0; i < 16; i++)
        w[i] = (unsigned)p[i * 4] | (unsigned)p[i * 4 + 1] << 8 | (unsigned)p[i * 4 + 2] << 16 | (unsigned)p[i * 4 + 3] << 24;
    for (i = 0; i < 64; i++) {
        if (i < 16)
            f = (b & c) | (~b & d), g = i;
        else if (i < 32)
            f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
        else if (i < 48)
            f = b ^ c ^ d, g = (3 * i + 5) % 16;
        else
            f = c ^ (b | ~d), g = (7 * i) % 16;
        f &= 0xffffffffu;
        t = d;
        d = c;
        c = b;
        f = (a + f + k[i] + w[g]) & 0xffffffffu;
        b = (b + (((f << r[i]) | (f >> (32 - r[i]))) & 0xffffffffu)) & 0xffffffffu;
        a = t;
    }
    h[0] = (h[0] + a) & 0xffffffffu;
    h[1] = (h[1] + b) & 0xffffffffu;
    h[2] = (h[2] + c) & 0xffffffffu;
    h[3] = (h[3] + d) & 0xffffffffu;
}

static int md5_file(const char *name)
{
    unsigned int h[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    unsigned char buf[64];
    FILE *f = strcmp(name, "-") ? fopen(name, "rb") : stdin;
    size_t n, fill = 0;
    unsigned long long len = 0, bits;
    int i;
    if (!f) {
        warn("%s: %s", name, strerror(errno));
        return 1;
    }
    while ((n = fread(buf + fill, 1, 64 - fill, f)) > 0) {
        fill += n;
        len += n;
        if (fill == 64) {
            md5_block(h, buf);
            fill = 0;
        }
    }
    if (f != stdin)
        fclose(f);
    bits = len * 8;
    buf[fill++] = 0x80;
    if (fill > 56) {
        memset(buf + fill, 0, 64 - fill);
        md5_block(h, buf);
        fill = 0;
    }
    memset(buf + fill, 0, 64 - fill);
    for (i = 0; i < 8; i++)
        buf[56 + i] = (unsigned char)(bits >> (8 * i));
    md5_block(h, buf);
    for (i = 0; i < 16; i++)
        printf("%02x", (h[i / 4] >> (8 * (i % 4))) & 0xffu);
    printf("  %s\n", name);
    return 0;
}

int md5sum_main(int argc, char **argv)
{
    int i = 1, st = 0;
    while (i < argc && argv[i][0] == '-' && argv[i][1])
        i++;
    if (i >= argc)
        return md5_file("-");
    for (; i < argc; i++)
        st |= md5_file(argv[i]);
    return st;
}
