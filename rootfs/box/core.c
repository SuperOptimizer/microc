/* The everyday file tools with the options people pass to the GNU ones:
   cat, head, tail (with -f and -F), basename, dirname, seq, stat, readlink, realpath. */
#include "box.h"
#include <grp.h>
#include <pwd.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>

static void fail1(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "%s: ", prog);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}
/* a count as head, tail and the like take it: 10, 2k, 1M, 1KB (1000), b (512) */
static long long count_of(const char *s)
{
    char *e;
    long long v = strtoll(s, &e, 10);
    if (e == s)
        fail1("invalid number: '%s'", s);
    switch (*e) {
    case 0: return v;
    case 'b': return v * 512;
    case 'k': case 'K': return e[1] == 'B' ? v * 1000 : v * 1024;
    case 'M': return e[1] == 'B' ? v * 1000000 : v * 1048576;
    case 'G': return e[1] == 'B' ? v * 1000000000 : v * 1073741824;
    }
    fail1("invalid number: '%s'", s);
    return 0;
}

/* ---- cat [-n] [-b] [-s] [-E] [-T] [-v] [-A] [-e] [-t] [FILE...] */
int cat_main(int argc, char **argv)
{
    int i, st = 0, number = 0, nonblank = 0, squeeze = 0, ends = 0, tabs = 0, vis = 0, nops = 0, only = 0, plain;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    long line = 0;
    int at_start = 1, blanks = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strcmp(a, "--number")) a = "-n";
        else if (!strcmp(a, "--number-nonblank")) a = "-b";
        else if (!strcmp(a, "--squeeze-blank")) a = "-s";
        else if (!strcmp(a, "--show-ends")) a = "-E";
        else if (!strcmp(a, "--show-tabs")) a = "-T";
        else if (!strcmp(a, "--show-nonprinting")) a = "-v";
        else if (!strcmp(a, "--show-all")) a = "-A";
        else if (!strcmp(a, "--help")) {
            puts("usage: cat [-nbsETvAetu] [FILE...]");
            return 0;
        } else if (a[1] == '-')
            fail1("unrecognized option '%s'", a);
        for (p = a + 1; *p; p++)
            switch (*p) {
            case 'n': number = 1; break;
            case 'b': nonblank = 1; break;
            case 's': squeeze = 1; break;
            case 'E': ends = 1; break;
            case 'T': tabs = 1; break;
            case 'v': vis = 1; break;
            case 'A': vis = ends = tabs = 1; break;
            case 'e': vis = ends = 1; break;
            case 't': vis = tabs = 1; break;
            case 'u': break;
            default: fail1("invalid option -- '%c'", *p);
            }
    }
    plain = !(number || nonblank || squeeze || ends || tabs || vis);
    if (!nops)
        ops[nops++] = (char *)"-";
    fflush(stdout);
    for (i = 0; i < nops; i++) {
        int fd = 0;
        struct stat s;
        if (strcmp(ops[i], "-") && (fd = open(ops[i], O_RDONLY)) < 0) {
            fflush(stdout);
            warn("%s: %s", ops[i], strerror(errno));
            st = 1;
            continue;
        }
        if (fstat(fd, &s) == 0 && S_ISDIR(s.st_mode)) {
            fflush(stdout);
            warn("%s: Is a directory", ops[i]);
            st = 1;
            if (fd)
                close(fd);
            continue;
        }
        if (plain) {
            char buf[65536];
            long n;
            while ((n = read(fd, buf, sizeof buf)) > 0) {
                long done = 0, w;
                while (done < n) {
                    if ((w = write(1, buf + done, (size_t)(n - done))) < 0) {
                        if (errno == EINTR)
                            continue;
                        return 1;
                    }
                    done += w;
                }
            }
            if (n < 0) {
                warn("%s: %s", ops[i], strerror(errno));
                st = 1;
            }
        } else {
            FILE *f = fd ? fdopen(fd, "r") : stdin;
            int c;
            while ((c = getc(f)) != EOF) {
                if (at_start) {
                    if (c == '\n') {
                        if (squeeze && ++blanks > 1)
                            continue;
                    } else
                        blanks = 0;
                    if (nonblank ? c != '\n' : number)
                        printf("%6ld\t", ++line);
                    at_start = 0;
                }
                if (c == '\n') {
                    if (ends)
                        putchar('$');
                    putchar('\n');
                    at_start = 1;
                } else if (c == '\t')
                    fputs(tabs ? "^I" : "\t", stdout);
                else if (vis) {
                    if (c >= 128) {
                        fputs("M-", stdout);
                        c -= 128;
                    }
                    if (c < 32)
                        putchar('^'), putchar(c + 64);
                    else if (c == 127)
                        fputs("^?", stdout);
                    else
                        putchar(c);
                } else
                    putchar(c);
            }
            if (fd)
                fclose(f);
            fd = 0;
        }
        if (fd)
            close(fd);
    }
    return st;
}

/* ---- head [-n [-]N] [-c [-]N] [-q] [-v] [FILE...] */
static int head_end = '\n'; /* what ends a line: 0 with -z */
static void head_all_but(FILE *f, long long n, int bytes)
{
    /* everything but the last n: what is read is held back until n more have come */
    if (bytes) {
        char *ring = xmalloc((size_t)n + 1);
        long long have = 0, at = 0;
        int c;
        while ((c = getc(f)) != EOF) {
            if (have == n) {
                putchar(ring[at]);
                ring[at] = (char)c;
                at = (at + 1) % n;
            } else
                ring[(at + have++) % n] = (char)c;
        }
        free(ring);
    } else {
        Buf *ring = xmalloc((size_t)(n + 1) * sizeof *ring);
        long long have = 0, at = 0, k;
        Buf cur;
        int c;
        memset(&cur, 0, sizeof cur);
        for (k = 0; k < n; k++)
            memset(&ring[k], 0, sizeof ring[k]);
        while ((c = getc(f)) != EOF) {
            bputc(&cur, c);
            if (c != head_end)
                continue;
            if (have == n) {
                fwrite(ring[at].s, 1, ring[at].n, stdout);
                free(ring[at].s);
                ring[at] = cur;
                at = (at + 1) % n;
            } else
                ring[(at + have++) % n] = cur;
            memset(&cur, 0, sizeof cur);
        }
        if (cur.n && have == n)
            fwrite(ring[at].s, 1, ring[at].n, stdout);
        free(ring);
    }
}
int head_main(int argc, char **argv)
{
    long long n = 10, k;
    int i, bytes = 0, st = 0, c, quiet = 0, verbose = 0, but = 0, nops = 0, only = 0, first = 1;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    head_end = '\n';
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = 0;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strncmp(a, "--lines", 7))
            v = a[7] == '=' ? a + 8 : i + 1 < argc ? argv[++i] : 0, bytes = 0;
        else if (!strncmp(a, "--bytes", 7))
            v = a[7] == '=' ? a + 8 : i + 1 < argc ? argv[++i] : 0, bytes = 1;
        else if (!strcmp(a, "--quiet") || !strcmp(a, "--silent"))
            quiet = 1;
        else if (!strcmp(a, "--verbose"))
            verbose = 1;
        else if (!strcmp(a, "--zero-terminated"))
            head_end = 0;
        else if (a[1] == '-')
            fail1("unrecognized option '%s'", a);
        else if (isdigit((unsigned char)a[1]))
            v = a + 1, bytes = 0;
        else {
            const char *p;
            for (p = a + 1; *p; p++) {
                if (*p == 'q')
                    quiet = 1;
                else if (*p == 'v')
                    verbose = 1;
                else if (*p == 'z')
                    head_end = 0;
                else if (*p == 'n' || *p == 'c') {
                    bytes = *p == 'c';
                    v = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                    if (!v)
                        fail1("option requires an argument -- '%c'", *p);
                    break;
                } else
                    fail1("invalid option -- '%c'", *p);
            }
        }
        if (v) {
            but = *v == '-';
            n = count_of(*v == '-' || *v == '+' ? v + 1 : v);
        } else if (!strncmp(a, "--lines", 7) || !strncmp(a, "--bytes", 7))
            fail1("option '%s' requires an argument", a);
    }
    if (!nops)
        ops[nops++] = (char *)"-";
    for (i = 0; i < nops; i++) {
        FILE *f = strcmp(ops[i], "-") ? fopen(ops[i], "r") : stdin;
        if (!f) {
            fflush(stdout);
            fprintf(stderr, "head: cannot open '%s' for reading: %s\n", ops[i], strerror(errno));
            st = 1;
            continue;
        }
        if ((nops > 1 && !quiet) || verbose) {
            printf("%s==> %s <==\n", first ? "" : "\n", strcmp(ops[i], "-") ? ops[i] : "standard input");
            first = 0;
        }
        if (but) {
            if (n == 0)
                while ((c = getc(f)) != EOF)
                    putchar(c);
            else
                head_all_but(f, n, bytes);
        } else {
            for (k = 0; k < n && (c = getc(f)) != EOF;) {
                putchar(c);
                if (bytes || c == head_end)
                    k++;
            }
            /* (what was read ahead and not shown goes back to who reads next from the same file: (head -1; cat) < f) */
            if (f == stdin) {
                long pos = ftell(f);
                if (pos >= 0)
                    lseek(0, pos, SEEK_SET);
            }
        }
        if (ferror(f)) {
            fflush(stdout);
            fprintf(stderr, "head: error reading '%s': %s\n", ops[i], strerror(errno));
            st = 1;
        }
        if (f != stdin)
            fclose(f);
        fflush(stdout);
    }
    return st;
}

