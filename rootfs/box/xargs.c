/* xargs and cut, with the options of the GNU ones.
   xargs [-0] [-d DELIM] [-a FILE] [-n MAX] [-L LINES] [-I STR] [-s BYTES] [-P PROCS] [-r] [-t] [-x] [-E EOF] [COMMAND [ARG...]]
   cut -b LIST | -c LIST | -f LIST [-d DELIM] [-s] [--complement] [--output-delimiter=STR] [-z] [FILE...] */
#include "box.h"

static void xa_fail(int status, const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "%s: ", prog);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(status);
}

/* ---- xargs */
static int xa_running, xa_maxprocs = 1, xa_status, xa_trace, xa_stop;
static void xa_reap(int block)
{
    int st;
    pid_t pid;
    while (xa_running > 0 && (pid = waitpid(-1, &st, block ? 0 : WNOHANG)) != 0) {
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        xa_running--;
        if (WIFSIGNALED(st)) {
            if (xa_status < 125)
                xa_status = 125;
            fflush(stdout);
            fprintf(stderr, "xargs: %s: terminated by signal %d\n", "command", WTERMSIG(st));
        } else if (WEXITSTATUS(st) == 255) {
            fflush(stdout);
            fprintf(stderr, "xargs: %s: exited with status 255; aborting\n", "command");
            xa_status = 124;
            xa_stop = 1;
        } else if (WEXITSTATUS(st) == 126 || WEXITSTATUS(st) == 127) {
            if (xa_status < WEXITSTATUS(st))
                xa_status = WEXITSTATUS(st), xa_stop = 1;
        } else if (WEXITSTATUS(st) && xa_status < 123)
            xa_status = 123;
        block = 0;
    }
}
static void xa_run(char **v)
{
    pid_t pid;
    if (xa_stop)
        return;
    if (xa_trace) {
        int i;
        fflush(stdout);
        for (i = 0; v[i]; i++)
            fprintf(stderr, "%s%s", i ? " " : "", v[i]);
        fputc('\n', stderr);
    }
    while (xa_running >= xa_maxprocs)
        xa_reap(1);
    if (xa_stop)
        return;
    fflush(stdout);
    pid = fork();
    if (pid < 0)
        xa_fail(1, "cannot fork: %s", strerror(errno));
    if (pid == 0) {
        /* (what the command reads is not what xargs reads the names from) */
        int fd = open("/dev/null", O_RDONLY);
        if (fd > 0) {
            dup2(fd, 0);
            close(fd);
        }
        box_exec(v, environ);
        _exit(127);
    }
    xa_running++;
    if (xa_maxprocs == 1)
        xa_reap(1);
    else
        xa_reap(0);
}
int xargs_main(int argc, char **argv)
{
    int i, maxargs = 0, maxlines = 0, delim = -1, noempty = 0, base, n, c, any = 0, exit_if_big = 0, lines = 0;
    long maxchars = 128 * 1024;
    const char *repl = 0, *eof = 0, *file = 0;
    char **cmd;
    size_t size = 0, basesize = 0;
    Buf b;
    FILE *in = stdin;
    static char *echo[] = { (char *)"echo", 0 };
    memset(&b, 0, sizeof b);
    xa_running = xa_status = xa_trace = xa_stop = 0;
    xa_maxprocs = 1;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *a = argv[i], *v;
        char o;
        if (!strcmp(a, "--")) { i++; break; }
        if (a[1] == '-') {
            const char *eq = strchr(a, '=');
            size_t nl = eq ? (size_t)(eq - a) : strlen(a);
#define LONG(name) (strlen(name) == nl && !strncmp(a, name, nl))
#define LVAL() (eq ? eq + 1 : i + 1 < argc ? argv[++i] : (xa_fail(1, "option '%s' requires an argument", a), ""))
            if (LONG("--null")) delim = 0;
            else if (LONG("--no-run-if-empty")) noempty = 1;
            else if (LONG("--verbose")) xa_trace = 1;
            else if (LONG("--exit")) exit_if_big = 1;
            else if (LONG("--max-args")) maxargs = atoi(LVAL());
            else if (LONG("--max-lines")) maxlines = eq ? atoi(eq + 1) : 1;
            else if (LONG("--max-procs")) xa_maxprocs = atoi(LVAL());
            else if (LONG("--max-chars")) maxchars = atol(LVAL());
            else if (LONG("--replace")) repl = eq ? eq + 1 : "{}";
            else if (LONG("--arg-file")) file = LVAL();
            else if (LONG("--eof")) eof = eq ? eq + 1 : 0;
            else if (LONG("--delimiter")) {
                v = LVAL();
                delim = v[0] == '\\' && v[1] ? (v[1] == 'n' ? '\n' : v[1] == 't' ? '\t' : v[1] == '0' ? 0 : v[1] == '\\' ? '\\' : (unsigned char)v[1]) : (unsigned char)v[0];
            } else if (LONG("--open-tty") || LONG("--interactive") || LONG("--show-limits") || LONG("--process-slot-var")) ;
            else if (LONG("--help")) {
                puts("usage: xargs [-0rtx] [-d DELIM] [-a FILE] [-n MAX] [-L LINES] [-I STR] [-s BYTES] [-P PROCS] [-E EOF] [COMMAND [ARG...]]");
                return 0;
            } else
                xa_fail(1, "unrecognized option '%s'", a);
            continue;
        }
        for (a++; (o = *a) != 0; a++) {
            if (o == '0') delim = 0;
            else if (o == 'r') noempty = 1;
            else if (o == 't') xa_trace = 1;
            else if (o == 'x') exit_if_big = 1;
            else if (o == 'o' || o == 'p') ;
            else if (o == 'i') {
                repl = a[1] ? a + 1 : "{}";
                break;
            } else if (o == 'l') {
                maxlines = a[1] ? atoi(a + 1) : 1;
                break;
            } else if (o == 'e') {
                eof = a[1] ? a + 1 : 0;
                break;
            } else if (strchr("ndIsPLaE", o)) {
                v = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!v)
                    xa_fail(1, "option requires an argument -- '%c'", o);
                if (o == 'n') {
                    maxargs = atoi(v);
                    if (maxargs < 1)
                        xa_fail(1, "value %s for -n option should be >= 1", v);
                    if (maxlines)
                        warn("warning: options --max-lines and --max-args/-n are mutually exclusive, ignoring previous --max-lines value");
                    maxlines = 0, repl = 0;
                } else if (o == 'L') {
                    maxlines = atoi(v);
                    if (maxlines < 1)
                        xa_fail(1, "value %s for -L option should be >= 1", v);
                    if (maxargs)
                        warn("warning: options --max-args and -L are mutually exclusive, ignoring previous --max-args value");
                    maxargs = 0, repl = 0;
                } else if (o == 'I') repl = v, maxargs = 0, maxlines = 0;
                else if (o == 's') maxchars = atol(v);
                else if (o == 'P') xa_maxprocs = atoi(v);
                else if (o == 'a') file = v;
                else if (o == 'E') eof = v;
                else
                    delim = v[0] == '\\' && v[1] ? (v[1] == 'n' ? '\n' : v[1] == 't' ? '\t' : v[1] == '0' ? 0 : v[1] == '\\' ? '\\' : (unsigned char)v[1]) : (unsigned char)v[0];
                break;
            } else
                xa_fail(1, "invalid option -- '%c'", o);
        }
    }
    if (xa_maxprocs <= 0)
        xa_maxprocs = 1 << 20; /* -P 0: as many as there is work */
    if (file && !(in = fopen(file, "r")))
        xa_fail(1, "Cannot open input file '%s': %s", file, strerror(errno));
    if (i >= argc) {
        argv = echo;
        argc = 1;
        i = 0;
    }
    base = argc - i;
    cmd = xmalloc((size_t)(base + 2) * sizeof *cmd);
    memcpy(cmd, argv + i, (size_t)base * sizeof *cmd);
    for (n = 0; n < base; n++)
        basesize += strlen(cmd[n]) + 1;
    n = base;
    size = basesize;
    for (;;) {
        int got = 0, quote = 0, line_ended = 0;
        b.n = 0;
        if (repl || delim >= 0) {
            /* one item a line (or up to the delimiter), taken as it is; with -I, blanks in front are dropped and quotes still count */
            int end = delim >= 0 ? delim : '\n';
            if (repl && delim < 0)
                while ((c = getc(in)) != EOF && (c == ' ' || c == '\t')) {}
            else
                c = getc(in);
            for (; c != EOF && c != end; c = getc(in)) {
                if (delim < 0 && quote) {
                    if (c == quote)
                        quote = 0;
                    else
                        bputc(&b, c);
                } else if (delim < 0 && (c == '"' || c == '\''))
                    quote = c;
                else if (delim < 0 && c == '\\') {
                    if ((c = getc(in)) != EOF)
                        bputc(&b, c);
                } else
                    bputc(&b, c);
                got = 1;
            }
            if (c != EOF && delim >= 0)
                got = 1; /* (an empty item between two delimiters is an item) */
            if (!got && c != EOF)
                continue; /* an empty line */
            line_ended = 1;
        } else {
            while ((c = getc(in)) != EOF && (c == ' ' || c == '\t' || c == '\n')) {}
            for (; c != EOF; c = getc(in)) {
                if (quote) {
                    if (c == quote)
                        quote = 0;
                    else if (c == '\n')
                        xa_fail(1, "unmatched %s quote; by default quotes are special to xargs unless you use the -0 option", quote == '"' ? "double" : "single");
                    else
                        bputc(&b, c);
                } else if (c == '"' || c == '\'')
                    quote = c;
                else if (c == '\\') {
                    c = getc(in);
                    if (c != EOF)
                        bputc(&b, c);
                } else if (c == ' ' || c == '\t' || c == '\n') {
                    if (c == '\n')
                        line_ended = 1;
                    break;
                } else
                    bputc(&b, c);
                got = 1;
            }
            if (quote)
                xa_fail(1, "unmatched %s quote; by default quotes are special to xargs unless you use the -0 option", quote == '"' ? "double" : "single");
            if (c == ' ' || c == '\t') {
                /* a blank before the end of the line: the line goes on (-L) */
                int d;
                while ((d = getc(in)) == ' ' || d == '\t') {}
                if (d != '\n' && d != EOF)
                    ungetc(d, in);
                else if (d == '\n')
                    line_ended = maxlines ? 0 : 1;
            }
        }
        if (got && eof && *eof && delim < 0 && !strcmp(bstr(&b), eof))
            got = 0, c = EOF;
        if (got && repl) {
            char **v = xmalloc((size_t)(base + 1) * sizeof *v);
            int k;
            for (k = 0; k < base; k++) {
                const char *s = argv[i + k], *h;
                Buf o;
                memset(&o, 0, sizeof o);
                while ((h = strstr(s, repl)) != 0) {
                    bput(&o, s, (size_t)(h - s));
                    bputs(&o, bstr(&b));
                    s = h + strlen(repl);
                }
                bputs(&o, s);
                v[k] = bstr(&o);
            }
            v[base] = 0;
            xa_run(v);
            any = 1;
            if (xa_stop)
                break;
            continue;
        }
        if (got) {
            /* (the one that would make the line too long goes into the next command) */
            if (size + b.n + 1 > (size_t)maxchars && n > base) {
                if (exit_if_big && (maxargs || maxlines))
                    xa_fail(1, "argument list too long");
                cmd[n] = 0;
                xa_run(cmd);
                any = 1;
                n = base;
                size = basesize;
                lines = 0;
            }
            if (basesize + b.n + 1 > (size_t)maxchars)
                xa_fail(1, "argument line too long");
            cmd = xrealloc(cmd, (size_t)(n + 2) * sizeof *cmd);
            cmd[n++] = xstrndup(bstr(&b), b.n);
            size += b.n + 1;
            if (line_ended)
                lines++;
        }
        if ((!got && (n > base || (!any && !noempty))) || (got && ((maxargs && n - base >= maxargs) || (maxlines && lines >= maxlines)))) {
            cmd[n] = 0;
            xa_run(cmd);
            any = 1;
            n = base;
            size = basesize;
            lines = 0;
        }
        if (!got || xa_stop)
            break;
    }
    while (xa_running > 0)
        xa_reap(1);
    return xa_status;
}