/* ---- tail [-n [+]N] [-c [+]N] [-f] [-F] [-q] [-v] [-s SEC] [--pid=PID] [FILE...] */
typedef struct TailFile {
    const char *name;
    int fd;
    off_t pos;
    dev_t dev;
    ino_t ino;
} TailFile;

static int tail_end = '\n';
static void tail_out(const char *p, size_t n)
{
    fwrite(p, 1, n, stdout);
}
/* the end of what fd holds; where reading stopped is returned */
static int tail_one(int fd, long long n, int bytes, int from)
{
    struct stat s;
    char buf[65536];
    long r;
    if (from) { /* from the n-th on */
        long long k = n > 0 ? n - 1 : 0;
        if (bytes) {
            if (fstat(fd, &s) == 0 && S_ISREG(s.st_mode))
                lseek(fd, k < s.st_size ? (off_t)k : s.st_size, SEEK_SET), k = 0;
            while (k > 0 && (r = read(fd, buf, k < (long long)sizeof buf ? (size_t)k : sizeof buf)) > 0)
                k -= r;
        } else
            while (k > 0 && (r = read(fd, buf, 1)) > 0) /* (a byte at a time: the rest must stay unread) */
                if (buf[0] == tail_end)
                    k--;
        while ((r = read(fd, buf, sizeof buf)) > 0)
            tail_out(buf, (size_t)r);
        return r < 0 ? -1 : 0;
    }
    if (n == 0) {
        lseek(fd, 0, SEEK_END);
        return 0;
    }
    if (fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && s.st_size > 0 && lseek(fd, 0, SEEK_CUR) >= 0) {
        /* a file: backwards from its end, block by block, until there are enough lines */
        off_t end = s.st_size, at = end, start = lseek(fd, 0, SEEK_CUR);
        long long lines = 0;
        if (start > end)
            start = end;
        if (bytes)
            at = end - n > start ? end - (off_t)n : start;
        else {
            int first = 1;
            off_t found = -1;
            while (at > start && found < 0) {
                off_t lo = at - (off_t)sizeof buf > start ? at - (off_t)sizeof buf : start;
                long len = (long)(at - lo), j;
                if (pread(fd, buf, (size_t)len, lo) != len)
                    return -1;
                for (j = len - 1; j >= 0; j--) {
                    if (buf[j] != tail_end)
                        continue;
                    if (first && lo + j == end - 1) { /* the newline that ends the last line */
                        first = 0;
                        continue;
                    }
                    if (++lines == n) {
                        found = lo + j + 1;
                        break;
                    }
                }
                first = 0;
                at = lo;
            }
            at = found >= 0 ? found : start;
        }
        lseek(fd, at, SEEK_SET);
        while ((r = read(fd, buf, sizeof buf)) > 0)
            tail_out(buf, (size_t)r);
        return r < 0 ? -1 : 0;
    } else {
        /* a pipe: the last n are kept as it passes */
        size_t len = 0, cap = 1 << 16, keep;
        char *all = xmalloc(cap);
        while ((r = read(fd, buf, sizeof buf)) > 0) {
            if (len + (size_t)r > cap)
                all = xrealloc(all, cap = (cap + (size_t)r) * 2);
            memcpy(all + len, buf, (size_t)r);
            len += (size_t)r;
            if (bytes && len > (size_t)n + (1 << 20)) {
                memmove(all, all + len - (size_t)n, (size_t)n);
                len = (size_t)n;
            }
        }
        if (bytes)
            keep = len > (size_t)n ? len - (size_t)n : 0;
        else {
            long long lines = 0;
            keep = len;
            if (keep && all[keep - 1] == tail_end)
                keep--;
            while (keep > 0) {
                if (all[keep - 1] == tail_end && ++lines == n)
                    break;
                keep--;
            }
        }
        tail_out(all + keep, len - keep);
        free(all);
        return r < 0 ? -1 : 0;
    }
}
int tail_main(int argc, char **argv)
{
    long long n = 10;
    int i, bytes = 0, from = 0, st = 0, follow = 0, retry = 0, quiet = 0, verbose = 0, nops = 0, only = 0, first = 1, last_shown = -1, old_form = 0, plus_at = -1;
    long pid = 0;
    double interval = 1.0;
    char **ops = xmalloc((size_t)(argc + 2) * sizeof *ops);
    TailFile *tf;
    tail_end = '\n';
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = 0;
        if (only || (a[0] != '-' && !(a[0] == '+' && isdigit((unsigned char)a[1]) && !nops)) || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (a[0] == '+') { /* tail +3 */
            from = 1, bytes = 0, old_form = '+', plus_at = i;
            n = count_of(a + 1);
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strncmp(a, "--lines", 7))
            v = a[7] == '=' ? a + 8 : i + 1 < argc ? argv[++i] : "", bytes = 0;
        else if (!strncmp(a, "--bytes", 7))
            v = a[7] == '=' ? a + 8 : i + 1 < argc ? argv[++i] : "", bytes = 1;
        else if (!strncmp(a, "--follow", 8))
            follow = 1, retry = retry || !strcmp(a, "--follow=name");
        else if (!strcmp(a, "--retry"))
            retry = 1;
        else if (!strncmp(a, "--pid=", 6))
            pid = atol(a + 6);
        else if (!strncmp(a, "--sleep-interval=", 17))
            interval = atof(a + 17);
        else if (!strcmp(a, "--quiet") || !strcmp(a, "--silent"))
            quiet = 1;
        else if (!strcmp(a, "--verbose"))
            verbose = 1;
        else if (a[1] == '-')
            fail1("unrecognized option '%s'", a);
        else if (isdigit((unsigned char)a[1])) {
            /* tail -20, tail -20f */
            char *e;
            n = strtoll(a + 1, &e, 10);
            bytes = 0, from = 0, old_form = '-';
            for (; *e; e++)
                if (*e == 'f')
                    follow = 1;
                else if (*e == 'c')
                    bytes = 1;
                else if (*e != 'l')
                    fail1("invalid option -- '%c'", *e);
        } else {
            const char *p;
            for (p = a + 1; *p; p++) {
                if (*p == 'f') follow = 1;
                else if (*p == 'z') tail_end = 0;
                else if (*p == 'F') follow = retry = 1;
                else if (*p == 'q') quiet = 1;
                else if (*p == 'v') verbose = 1;
                else if (*p == 'n' || *p == 'c' || *p == 's') {
                    const char *val = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                    if (!val)
                        fail1("option requires an argument -- '%c'", *p);
                    if (*p == 's')
                        interval = atof(val);
                    else
                        bytes = *p == 'c', v = val;
                    break;
                } else
                    fail1("invalid option -- '%c'", *p);
            }
        }
        if (v) {
            from = *v == '+';
            n = count_of(*v == '+' || *v == '-' ? v + 1 : v);
        }
    }
    /* (the old forms are for one file only, as GNU tail has it: -3 a b is refused, +3 a b reads a file named +3) */
    if (old_form == '-' && nops > 1)
        fail1("option used in invalid context -- %lld", n);
    if (old_form == '+' && nops > 1) {
        for (i = nops; i > 0; i--)
            ops[i] = ops[i - 1];
        ops[0] = argv[plus_at];
        nops++;
        from = 0, n = 10;
    }
    if (!nops)
        ops[nops++] = (char *)"-";
    if (n == 0 && !from && !follow)
        return 0;
    tf = xmalloc((size_t)nops * sizeof *tf);
    for (i = 0; i < nops; i++) {
        struct stat s;
        tf[i].name = ops[i];
        tf[i].fd = strcmp(ops[i], "-") ? open(ops[i], O_RDONLY) : 0;
        tf[i].pos = 0, tf[i].dev = 0, tf[i].ino = 0;
        if (tf[i].fd < 0) {
            fflush(stdout);
            fprintf(stderr, "tail: cannot open '%s' for reading: %s\n", ops[i], strerror(errno));
            st = 1;
            continue;
        }
        if (fstat(tf[i].fd, &s) == 0 && S_ISDIR(s.st_mode)) {
            fflush(stdout);
            fprintf(stderr, "tail: error reading '%s': Is a directory\n", ops[i]);
            st = 1;
            close(tf[i].fd);
            tf[i].fd = -1;
            continue;
        }
        if ((nops > 1 && !quiet) || verbose) {
            printf("%s==> %s <==\n", first ? "" : "\n", strcmp(ops[i], "-") ? ops[i] : "standard input");
            first = 0;
            last_shown = i;
        }
        if (tail_one(tf[i].fd, n, bytes, from) < 0) {
            fflush(stdout);
            fprintf(stderr, "tail: error reading '%s': %s\n", ops[i], strerror(errno));
            st = 1;
        }
        fflush(stdout);
        if (fstat(tf[i].fd, &s) == 0)
            tf[i].dev = s.st_dev, tf[i].ino = s.st_ino;
        tf[i].pos = lseek(tf[i].fd, 0, SEEK_CUR);
        if (!follow && tf[i].fd > 0)
            close(tf[i].fd);
    }
    if (!follow)
        return st;
    /* following: what is added is shown as it comes; with -F a file that is replaced or appears later is opened anew */
    for (;;) {
        int any = 0, alive = 0;
        struct timespec ts;
        for (i = 0; i < nops; i++) {
            char buf[65536];
            long r;
            struct stat s;
            if (tf[i].fd < 0) {
                if (!retry || strcmp(tf[i].name, "-") == 0 || (tf[i].fd = open(tf[i].name, O_RDONLY)) < 0)
                    continue;
                fflush(stdout);
                fprintf(stderr, "tail: '%s' has appeared;  following new file\n", tf[i].name);
                if (fstat(tf[i].fd, &s) == 0)
                    tf[i].dev = s.st_dev, tf[i].ino = s.st_ino;
                tf[i].pos = 0;
            }
            alive = 1;
            if (fstat(tf[i].fd, &s) == 0 && S_ISREG(s.st_mode) && tf[i].pos >= 0 && s.st_size < tf[i].pos) {
                fflush(stdout);
                fprintf(stderr, "tail: %s: file truncated\n", tf[i].name);
                lseek(tf[i].fd, 0, SEEK_SET);
                tf[i].pos = 0;
            }
            while ((r = read(tf[i].fd, buf, sizeof buf)) > 0) {
                if (last_shown != i && ((nops > 1 && !quiet) || verbose)) {
                    printf("%s==> %s <==\n", first ? "" : "\n", tf[i].name);
                    first = 0;
                    last_shown = i;
                }
                tail_out(buf, (size_t)r);
                if (tf[i].pos >= 0)
                    tf[i].pos += r;
                any = 1;
                if (r < (long)sizeof buf)
                    break;
            }
            if (retry && strcmp(tf[i].name, "-")) {
                struct stat now;
                if (stat(tf[i].name, &now) < 0) {
                    fflush(stdout);
                    fprintf(stderr, "tail: '%s' has become inaccessible: %s\n", tf[i].name, strerror(errno));
                    close(tf[i].fd);
                    tf[i].fd = -1;
                } else if (now.st_dev != tf[i].dev || now.st_ino != tf[i].ino) {
                    int nfd = open(tf[i].name, O_RDONLY);
                    if (nfd >= 0) {
                        fflush(stdout);
                        fprintf(stderr, "tail: '%s' has been replaced;  following new file\n", tf[i].name);
                        close(tf[i].fd);
                        tf[i].fd = nfd;
                        tf[i].dev = now.st_dev, tf[i].ino = now.st_ino, tf[i].pos = 0;
                        any = 1;
                    }
                }
            }
        }
        if (fflush(stdout) != 0 || ferror(stdout))
            return 1;
        if (!alive && !retry)
            return 1;
        if (any)
            continue;
        if (pid && kill((pid_t)pid, 0) < 0 && errno == ESRCH)
            return st;
        ts.tv_sec = (time_t)interval;
        ts.tv_nsec = (long)((interval - (double)ts.tv_sec) * 1e9);
        nanosleep(&ts, 0);
    }
}

/* ---- basename NAME [SUFFIX] | basename -a [-s SUFFIX] [-z] NAME...        dirname [-z] NAME... */
static char *base_name(const char *path)
{
    char *s = xstrdup(path), *b;
    size_t n = strlen(s);
    while (n > 1 && s[n - 1] == '/')
        s[--n] = 0;
    b = strrchr(s, '/');
    return b && b[1] ? b + 1 : s;
}
int basename_main(int argc, char **argv)
{
    int i, multi = 0, end = '\n';
    const char *suffix = 0;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) { i++; break; }
        if (!strcmp(a, "-a") || !strcmp(a, "--multiple")) multi = 1;
        else if (!strcmp(a, "-z") || !strcmp(a, "--zero")) end = 0;
        else if (!strcmp(a, "-az") || !strcmp(a, "-za")) multi = 1, end = 0;
        else if (!strncmp(a, "--suffix=", 9)) suffix = a + 9, multi = 1;
        else if (!strncmp(a, "-s", 2)) {
            suffix = a[2] ? a + 2 : i + 1 < argc ? argv[++i] : 0;
            multi = 1;
            if (!suffix)
                fail1("option requires an argument -- 's'");
        } else
            fail1("invalid option -- '%c'", a[1]);
    }
    if (i >= argc)
        fail1("missing operand");
    if (!multi) {
        if (i + 2 < argc)
            fail1("extra operand '%s'", argv[i + 2]);
        suffix = i + 1 < argc ? argv[i + 1] : 0;
        argc = i + 1;
    }
    for (; i < argc; i++) {
        char *b = base_name(argv[i]);
        size_t n = strlen(b), k = suffix ? strlen(suffix) : 0;
        if (k && k < n && !strcmp(b + n - k, suffix))
            b[n - k] = 0;
        fputs(b, stdout);
        putchar(end);
    }
    return 0;
}
int dirname_main(int argc, char **argv)
{
    int i, end = '\n';
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        if (!strcmp(argv[i], "-z") || !strcmp(argv[i], "--zero")) end = 0;
        else
            fail1("invalid option -- '%c'", argv[i][1]);
    }
    if (i >= argc)
        fail1("missing operand");
    for (; i < argc; i++) {
        char *s = xstrdup(argv[i]);
        size_t n = strlen(s);
        while (n > 1 && s[n - 1] == '/')
            n--;
        while (n > 0 && s[n - 1] != '/')
            n--;
        while (n > 1 && s[n - 1] == '/')
            n--;
        if (!n)
            fputs(".", stdout);
        else
            fwrite(s, 1, n, stdout);
        putchar(end);
        free(s);
    }
    return 0;
}