/* ---- cut */
typedef struct CutRange {
    long lo, hi; /* hi 0: to the end */
} CutRange;
static CutRange *cut_ranges;
static int cut_nranges, cut_complement;
#define CUT_END 0x7fffffffffffffffL
static int cut_in(long k)
{
    int i;
    for (i = 0; i < cut_nranges; i++)
        if (k >= cut_ranges[i].lo && k <= cut_ranges[i].hi)
            return 1;
    return 0;
}
static int cut_starts(long k)
{
    int i;
    for (i = 0; i < cut_nranges; i++)
        if (k == cut_ranges[i].lo)
            return 1;
    return 0;
}
static int cutrange_cmp(const void *a, const void *b)
{
    const CutRange *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}
/* in order, what overlaps as one; with --complement, what lies between them */
static void cut_normalise(void)
{
    int i, n = 0;
    qsort(cut_ranges, (size_t)cut_nranges, sizeof *cut_ranges, cutrange_cmp);
    for (i = 0; i < cut_nranges; i++) {
        if (n && cut_ranges[i].lo <= cut_ranges[n - 1].hi) {
            if (cut_ranges[i].hi > cut_ranges[n - 1].hi)
                cut_ranges[n - 1].hi = cut_ranges[i].hi;
        } else
            cut_ranges[n++] = cut_ranges[i];
    }
    cut_nranges = n;
    if (cut_complement) {
        CutRange *c = xmalloc((size_t)(n + 1) * sizeof *c);
        long at = 1;
        int m = 0;
        for (i = 0; i < n; i++) {
            if (cut_ranges[i].lo > at)
                c[m].lo = at, c[m++].hi = cut_ranges[i].lo - 1;
            if (cut_ranges[i].hi == CUT_END) {
                at = CUT_END;
                break;
            }
            at = cut_ranges[i].hi + 1;
        }
        if (at != CUT_END)
            c[m].lo = at, c[m++].hi = CUT_END;
        cut_ranges = c;
        cut_nranges = m;
    }
}
static void cut_parse(const char *list, int mode)
{
    const char *p = list;
    const char *what = mode == 'f' ? "field" : "byte/character";
    if (!*p)
        xa_fail(1, mode == 'f' ? "fields are numbered from 1" : "byte/character positions are numbered from 1");
    while (*p) {
        long lo = 0, hi = 0;
        int have_lo = 0, have_hi = 0, dash = 0;
        while (*p == ',' || *p == ' ')
            p++;
        if (!*p)
            break;
        if (isdigit((unsigned char)*p)) {
            lo = strtol(p, (char **)&p, 10);
            have_lo = 1;
        }
        if (*p == '-') {
            dash = 1;
            p++;
            if (isdigit((unsigned char)*p)) {
                hi = strtol(p, (char **)&p, 10);
                have_hi = 1;
            }
        }
        if (*p && *p != ',' && *p != ' ')
            xa_fail(1, "invalid %s value '%s'", what, list);
        if (!have_lo && !have_hi)
            xa_fail(1, "invalid range with no endpoint: -");
        if ((have_lo && lo == 0) || (have_hi && hi == 0))
            xa_fail(1, mode == 'f' ? "fields are numbered from 1" : "byte/character positions are numbered from 1");
        if (!dash)
            hi = lo;
        if (!have_lo)
            lo = 1;
        if (have_hi && hi < lo)
            xa_fail(1, "invalid decreasing range");
        cut_ranges = xrealloc(cut_ranges, (size_t)(cut_nranges + 1) * sizeof *cut_ranges);
        cut_ranges[cut_nranges].lo = lo;
        cut_ranges[cut_nranges++].hi = dash && !have_hi ? CUT_END : hi;
    }
    if (!cut_nranges)
        xa_fail(1, mode == 'f' ? "fields are numbered from 1" : "byte/character positions are numbered from 1");
    cut_normalise();
}
int cut_main(int argc, char **argv)
{
    int i, delim = '\t', mode = 0, only = 0, st = 0, end = '\n', nops = 0, only_ops = 0, delim_set = 0;
    size_t outlen = 0;
    const char *list = 0, *outdelim = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    char dbuf[2];
    Buf b;
    memset(&b, 0, sizeof b);
    cut_ranges = 0, cut_nranges = 0, cut_complement = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v;
        char o;
        if (only_ops || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only_ops = 1; continue; }
        if (a[1] == '-') {
            const char *eq = strchr(a, '=');
            size_t nl = eq ? (size_t)(eq - a) : strlen(a);
            if (LONG("--complement")) cut_complement = 1;
            else if (LONG("--only-delimited")) only = 1;
            else if (LONG("--zero-terminated")) end = 0;
            else if (LONG("--output-delimiter")) outdelim = LVAL();
            else if (LONG("--fields") || LONG("--bytes") || LONG("--characters")) {
                if (mode)
                    xa_fail(1, "only one list may be specified");
                mode = a[2];
                list = LVAL();
            } else if (LONG("--delimiter")) {
                v = LVAL();
                if (v[0] && v[1])
                    xa_fail(1, "the delimiter must be a single character");
                delim = (unsigned char)v[0], delim_set = 1;
            } else
                xa_fail(1, "unrecognized option '%s'", a);
            continue;
        }
        for (a++; (o = *a) != 0; a++) {
            if (o == 's') only = 1;
            else if (o == 'z') end = 0;
            else if (o == 'n') ;
            else if (o == 'd' || o == 'f' || o == 'c' || o == 'b') {
                v = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!v)
                    xa_fail(1, "option requires an argument -- '%c'", o);
                if (o == 'd') {
                    if (v[0] && v[1])
                        xa_fail(1, "the delimiter must be a single character");
                    delim = (unsigned char)v[0], delim_set = 1;
                } else {
                    if (mode)
                        xa_fail(1, "only one list may be specified");
                    mode = o;
                    list = v;
                }
                break;
            } else
                xa_fail(1, "invalid option -- '%c'", o);
        }
    }
    if (!mode)
        xa_fail(1, "you must specify a list of bytes, characters, or fields");
    if (mode != 'f' && delim_set)
        xa_fail(1, "an input delimiter may be specified only when operating on fields");
    if (mode != 'f' && only)
        xa_fail(1, "suppressing non-delimited lines makes sense\n\tonly when operating on fields");
    cut_parse(list, mode);
    if (!outdelim && mode == 'f') {
        dbuf[0] = (char)delim, dbuf[1] = 0;
        outdelim = dbuf;
        outlen = 1;
    } else if (outdelim)
        outlen = *outdelim ? strlen(outdelim) : 1; /* (an empty one is a NUL byte, as GNU cut has it) */
    if (!nops)
        ops[nops++] = (char *)"-";
    for (i = 0; i < nops; i++) {
        FILE *f = strcmp(ops[i], "-") ? fopen(ops[i], "r") : stdin;
        int c;
        if (!f) {
            fflush(stdout);
            fprintf(stderr, "cut: %s: %s\n", ops[i], strerror(errno));
            st = 1;
            continue;
        }
        for (;;) {
            size_t len;
            char *s, *e, *lim;
            long k;
            int first = 1;
            b.n = 0;
            while ((c = getc(f)) != EOF && c != end)
                bputc(&b, c);
            if (c == EOF && !b.n)
                break;
            len = b.n;
            s = bstr(&b);
            lim = s + len;
            if (mode != 'f') {
                for (k = 1; s < lim; s++, k++) {
                    int in = cut_in(k);
                    /* (where the next range begins, the output delimiter) */
                    if (in && !first && outdelim && cut_starts(k))
                        fwrite(outdelim, 1, outlen, stdout);
                    if (in) {
                        putchar(*s);
                        first = 0;
                    }
                }
                putchar(end);
                continue;
            }
            if (!memchr(s, delim, len)) {
                if (!only) {
                    fwrite(s, 1, len, stdout);
                    putchar(end);
                }
                continue;
            }
            for (k = 1;; k++) {
                e = memchr(s, delim, (size_t)(lim - s));
                if (cut_in(k)) {
                    if (!first)
                        fwrite(outdelim, 1, outlen, stdout);
                    first = 0;
                    fwrite(s, 1, e ? (size_t)(e - s) : (size_t)(lim - s), stdout);
                }
                if (!e)
                    break;
                s = e + 1;
            }
            putchar(end);
        }
        if (f != stdin)
            fclose(f);
    }
    return st;
}