/* ---- seq [-w] [-s SEP] [-f FORMAT] [FIRST [STEP]] LAST */
static int decimals_of(const char *s)
{
    const char *d = strchr(s, '.');
    if (strchr(s, 'e') || strchr(s, 'E'))
        return 0;
    return d ? (int)strlen(d + 1) : 0;
}
static int is_number(const char *s)
{
    char *e;
    if (!*s)
        return 0;
    strtod(s, &e);
    return !*e;
}
static long long seq_int(const char *s)
{
    const char *d = s + (*s == '-' || *s == '+');
    return strtoll(s, 0, d[0] == '0' && (d[1] | 32) == 'x' ? 16 : 10);
}
int seq_main(int argc, char **argv)
{
    int i, equal = 0, nops = 0, prec = 0, width = 0, all_int = 1;
    const char *sep = "\n", *fmt = 0, *ops[3];
    char one[128], f[32];
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] && !isdigit((unsigned char)a[1]) && a[1] != '.' && !nops) {
            if (!strcmp(a, "--")) {
                for (i++; i < argc && nops < 3; i++)
                    ops[nops++] = argv[i];
                break;
            }
            if (!strcmp(a, "-w") || !strcmp(a, "--equal-width")) equal = 1;
            else if (!strncmp(a, "--separator=", 12)) sep = a + 12;
            else if (!strncmp(a, "--format=", 9)) fmt = a + 9;
            else if (!strncmp(a, "-s", 2)) {
                if (!(sep = a[2] ? a + 2 : i + 1 < argc ? argv[++i] : 0))
                    fail1("option requires an argument -- 's'");
            } else if (!strncmp(a, "-f", 2)) {
                if (!(fmt = a[2] ? a + 2 : i + 1 < argc ? argv[++i] : 0))
                    fail1("option requires an argument -- 'f'");
            } else
                fail1("invalid option -- '%c'", a[1]);
            continue;
        }
        if (nops == 3)
            fail1("extra operand '%s'", a);
        ops[nops++] = a;
    }
    if (!nops)
        fail1("missing operand");
    for (i = 0; i < nops; i++) {
        if (!is_number(ops[i]))
            fail1("invalid floating point argument: '%s'", ops[i]);
        if (decimals_of(ops[i]) > prec && i < (nops == 3 ? 2 : 1))
            prec = decimals_of(ops[i]);
        if (strpbrk(ops[i], ".eEpPnN") && !(strpbrk(ops[i], "xX") && !strpbrk(ops[i], ".pP")))
            all_int = 0;
    }
    if (nops == 1 && decimals_of(ops[0]) && 0)
        prec = 0;
    if (all_int && !fmt) {
        long long first = nops > 1 ? seq_int(ops[0]) : 1, step = nops > 2 ? seq_int(ops[1]) : 1, last = seq_int(ops[nops - 1]), v;
        int started = 0;
        if (!step)
            fail1("invalid Zero increment value: '%s'", ops[1]);
        if (equal) {
            int w1 = snprintf(one, sizeof one, "%lld", first), w2;
            long long count = step > 0 ? (last - first) / step : (first - last) / -step;
            w2 = snprintf(one, sizeof one, "%lld", first + count * step);
            width = w1 > w2 ? w1 : w2;
        }
        for (v = first; step > 0 ? v <= last : v >= last; v += step) {
            if (started)
                fputs(sep, stdout);
            started = 1;
            if (width)
                printf(v < 0 ? "-%0*lld" : "%0*lld", v < 0 ? width - 1 : width, v < 0 ? -v : v);
            else
                printf("%lld", v);
        }
        if (started)
            putchar('\n');
        return 0;
    } else {
        double first = nops > 1 ? strtod(ops[0], 0) : 1, step = nops > 2 ? strtod(ops[1], 0) : 1, last = strtod(ops[nops - 1], 0), v;
        long long k, count;
        int started = 0;
        if (step == 0)
            fail1("invalid Zero increment value: '%s'", ops[1]);
        /* (the count from the numbers as written, so that 0.1 steps end where they should) */
        count = (long long)((last - first) / step + 1e-9);
        if ((step > 0 && first > last) || (step < 0 && first < last))
            count = -1;
        if (fmt) {
            /* one %e %f %g conversion, with what stands around it */
            const char *p = fmt;
            int n = 0;
            for (; *p; p++)
                if (*p == '%') {
                    if (p[1] == '%') { p++; continue; }
                    n++;
                    for (p++; *p && strchr("-+ #0123456789.'", *p); p++) {}
                    if (!*p || !strchr("eEfFgGaA", *p))
                        fail1("format '%s' has unknown %%%c directive", fmt, *p ? *p : ' ');
                }
            if (n != 1)
                fail1(n ? "format '%s' has too many %% directives" : "format '%s' has no %% directive", fmt);
        } else if (equal) {
            int w1 = snprintf(one, sizeof one, "%.*f", prec, first), w2 = snprintf(one, sizeof one, "%.*f", prec, first + (double)(count > 0 ? count : 0) * step);
            width = w1 > w2 ? w1 : w2;
            snprintf(f, sizeof f, "%%0%d.%df", width, prec);
        } else
            snprintf(f, sizeof f, "%%.%df", prec);
        for (k = 0; k <= count; k++) {
            v = first + (double)k * step;
            if (started)
                fputs(sep, stdout);
            started = 1;
            printf(fmt ? fmt : f, v);
        }
        if (started)
            putchar('\n');
        return 0;
    }
}

/* ---- readlink [-f|-e|-m] [-n] [-z] FILE...        realpath [-e|-m] [-s] [-q] [-z] [--relative-to=DIR] [--relative-base=DIR] FILE... */
/* how long the name of a drive is that begins a whole path: "C:" (2) in a Windows program, else there is none */
static size_t drive(const char *p)
{
#ifdef __mcc_windows__
    return isalpha((unsigned char)p[0]) && p[1] == ':' ? 2 : 0;
#else
    (void)p;
    return 0;
#endif
}
/* the path with no link, no . and no .. in it. mode: 'e' all of it must be there, 'f' all but the last part, 'm' none of it,
   's' as 'm' and links are not followed */
static char *canon(const char *path, int mode)
{
    Buf out, rest;
    char *work, cwd[4096];
    int links = 0;
    size_t at = 0, root = 0; /* (root: how much of out ".." cannot take away) */
    memset(&out, 0, sizeof out);
    memset(&rest, 0, sizeof rest);
    if (!*path) {
        errno = ENOENT;
        return 0;
    }
    if (drive(path)) {
        bput(&out, path, root = drive(path));
        path += root;
    } else if (path[0] != '/') {
        if (!getcwd(cwd, sizeof cwd))
            return 0;
        bputs(&out, cwd);
        root = drive(cwd);
        if (out.n == root + 1)
            out.n = root; /* "/" */
    }
    work = xstrdup(path);
    for (;;) {
        char *p = work + at, *e;
        struct stat s;
        size_t keep;
        while (*p == '/')
            p++;
        if (!*p)
            break;
        for (e = p; *e && *e != '/'; e++) {}
        at = (size_t)(e - work);
        if (e - p == 1 && p[0] == '.')
            continue;
        if (e - p == 2 && p[0] == '.' && p[1] == '.') {
            while (out.n > root && out.s[out.n - 1] != '/')
                out.n--;
            if (out.n > root)
                out.n--;
            continue;
        }
        keep = out.n;
        bputc(&out, '/');
        bput(&out, p, (size_t)(e - p));
        if (mode == 's')
            continue;
        if (lstat(bstr(&out), &s) < 0) {
            const char *q = e;
            while (*q == '/')
                q++;
            if (mode == 'm' || (mode == 'f' && !*q && errno == ENOENT))
                continue;
            free(work);
            free(out.s);
            return 0;
        }
        if (S_ISLNK(s.st_mode)) {
            char t[4096], *nw;
            long n = readlink(out.s, t, sizeof t - 1);
            if (n < 0 || ++links > 40) {
                if (n >= 0)
                    errno = ELOOP;
                free(work);
                free(out.s);
                return 0;
            }
            t[n] = 0;
            nw = xmalloc((size_t)n + strlen(e) + 2);
            sprintf(nw, "%s%s", t, e);
            free(work);
            work = nw;
            at = drive(t);
            out.n = t[0] == '/' ? (root = 0) : keep;
            if (at) {
                out.n = 0;
                bput(&out, t, root = at);
            }
        } else if (!S_ISDIR(s.st_mode) && *e && mode != 'm') {
            const char *q = e;
            while (*q == '/')
                q++;
            if (*q || mode == 'e' || mode == 'f') { /* a/file/ and a/file/x: not a directory */
                errno = ENOTDIR;
                free(work);
                free(out.s);
                return 0;
            }
        }
    }
    if (mode == 's' && *path && path[strlen(path) - 1] == '/' && out.n) {
        struct stat s;
        if (stat(bstr(&out), &s) == 0 && !S_ISDIR(s.st_mode)) {
            free(work);
            free(out.s);
            errno = ENOTDIR;
            return 0;
        }
    }
    free(work);
    if (out.n == root)
        bputc(&out, '/');
    return bstr(&out);
}
static char *relative_to(const char *path, const char *base)
{
    Buf b;
    size_t i = 0, last = 0;
    const char *p;
    memset(&b, 0, sizeof b);
    if (!strcmp(base, "/"))
        base = "";
    while (path[i] && path[i] == base[i]) {
        if (path[i] == '/')
            last = i;
        i++;
    }
    if ((!path[i] || path[i] == '/') && (!base[i] || base[i] == '/'))
        last = i;
    for (p = base + last; *p; p++)
        if (*p == '/')
            bputs(&b, b.n ? "/.." : "..");
    p = path + last;
    while (*p == '/')
        p++;
    if (*p) {
        if (b.n)
            bputc(&b, '/');
        bputs(&b, p);
    }
    if (!b.n)
        bputc(&b, '.');
    return bstr(&b);
}
int readlink_main(int argc, char **argv)
{
    int i, mode = 0, nl = 1, end = '\n', st = 0, nops = 0, only = 0, quiet = 0, is_real = !strcmp(prog, "realpath"), verbose = 0;
    const char *rel = 0, *relbase = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops), *relc = 0, *basec = 0;
    if (is_real)
        mode = 'f';
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strcmp(a, "--canonicalize")) mode = 'f';
        else if (!strcmp(a, "--canonicalize-existing")) mode = 'e';
        else if (!strcmp(a, "--canonicalize-missing")) mode = 'm';
        else if (!strcmp(a, "--no-newline")) nl = 0;
        else if (!strcmp(a, "--zero")) end = 0;
        else if (!strcmp(a, "--quiet") || !strcmp(a, "--silent")) quiet = 1;
        else if (!strcmp(a, "--verbose")) verbose = 1;
        else if (!strcmp(a, "--strip") || !strcmp(a, "--no-symlinks")) mode = 's';
        else if (!strncmp(a, "--relative-to=", 14)) rel = a + 14;
        else if (!strncmp(a, "--relative-base=", 16)) relbase = a + 16;
        else if (!strcmp(a, "--physical") || !strcmp(a, "--logical")) ;
        else if (a[1] == '-')
            fail1("unrecognized option '%s'", a);
        else
            for (p = a + 1; *p; p++)
                switch (*p) {
                case 'f': if (!is_real) mode = 'f'; break;
                case 'e': mode = 'e'; break;
                case 'm': mode = 'm'; break;
                case 'n': nl = 0; break;
                case 'z': end = 0; break;
                case 'q': quiet = 1; break;
                case 's': if (is_real) mode = 's'; else quiet = 1; break;
                case 'v': verbose = 1; break;
                case 'L': case 'P': break;
                default: fail1("invalid option -- '%c'", *p);
                }
    }
    if (!nops)
        fail1("missing operand");
    if (!nl && nops > 1 && !is_real)
        warn("ignoring --no-newline with multiple arguments");
    if (rel && !(relc = canon(rel, mode == 'e' ? 'e' : 'm')))
        fail1("%s: %s", rel, strerror(errno));
    if (relbase && !(basec = canon(relbase, mode == 'e' ? 'e' : 'm')))
        fail1("%s: %s", relbase, strerror(errno));
    if (basec && !relc)
        relc = basec;
    for (i = 0; i < nops; i++) {
        char buf[4096], *r = 0;
        if (mode) {
            if (!(r = canon(ops[i], mode))) {
                if (is_real ? !quiet : verbose) {
                    fflush(stdout);
                    fprintf(stderr, "%s: %s: %s\n", prog, ops[i], strerror(errno));
                }
                st = 1;
                continue;
            }
            if (relc) {
                size_t bl = basec ? strlen(basec) : 0;
                /* (with a base: relative only for what lies under it) */
                if (!basec || (!strncmp(r, basec, bl) && (!r[bl] || r[bl] == '/' || bl == 1)))
                    if (!basec || !strncmp(relc, basec, bl))
                        r = relative_to(r, relc);
            }
        } else {
            long n = readlink(ops[i], buf, sizeof buf - 1);
            if (n < 0) {
                if (verbose) {
                    fflush(stdout);
                    fprintf(stderr, "readlink: %s: %s\n", ops[i], strerror(errno));
                }
                st = 1;
                continue;
            }
            buf[n] = 0;
            r = buf;
        }
        fputs(r, stdout);
        if (nl || nops > 1 || is_real)
            putchar(end);
    }
    return st;
}

/* ---- stat [-L] [-f] [-t] [-c FORMAT | --printf=FORMAT] FILE... */
static const char *kind_text(const struct stat *s)
{
    mode_t m = s->st_mode;
    return S_ISREG(m) ? (s->st_size ? "regular file" : "regular empty file") : S_ISDIR(m) ? "directory" : S_ISLNK(m) ? "symbolic link" :
           S_ISCHR(m) ? "character special file" : S_ISBLK(m) ? "block special file" : S_ISFIFO(m) ? "fifo" : S_ISSOCK(m) ? "socket" : "weird file";
}
static void stat_mode_text(mode_t m, char *s)
{
    s[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' : '-';
    s[1] = m & 0400 ? 'r' : '-', s[2] = m & 0200 ? 'w' : '-';
    s[3] = m & S_ISUID ? (m & 0100 ? 's' : 'S') : m & 0100 ? 'x' : '-';
    s[4] = m & 040 ? 'r' : '-', s[5] = m & 020 ? 'w' : '-';
    s[6] = m & S_ISGID ? (m & 010 ? 's' : 'S') : m & 010 ? 'x' : '-';
    s[7] = m & 04 ? 'r' : '-', s[8] = m & 02 ? 'w' : '-';
    s[9] = m & S_ISVTX ? (m & 01 ? 't' : 'T') : m & 01 ? 'x' : '-';
    s[10] = 0;
}
static void stat_time(struct timespec t, char *out, size_t n)
{
    char a[64], z[16];
    time_t sec = t.tv_sec;
    struct tm *tm = localtime(&sec);
    strftime(a, sizeof a, "%Y-%m-%d %H:%M:%S", tm);
    strftime(z, sizeof z, "%z", tm);
    snprintf(out, n, "%s.%09ld %s", a, (long)t.tv_nsec, z);
}
static const char *fs_name(long type)
{
    switch ((unsigned long)type & 0xffffffffUL) {
    case 0xEF53: return "ext2/ext3";
    case 0x01021994: return "tmpfs";
    case 0x9123683E: return "btrfs";
    case 0x58465342: return "xfs";
    case 0x794c7630: return "overlayfs";
    case 0x9fa0: return "proc";
    case 0x62656572: return "sysfs";
    case 0x6969: return "nfs";
    case 0x2fc12fc1: return "zfs";
    case 0x65735546: return "fuseblk";
    case 0x1cd1: return "devpts";
    case 0x4d44: return "msdos";
    case 0x61756673: return "aufs";
    case 0xff534d42: return "cifs";
    case 0x27e0eb: return "cgroupfs";
    case 0x63677270: return "cgroup2fs";
    case 0x73717368: return "squashfs";
    case 0x858458f6: return "ramfs";
    case 0xf2f52010: return "f2fs";
    case 0x1373: return "devfs";
    case 0xca451a4e: return "bcachefs";
    case 0x2011bab0: return "exfat";
    case 0x5346544e: return "ntfs";
    case 0x00c36400: return "ceph";
    }
    return "UNKNOWN";
}
static int stat_always_quote; /* %N in a format that was asked for: always in quotes; in the default one only where needed */
/* a name as the shell would take it: quoted when it has to be */
static const char *stat_quoted(const char *s, int which)
{
    static char out[2][4200];
    const char *p;
    int need = !*s;
    for (p = s; *p; p++)
        if (strchr(" !\"#$&'()*;<=>?[\\]^`{|}~\t\n", *p))
            need = 1;
    if (!need && !stat_always_quote)
        return s;
    if (strchr(s, '\'') && !strpbrk(s, "\"$`\\"))
        snprintf(out[which], sizeof out[which], "\"%s\"", s);
    else {
        char *o = out[which];
        *o++ = '\'';
        for (p = s; *p && o < out[which] + sizeof out[which] - 8; p++) {
            if (*p == '\'')
                o += sprintf(o, "'\\'");
            *o++ = *p;
        }
        *o++ = '\'';
        *o = 0;
    }
    return out[which];
}
/* when the file was made, where the file system says (statx); 0 where it does not */
static int birth_of(const char *name, int deref, struct timespec *t)
{
#ifdef __linux__
    unsigned char b[256];
    long long sec;
    unsigned mask, nsec;
    memset(b, 0, sizeof b);
#ifdef __x86_64__
#define BOX_SYS_STATX 332
#else
#define BOX_SYS_STATX 291
#endif
    if (syscall(BOX_SYS_STATX, AT_FDCWD, name, deref ? 0 : AT_SYMLINK_NOFOLLOW, 0x800, b) != 0)
        return 0;
    memcpy(&mask, b, 4);
    if (!(mask & 0x800))
        return 0;
    memcpy(&sec, b + 80, 8);
    memcpy(&nsec, b + 88, 4);
    t->tv_sec = (time_t)sec, t->tv_nsec = (long)nsec;
    return 1;
#else
    (void)name, (void)deref, (void)t;
    return 0;
#endif
}
static int stat_deref;
/* one %-directive: the flags and width are in spec (as "%-10"), the letter is c */
static void stat_field(const char *spec, int c, int c2, const char *name, const struct stat *s, const struct statfs *fs)
{
    char f[48], text[4200];
    const char *str = 0;
    unsigned long long num = 0;
    int kind = 'u'; /* u number, o octal, x hex, s text */
    if (fs) {
        switch (c) {
        case 'n': str = name; break;
        case 'a': num = (unsigned long long)fs->f_bavail; break;
        case 'b': num = (unsigned long long)fs->f_blocks; break;
        case 'c': num = (unsigned long long)fs->f_files; break;
        case 'd': num = (unsigned long long)fs->f_ffree; break;
        case 'f': num = (unsigned long long)fs->f_bfree; break;
        case 'i': {
            unsigned long long id;
            memcpy(&id, &fs->f_fsid, sizeof id);
            num = (id << 32) | (id >> 32);
            kind = 'x';
            break;
        }
        case 'l': num = (unsigned long long)fs->f_namelen; break;
        case 's': num = (unsigned long long)fs->f_bsize; break;
        case 'S': num = (unsigned long long)(fs->f_frsize ? fs->f_frsize : fs->f_bsize); break;
        case 't': num = (unsigned long long)fs->f_type & 0xffffffffULL, kind = 'x'; break;
        case 'T': str = fs_name((long)fs->f_type); break;
        default: str = "?";
        }
    } else
        switch (c) {
        case 'n': str = name; break;
        case 'N': {
            char t[4096];
            long n;
            if (S_ISLNK(s->st_mode) && (n = readlink(name, t, sizeof t - 1)) >= 0) {
                t[n] = 0;
                snprintf(text, sizeof text, "%s -> %s", stat_quoted(name, 0), stat_quoted(t, 1));
            } else
                snprintf(text, sizeof text, "%s", stat_quoted(name, 0));
            str = text;
            break;
        }
        case 's': num = (unsigned long long)s->st_size; break;
        case 'b': num = (unsigned long long)s->st_blocks; break;
        case 'B': num = 512; break;
        case 'o': num = (unsigned long long)s->st_blksize; break;
        case 'a': num = s->st_mode & 07777, kind = 'o'; break;
        case 'A': stat_mode_text(s->st_mode, text), str = text; break;
        case 'f': num = s->st_mode, kind = 'x'; break;
        case 'F': str = kind_text(s); break;
        case 'u': num = s->st_uid; break;
        case 'g': num = s->st_gid; break;
        case 'U': {
            struct passwd *p = getpwuid(s->st_uid);
            str = p ? p->pw_name : "UNKNOWN";
            break;
        }
        case 'G': {
            struct group *g = getgrgid(s->st_gid);
            str = g ? g->gr_name : "UNKNOWN";
            break;
        }
        case 'h': num = (unsigned long long)s->st_nlink; break;
        case 'i': num = (unsigned long long)s->st_ino; break;
        case 'd': num = (unsigned long long)s->st_dev; break;
        case 'D': num = (unsigned long long)s->st_dev, kind = 'x'; break;
        case 'H': num = c2 == 'r' ? major(s->st_rdev) : major(s->st_dev); break;
        case 'L': num = c2 == 'r' ? minor(s->st_rdev) : minor(s->st_dev); break;
        case 'r': num = (unsigned long long)s->st_rdev; break;
        case 't': num = major(s->st_rdev), kind = 'x'; break;
        case 'T': num = minor(s->st_rdev), kind = 'x'; break;
        case 'm': {
            /* the mount point: the highest directory above it on the same device */
            char *r = canon(name, 'e'), *e;
            struct stat a;
            snprintf(text, sizeof text, "%s", r ? r : "?");
            while (r && (e = strrchr(text, '/')) != 0) {
                char saved = e == text ? text[1] : *e;
                if (e == text) {
                    if (!text[1])
                        break;
                    text[1] = 0;
                } else
                    *e = 0;
                if (stat(text, &a) < 0 || a.st_dev != s->st_dev) {
                    if (e == text)
                        text[1] = saved;
                    else
                        *e = saved;
                    break;
                }
            }
            str = text;
            break;
        }
        case 'x': stat_time(s->st_atim, text, sizeof text), str = text; break;
        case 'y': stat_time(s->st_mtim, text, sizeof text), str = text; break;
        case 'z': stat_time(s->st_ctim, text, sizeof text), str = text; break;
        case 'w': {
            struct timespec b;
            if (birth_of(name, stat_deref, &b))
                stat_time(b, text, sizeof text), str = text;
            else
                str = "-";
            break;
        }
        case 'X': num = (unsigned long long)s->st_atime; break;
        case 'Y': num = (unsigned long long)s->st_mtime; break;
        case 'Z': num = (unsigned long long)s->st_ctime; break;
        case 'W': {
            struct timespec b;
            num = birth_of(name, stat_deref, &b) ? (unsigned long long)b.tv_sec : 0;
            break;
        }
        case 'C': str = "?"; break;
        default: str = "?";
        }
    if (str) {
        snprintf(f, sizeof f, "%ss", spec);
        printf(f, str);
    } else {
        snprintf(f, sizeof f, "%sll%c", spec, kind);
        printf(f, num);
    }
}
static void stat_format(const char *fmt, int escapes, const char *name, const struct stat *s, const struct statfs *fs)
{
    const char *p;
    for (p = fmt; *p; p++) {
        if (*p == '\\' && escapes && p[1]) {
            p++;
            putchar(*p == 'n' ? '\n' : *p == 't' ? '\t' : *p == '\\' ? '\\' : *p == 'e' ? 27 : *p == 'r' ? '\r' : *p == '0' ? 0 : *p);
        } else if (*p == '%' && p[1] == '%') {
            putchar('%');
            p++;
        } else if (*p == '%' && p[1]) {
            char spec[32];
            size_t k = 0;
            spec[k++] = '%';
            for (p++; *p && strchr("-+ #0123456789.", *p) && k < sizeof spec - 2; p++)
                spec[k++] = *p;
            spec[k] = 0;
            if (!*p) {
                fputs(spec, stdout);
                break;
            }
            if ((*p == 'H' || *p == 'L') && (p[1] == 'd' || p[1] == 'r')) {
                stat_field(spec, *p, p[1], name, s, fs);
                p++;
            } else
                stat_field(spec, *p, 0, name, s, fs);
        } else
            putchar(*p);
    }
}
int stat_main(int argc, char **argv)
{
    int i, st = 0, deref = 0, fsmode = 0, terse = 0, escapes = 0, nops = 0, only = 0;
    const char *fmt = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strcmp(a, "--dereference")) deref = 1;
        else if (!strcmp(a, "--file-system")) fsmode = 1;
        else if (!strcmp(a, "--terse")) terse = 1;
        else if (!strncmp(a, "--format=", 9)) fmt = a + 9, escapes = 0;
        else if (!strncmp(a, "--printf=", 9)) fmt = a + 9, escapes = 1;
        else if (!strcmp(a, "--format") && i + 1 < argc) fmt = argv[++i], escapes = 0;
        else if (!strcmp(a, "--printf") && i + 1 < argc) fmt = argv[++i], escapes = 1;
        else if (a[1] == '-')
            fail1("unrecognized option '%s'", a);
        else
            for (p = a + 1; *p; p++) {
                if (*p == 'L') deref = 1;
                else if (*p == 'f') fsmode = 1;
                else if (*p == 't') terse = 1;
                else if (*p == 'c') {
                    if (!(fmt = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0))
                        fail1("option requires an argument -- 'c'");
                    escapes = 0;
                    break;
                } else
                    fail1("invalid option -- '%c'", *p);
            }
    }
    if (!nops)
        fail1("missing operand");
    stat_deref = deref;
    stat_always_quote = fmt != 0;
    for (i = 0; i < nops; i++) {
        struct stat s;
        struct statfs fs;
        const char *f = fmt;
        if (fsmode) {
            if (statfs(ops[i], &fs) < 0) {
                fflush(stdout);
                fprintf(stderr, "stat: cannot read file system information for '%s': %s\n", ops[i], strerror(errno));
                st = 1;
                continue;
            }
            if (!f)
                f = terse ? "%n %i %l %t %s %S %b %f %a %c %d" :
                            "  File: \"%n\"\n    ID: %-8i Namelen: %-7l Type: %T\nBlock size: %-10s Fundamental block size: %S\n"
                            "Blocks: Total: %-10b Free: %-10f Available: %a\nInodes: Total: %-10c Free: %d";
            stat_format(f, escapes, ops[i], 0, &fs);
        } else {
            if ((deref ? stat(ops[i], &s) : lstat(ops[i], &s)) < 0) {
                fflush(stdout);
                fprintf(stderr, "stat: cannot statx '%s': %s\n", ops[i], strerror(errno));
                st = 1;
                continue;
            }
            if (!f)
                f = terse ? "%n %s %b %f %u %g %D %i %h %t %T %X %Y %Z %W %o" :
                    S_ISCHR(s.st_mode) || S_ISBLK(s.st_mode) ?
                            "  File: %N\n  Size: %-10s\tBlocks: %-10b IO Block: %-6o %F\nDevice: %Hd,%Ld\tInode: %-10i  Links: %-5h Device type: %Hr,%Lr\n"
                            "Access: (%04a/%10.10A)  Uid: (%5u/%8U)   Gid: (%5g/%8G)\nAccess: %x\nModify: %y\nChange: %z\n Birth: %w" :
                            "  File: %N\n  Size: %-10s\tBlocks: %-10b IO Block: %-6o %F\nDevice: %Hd,%Ld\tInode: %-10i  Links: %h\n"
                            "Access: (%04a/%10.10A)  Uid: (%5u/%8U)   Gid: (%5g/%8G)\nAccess: %x\nModify: %y\nChange: %z\n Birth: %w";
            stat_format(f, escapes, ops[i], &s, 0);
        }
        if (!escapes || !fmt)
            putchar('\n');
    }
    return st;
}

/* ---- id [-u|-g|-G] [-n] [-r] [-z] [USER]        groups [USER...] */
#ifdef __linux__
static const char *id_user(uid_t u, char *buf, size_t n)
{
    struct passwd *p = getpwuid(u);
    if (p)
        snprintf(buf, n, "%s", p->pw_name);
    else
        buf[0] = 0;
    return buf;
}
static const char *id_group(gid_t g, char *buf, size_t n)
{
    struct group *p = getgrgid(g);
    if (p)
        snprintf(buf, n, "%s", p->gr_name);
    else
        buf[0] = 0;
    return buf;
}
/* the groups of a user: its own first, then the others in the order they are listed */
static int id_groups(const char *user, uid_t uid, gid_t gid, gid_t *list, int max)
{
    int n = 0, k, i;
    if (user) {
        n = max;
        if (getgrouplist(user, gid, list, &n) < 0)
            n = max;
    } else {
        gid_t rest[256];
        k = getgroups(256, rest);
        list[n++] = gid;
        for (i = 0; i < k && n < max; i++)
            if (rest[i] != gid)
                list[n++] = rest[i];
    }
    (void)uid;
    return n;
}
static int id_run(int argc, char **argv, int as_groups)
{
    int i, what = as_groups ? 'G' : 0, names = as_groups, real = 0, end = '\n', nops = 0, st = 0, n, k;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops), ub[64], gb[64];
    gid_t list[256];
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--user")) what = 'u';
        else if (!strcmp(a, "--group")) what = 'g';
        else if (!strcmp(a, "--groups")) what = 'G';
        else if (!strcmp(a, "--name")) names = 1;
        else if (!strcmp(a, "--real")) real = 1;
        else if (!strcmp(a, "--zero")) end = 0;
        else if (a[1] == '-')
            fail1("unrecognized option '%s'", a);
        else
            for (p = a + 1; *p; p++) {
                if (*p == 'u' || *p == 'g' || *p == 'G') {
                    if (what && what != *p)
                        fail1("cannot print \"only\" of more than one choice");
                    what = *p;
                } else if (*p == 'n') names = 1;
                else if (*p == 'r') real = 1;
                else if (*p == 'z') end = 0;
                else
                    fail1("invalid option -- '%c'", *p);
            }
    }
    if (!what && (names || real))
        fail1("cannot print only names or real IDs in default format");
    if (!what && !end)
        fail1("option --zero not permitted in default format");
    if (!nops)
        ops[nops++] = 0;
    for (i = 0; i < nops; i++) {
        uid_t uid = real ? getuid() : geteuid();
        gid_t gid = real ? getgid() : getegid();
        const char *user = ops[i];
        if (user) {
            struct passwd *pw = getpwnam(user);
            char *e;
            long v = strtol(user, &e, 10);
            if (!pw && *user && !*e)
                pw = getpwuid((uid_t)v);
            if (!pw) {
                fflush(stdout);
                fprintf(stderr, "%s: '%s': no such user\n", prog, user);
                st = 1;
                continue;
            }
            uid = pw->pw_uid, gid = pw->pw_gid;
            user = xstrdup(pw->pw_name);
        }
        n = id_groups(user, uid, gid, list, 256);
        if (as_groups && ops[i])
            printf("%s : ", user);
        if (what == 'u') {
            if (names && *id_user(uid, ub, sizeof ub))
                printf("%s%c", ub, end);
            else
                printf("%u%c", (unsigned)uid, end);
        } else if (what == 'g') {
            if (names && *id_group(gid, gb, sizeof gb))
                printf("%s%c", gb, end);
            else
                printf("%u%c", (unsigned)gid, end);
        } else if (what == 'G') {
            for (k = 0; k < n; k++) {
                if (k)
                    putchar(end ? ' ' : 0);
                if (names && *id_group(list[k], gb, sizeof gb))
                    fputs(gb, stdout);
                else
                    printf("%u", (unsigned)list[k]);
            }
            putchar(end);
        } else {
            printf("uid=%u", (unsigned)uid);
            if (*id_user(uid, ub, sizeof ub))
                printf("(%s)", ub);
            printf(" gid=%u", (unsigned)gid);
            if (*id_group(gid, gb, sizeof gb))
                printf("(%s)", gb);
            if (!user && geteuid() != getuid()) {
                printf(" euid=%u", (unsigned)geteuid());
                if (*id_user(geteuid(), ub, sizeof ub))
                    printf("(%s)", ub);
            }
            printf(" groups=");
            for (k = 0; k < n; k++) {
                printf("%s%u", k ? "," : "", (unsigned)list[k]);
                if (*id_group(list[k], gb, sizeof gb))
                    printf("(%s)", gb);
            }
            putchar('\n');
        }
    }
    return st;
}
int id_main(int argc, char **argv) { return id_run(argc, argv, 0); }
int groups_main(int argc, char **argv) { return id_run(argc, argv, 1); }
#else
int id_main(int argc, char **argv)
{
    (void)argc, (void)argv;
    printf("uid=%d gid=%d\n", (int)getuid(), (int)getgid());
    return 0;
}
int groups_main(int argc, char **argv)
{
    (void)argc, (void)argv;
    printf("%d\n", (int)getgid());
    return 0;
}
#endif
