/* grep and diff */
#include "box.h"

/* grep [OPTIONS] PATTERN [FILE...]: the lines that match. Options may stand anywhere on the line, as GNU grep takes
   them.
     -E -F -G        extended, fixed strings, basic (the default)      -e PATTERN  -f FILE   more patterns
     -i -y  -v  -w  -x      case, the lines that do not match, whole words, whole lines
     -c  -l  -L  -q  -m N   a count, the names with a match, without one, nothing (the status), stop after N
     -n  -b  -H  -h  -o  -Z  line numbers, byte offsets, names, no names, the matched parts alone, NUL after a name
     -A N  -B N  -C N  -N   lines after, before, around, with `--` between the groups
     -r -R           directories, all that is under them (-r does not follow links found there); no FILE: `.`
         --include=GLOB --exclude=GLOB --exclude-dir=GLOB
     -a -I           a file with a NUL byte is binary: `binary file matches` instead of its lines; -a takes it as
                     text, -I as a file without a match
     -s              nothing about files that cannot be read
     --color[=always|never|auto]   as GNU grep colours: the match, the name, the number
   Status: 0 a line was selected, 1 none, 2 an error (-q with a match: 0 whatever else). */
typedef struct Pat {
    regex_t re;
    char *text;
} Pat;

static Pat *pats;
static int npats;
static int g_fixed, g_icase, g_word, g_line;

static void add_patterns(const char *s, int cflags)
{
    for (;;) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        pats = xrealloc(pats, (size_t)(npats + 1) * sizeof *pats);
        pats[npats].text = xstrndup(s, n);
        if (!g_fixed && regcomp(&pats[npats].re, pats[npats].text, cflags))
            die("bad regular expression: %s", pats[npats].text);
        npats++;
        if (!e)
            break;
        s = e + 1;
    }
}

static int isw(int c) { return isalnum(c) || c == '_'; }

/* find a match in the line (a string of len bytes) at or after `from`; returns 1 and sets the span */
static int match_str(const char *line, size_t len, size_t from, size_t *so, size_t *eo)
{
    int i, found = 0;
    for (i = 0; i < npats; i++) {
        size_t at = from;
        for (;;) {
            size_t s, e;
            if (g_fixed) {
                const char *h = g_icase ? strcasestr(line + at, pats[i].text) : strstr(line + at, pats[i].text);
                if (!h)
                    break;
                s = (size_t)(h - line);
                e = s + strlen(pats[i].text);
            } else {
                regmatch_t m[1];
                if (regexec(&pats[i].re, line + at, 1, m, at ? REG_NOTBOL : 0))
                    break;
                s = at + (size_t)m[0].rm_so;
                e = at + (size_t)m[0].rm_eo;
            }
            if ((g_line && (s != 0 || e != len))
                || (g_word && ((s > 0 && isw((unsigned char)line[s - 1])) || (e < len && isw((unsigned char)line[e]))))) {
                if (g_line || s >= len)
                    break;
                at = s + 1;
                continue;
            }
            if (!found || s < *so || (s == *so && e > *eo)) {
                *so = s;
                *eo = e;
            }
            found = 1;
            break;
        }
    }
    return found;
}
/* the same in a line that may hold NUL bytes: each piece between them is a string */
static int match_line(const char *line, size_t len, size_t from, size_t *so, size_t *eo)
{
    size_t p = 0;
    if (strlen(line) == len)
        return match_str(line, len, from, so, eo);
    while (p <= len) {
        size_t n = strlen(line + p);
        if (from <= p + n && match_str(line + p, n, from > p ? from - p : 0, so, eo)) {
            *so += p, *eo += p;
            return 1;
        }
        p += n + 1;
    }
    return 0;
}

static int gr_invert, gr_quiet, gr_count, gr_list, gr_lneg, gr_number, gr_offset, gr_only, gr_silent, gr_text, gr_skipbin, gr_null,
    gr_color, gr_rec, gr_follow, gr_show, gr_errors;
static long gr_max = -1, gr_after, gr_before, gr_total;
static int gr_ctx_printed; /* a group of lines has been printed: `--` comes before the next that does not adjoin */
static char **gr_inc, **gr_exc, **gr_excdir;
static int gr_ninc, gr_nexc, gr_nexcdir;

static void gr_name(const char *name, int sep)
{
    if (gr_color)
        printf("\033[35m\033[K%s\033[m\033[K", name);
    else
        fputs(name, stdout);
    if (gr_null && sep != '\n')
        putchar(0);
    else if (sep == '\n')
        putchar(gr_null ? 0 : '\n');
    else if (gr_color)
        printf("\033[36m\033[K%c\033[m\033[K", sep);
    else
        putchar(sep);
}
static void gr_num(long v, int sep)
{
    if (gr_color)
        printf("\033[32m\033[K%ld\033[m\033[K\033[36m\033[K%c\033[m\033[K", v, sep);
    else
        printf("%ld%c", v, sep);
}
static void gr_prefix(const char *name, long lineno, long off, int sep)
{
    if (gr_show)
        gr_name(name, sep);
    if (gr_number)
        gr_num(lineno, sep);
    if (gr_offset)
        gr_num(off, sep);
}
/* a selected line, its matches coloured */
static void gr_line(const char *s, size_t n)
{
    if (gr_color && !gr_invert) {
        size_t at = 0, so = 0, eo = 0;
        while (at <= n && match_line(s, n, at, &so, &eo)) {
            if (eo == so) {
                if (so >= n)
                    break;
                fwrite(s + at, 1, so + 1 - at, stdout);
                at = so + 1;
                continue;
            }
            fwrite(s + at, 1, so - at, stdout);
            fputs("\033[01;31m\033[K", stdout);
            fwrite(s + so, 1, eo - so, stdout);
            fputs("\033[m\033[K", stdout);
            at = eo;
        }
        if (at < n)
            fwrite(s + at, 1, n - at, stdout);
    } else
        fwrite(s, 1, n, stdout);
    putchar('\n');
}

typedef struct Held {
    char *s;
    size_t n, cap;
    long no, off;
} Held;

/* the lines of one file; the number selected, or -1 when it could not be read */
static long grep_fd(int fd, const char *name)
{
    static char *buf;
    static size_t cap;
    static Held *held;
    static long nheld_cap;
    size_t have = 0, pos = 0;
    long n = 0, lineno = 0, off = 0, last = 0, after = 0, nheld = 0, hfirst = 0, r;
    int eof = 0, binary = 0, first = 1, stopping = 0, ctx = gr_after > 0 || gr_before > 0, plain = !gr_quiet && !gr_list && !gr_count;
    if (!buf)
        buf = xmalloc((cap = 1 << 18) + 1);
    if (gr_before > nheld_cap) {
        held = xrealloc(held, (size_t)gr_before * sizeof *held);
        memset(held + nheld_cap, 0, (size_t)(gr_before - nheld_cap) * sizeof *held);
        nheld_cap = gr_before;
    }
    for (;;) {
        char *nlp = have > pos ? memchr(buf + pos, '\n', have - pos) : 0;
        char *line;
        size_t len, so = 0, eo = 0;
        int m;
        if (!nlp && !eof) {
            /* more of the file behind what is left of this line */
            memmove(buf, buf + pos, have - pos);
            have -= pos, pos = 0;
            if (have == cap) {
                cap *= 2;
                buf = xrealloc(buf, cap + 1);
            }
            do
                r = read(fd, buf + have, cap - have);
            while (r < 0 && errno == EINTR);
            if (r < 0) {
                if (!gr_silent)
                    warn("%s: %s", name, strerror(errno));
                gr_errors = 1;
                return n ? n : -1;
            }
            if (r == 0)
                eof = 1;
            if (first && r > 0) {
                first = 0;
                if (!gr_text && memchr(buf, 0, (size_t)r < 32768 ? (size_t)r : 32768)) {
                    if (gr_skipbin)
                        return 0;
                    binary = 1;
                }
            }
            have += (size_t)r;
            continue;
        }
        if (!nlp && pos >= have)
            break;
        line = buf + pos;
        len = nlp ? (size_t)(nlp - line) : have - pos;
        line[len] = 0;
        pos += len + 1;
        lineno++;
        m = match_line(line, len, 0, &so, &eo);
        if (m == gr_invert || stopping) { /* (after -m's last line: context, whatever the lines are) */
            if (plain && after > 0) {
                if (!gr_only) {
                    gr_prefix(name, lineno, off, '-');
                    fwrite(line, 1, len, stdout);
                    putchar('\n');
                }
                last = lineno;
                after--;
                if (stopping && !after)
                    break;
            } else if (plain && gr_before > 0) {
                Held *h = &held[(hfirst + nheld) % gr_before];
                if (nheld == gr_before)
                    h = &held[hfirst], hfirst = (hfirst + 1) % gr_before;
                else
                    nheld++;
                if (len + 1 > h->cap)
                    h->s = xrealloc(h->s, h->cap = len + 64);
                memcpy(h->s, line, len);
                h->n = len, h->no = lineno, h->off = off;
            }
            off += (long)len + 1;
            continue;
        }
        n++;
        gr_total++;
        if (gr_quiet || gr_list)
            break;
        if (!gr_count) {
            if (!gr_text && (binary || strlen(line) != len)) {
                fflush(stdout);
                fprintf(stderr, "grep: %s: binary file matches\n", name);
                break;
            }
            if (ctx) {
                long k;
                if (gr_ctx_printed && (last == 0 || (nheld ? held[hfirst].no : lineno) > last + 1)) {
                    if (gr_color)
                        fputs("\033[36m\033[K--\033[m\033[K\n", stdout);
                    else
                        puts("--");
                }
                for (k = 0; k < nheld && !gr_only; k++) { /* (-o: the groups are told apart, their context is not shown) */
                    Held *h = &held[(hfirst + k) % gr_before];
                    gr_prefix(name, h->no, h->off, '-');
                    fwrite(h->s, 1, h->n, stdout);
                    putchar('\n');
                }
                nheld = 0;
                gr_ctx_printed = 1;
                last = lineno;
                after = gr_after;
            }
            if (gr_only) {
                size_t at = 0;
                while (!gr_invert && at <= len && match_line(line, len, at, &so, &eo)) {
                    if (eo == so) {
                        at = eo + 1;
                        continue;
                    }
                    gr_prefix(name, lineno, off + (long)so, ':');
                    if (gr_color)
                        fputs("\033[01;31m\033[K", stdout);
                    fwrite(line + so, 1, eo - so, stdout);
                    if (gr_color)
                        fputs("\033[m\033[K", stdout);
                    putchar('\n');
                    at = eo;
                }
            } else {
                gr_prefix(name, lineno, off, ':');
                gr_line(line, len);
            }
        }
        off += (long)len + 1;
        if (gr_max >= 0 && n >= gr_max) {
            /* (the lines after the last one wanted are still its context) */
            if (!plain || after <= 0)
                break;
            stopping = 1;
        }
    }
    return n;
}

static int gr_glob(char **v, int n, const char *name)
{
    int i;
    const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
    for (i = 0; i < n; i++)
        if (fnmatch(v[i], base, 0) == 0 || fnmatch(v[i], name, 0) == 0)
            return 1;
    return 0;
}
static int gr_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* one operand, or what was found under one: 1 when -q has its answer */
static int grep_path(const char *path, int top)
{
    struct stat st;
    int fd;
    long n;
    if (!strcmp(path, "-") && top) {
        fd = 0;
        path = "(standard input)";
    } else {
        if ((top || gr_follow ? stat(path, &st) : lstat(path, &st)) < 0) {
            if (!gr_silent)
                warn("%s: %s", path, strerror(errno));
            gr_errors = 1;
            return 0;
        }
        if (S_ISDIR(st.st_mode)) {
            DIR *d;
            struct dirent *de;
            char **names = 0;
            int nn = 0, cap = 0, i, stop = 0;
            if (!gr_rec) {
                if (!gr_silent)
                    warn("%s: Is a directory", path);
                gr_errors = 1;
                return 0;
            }
            if (!top && gr_glob(gr_excdir, gr_nexcdir, path))
                return 0;
            if (!(d = opendir(path))) {
                if (!gr_silent)
                    warn("%s: %s", path, strerror(errno));
                gr_errors = 1;
                return 0;
            }
            while ((de = readdir(d)) != 0) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                if (nn == cap)
                    names = xrealloc(names, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *names);
                names[nn++] = xstrdup(de->d_name);
            }
            closedir(d);
            qsort(names, (size_t)nn, sizeof *names, gr_cmp);
            for (i = 0; i < nn; i++) {
                if (!stop) {
                    size_t pl = strlen(path);
                    char *full = xmalloc(pl + strlen(names[i]) + 2);
                    /* (the directory searched for want of an operand is not in the names) */
                    if (!strcmp(path, ".") && top == 2)
                        strcpy(full, names[i]);
                    else
                        sprintf(full, "%s%s%s", path, pl && path[pl - 1] == '/' ? "" : "/", names[i]);
                    stop = grep_path(full, 0);
                    free(full);
                }
                free(names[i]);
            }
            free(names);
            return stop;
        }
        if (!top && !S_ISREG(st.st_mode))
            return 0; /* (links without -R, devices, pipes found on the way) */
        if ((gr_ninc && !gr_glob(gr_inc, gr_ninc, path)) || gr_glob(gr_exc, gr_nexc, path))
            return 0;
        if ((fd = open(path, O_RDONLY)) < 0) {
            if (!gr_silent)
                warn("%s: %s", path, strerror(errno));
            gr_errors = 1;
            return 0;
        }
    }
    n = grep_fd(fd, path);
    if (fd)
        close(fd);
    if (n < 0)
        return 0;
    if (gr_quiet)
        return n > 0;
    if (gr_count) {
        if (gr_show)
            gr_name(path, ':');
        printf("%ld\n", n);
    }
    if (gr_list && (n > 0) != gr_lneg)
        gr_name(path, '\n');
    return 0;
}

static long gr_long(const char *v)
{
    char *e;
    long n = strtol(v, &e, 10);
    if (*e || e == v || n < 0)
        die("%s: not a number", v);
    return n;
}
static void gr_add(char ***v, int *n, const char *s)
{
    *v = xrealloc(*v, (size_t)(*n + 1) * sizeof **v);
    (*v)[(*n)++] = xstrdup(s);
}

int grep_main(int argc, char **argv)
{
    int i, cflags = 0, noname = 0, withname = 0, havepat = 0, nops = 0, pass, color = 0, anydir = 0, linebuf = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    pats = 0;
    npats = 0;
    g_fixed = g_icase = g_word = g_line = 0;
    if (!strcmp(argv[0], "egrep"))
        cflags |= REG_EXTENDED;
    if (!strcmp(argv[0], "fgrep"))
        g_fixed = 1;
    /* twice: first what says how the patterns are read (-E, -F, -i apply to every pattern), then the rest */
    for (pass = 0; pass < 2; pass++) {
        int only_ops = 0;
        for (i = 1; i < argc; i++) {
            const char *a = argv[i], *p, *v;
            if (only_ops || a[0] != '-' || !a[1]) {
                if (pass)
                    ops[nops++] = argv[i];
                continue;
            }
            if (!strcmp(a, "--")) {
                only_ops = 1;
                continue;
            }
            if (a[1] == '-') {
                const char *eq = strchr(a, '=');
                size_t nl = eq ? (size_t)(eq - a) : strlen(a);
                v = eq ? eq + 1 : 0;
#define LONG(s) (nl == sizeof s - 1 && !strncmp(a, s, nl))
                if (LONG("--extended-regexp")) cflags |= REG_EXTENDED;
                else if (LONG("--fixed-strings")) g_fixed = 1;
                else if (LONG("--basic-regexp")) {}
                else if (LONG("--ignore-case")) g_icase = 1, cflags |= REG_ICASE;
                else if (LONG("--no-ignore-case")) g_icase = 0, cflags &= ~REG_ICASE;
                else if (LONG("--regexp") || LONG("--file") || LONG("--max-count") || LONG("--after-context") || LONG("--before-context") ||
                         LONG("--context") || LONG("--include") || LONG("--exclude") || LONG("--exclude-dir") || LONG("--binary-files") ||
                         LONG("--label")) {
                    if (!v) {
                        if (i + 1 >= argc)
                            die("option %s needs an argument", a);
                        v = argv[++i];
                    }
                    if (!pass)
                        continue;
                    if (LONG("--regexp")) add_patterns(v, cflags), havepat = 1;
                    else if (LONG("--file")) goto patfile;
                    else if (LONG("--max-count")) gr_max = gr_long(v);
                    else if (LONG("--after-context")) gr_after = gr_long(v);
                    else if (LONG("--before-context")) gr_before = gr_long(v);
                    else if (LONG("--context")) gr_after = gr_before = gr_long(v);
                    else if (LONG("--include")) gr_add(&gr_inc, &gr_ninc, v);
                    else if (LONG("--exclude")) gr_add(&gr_exc, &gr_nexc, v);
                    else if (LONG("--exclude-dir")) gr_add(&gr_excdir, &gr_nexcdir, v);
                    else if (LONG("--binary-files")) gr_text = !strcmp(v, "text"), gr_skipbin = !strcmp(v, "without-match");
                } else if (!pass) continue;
                else if (LONG("--invert-match")) gr_invert = 1;
                else if (LONG("--word-regexp")) g_word = 1;
                else if (LONG("--line-regexp")) g_line = 1;
                else if (LONG("--count")) gr_count = 1;
                else if (LONG("--files-with-matches")) gr_list = 1, gr_lneg = 0;
                else if (LONG("--files-without-match")) gr_list = 1, gr_lneg = 1;
                else if (LONG("--line-number")) gr_number = 1;
                else if (LONG("--byte-offset")) gr_offset = 1;
                else if (LONG("--with-filename")) withname = 1, noname = 0;
                else if (LONG("--no-filename")) noname = 1, withname = 0;
                else if (LONG("--quiet") || LONG("--silent")) gr_quiet = 1;
                else if (LONG("--no-messages")) gr_silent = 1;
                else if (LONG("--only-matching")) gr_only = 1;
                else if (LONG("--text")) gr_text = 1;
                else if (LONG("--null")) gr_null = 1;
                else if (LONG("--recursive")) gr_rec = 1;
                else if (LONG("--dereference-recursive")) gr_rec = gr_follow = 1;
                else if (LONG("--line-buffered")) linebuf = 1;
                else if (LONG("--color") || LONG("--colour"))
                    color = v && !strcmp(v, "always") ? 1 : v && !strcmp(v, "never") ? 0 : isatty(1);
                else if (LONG("--help")) {
                    puts("usage: grep [-EFGivwxclLqnbHhoZsaIrR] [-e PATTERN] [-f FILE] [-m N] [-A N] [-B N] [-C N] [--include=GLOB] "
                         "[--exclude=GLOB] [--exclude-dir=GLOB] [--color[=WHEN]] PATTERN [FILE...]");
                    return 0;
                } else if (LONG("--version")) {
                    puts("grep (mbox)");
                    return 0;
                } else
                    die("unknown option %s", a);
#undef LONG
                continue;
            }
            for (p = a + 1; *p; p++) {
                switch (*p) {
                case 'E': cflags |= REG_EXTENDED; break;
                case 'F': g_fixed = 1; break;
                case 'G': break;
                case 'i': case 'y': g_icase = 1, cflags |= REG_ICASE; break;
                case 'e': case 'f': case 'm': case 'A': case 'B': case 'C':
                    v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : 0);
                    if (!v)
                        die("option -%c needs an argument", *p);
                    if (pass) {
                        if (*p == 'e') {
                            add_patterns(v, cflags);
                            havepat = 1;
                        } else if (*p == 'f') {
                            char *text;
                            size_t n;
                        patfile:
                            text = strcmp(v, "-") ? readfile(v, 0) : readall(0, 0);
                            if (!text)
                                die("%s: %s", v, strerror(errno));
                            n = strlen(text);
                            if (n && text[n - 1] == '\n')
                                text[n - 1] = 0;
                            if (n)
                                add_patterns(text, cflags);
                            havepat = 1;
                            if (a[1] == '-')
                                goto next;
                        } else if (*p == 'm')
                            gr_max = gr_long(v);
                        else if (*p == 'A')
                            gr_after = gr_long(v);
                        else if (*p == 'B')
                            gr_before = gr_long(v);
                        else
                            gr_after = gr_before = gr_long(v);
                    }
                    p = "x";
                    break;
                default:
                    if (!pass)
                        break;
                    switch (*p) {
                    case 'v': gr_invert = 1; break;
                    case 'q': gr_quiet = 1; break;
                    case 'c': gr_count = 1; break;
                    case 'l': gr_list = 1, gr_lneg = 0; break;
                    case 'L': gr_list = 1, gr_lneg = 1; break;
                    case 'n': gr_number = 1; break;
                    case 'b': gr_offset = 1; break;
                    case 'h': noname = 1, withname = 0; break;
                    case 'H': withname = 1, noname = 0; break;
                    case 's': gr_silent = 1; break;
                    case 'w': g_word = 1; break;
                    case 'x': g_line = 1; break;
                    case 'o': gr_only = 1; break;
                    case 'a': gr_text = 1; break;
                    case 'I': gr_skipbin = 1; break;
                    case 'Z': gr_null = 1; break;
                    case 'r': gr_rec = 1; break;
                    case 'R': gr_rec = gr_follow = 1; break;
                    case 'U': case 'T': break;
                    case 'P': die("-P (Perl's regular expressions) is not here: -E is");
                    default:
                        if (isdigit((unsigned char)*p)) { /* -3: three lines around */
                            gr_after = gr_before = strtol(p, (char **)&p, 10);
                            p--;
                            break;
                        }
                        die("unknown option -%c", *p);
                    }
                }
            }
        next:;
        }
    }
    i = 0;
    if (!havepat) {
        if (!nops)
            die("usage: grep [OPTIONS] PATTERN [FILE...]");
        add_patterns(ops[i++], cflags);
    }
    gr_color = color;
    if (linebuf)
        setvbuf(stdout, 0, _IOLBF, 0);
    for (pass = i; pass < nops; pass++) {
        struct stat st;
        if (stat(ops[pass], &st) == 0 && S_ISDIR(st.st_mode))
            anydir = 1;
    }
    gr_show = (withname || nops - i > 1 || (gr_rec && (anydir || nops == i))) && !noname;
    if (i == nops) {
        if (grep_path(gr_rec ? "." : "-", gr_rec ? 2 : 1))
            return 0;
    } else
        for (; i < nops; i++)
            if (grep_path(ops[i], 1))
                return 0;
    if (gr_errors)
        return 2;
    return gr_total ? 0 : 1;
}

/* diff: the longest common subsequence by dynamic programming over the part of
   the files between their common beginning and end */

typedef struct Lines {
    char **v;
    int n;
    int nonl; /* last line has no newline */
} Lines;

static void load(const char *name, Lines *l, int newfile)
{
    size_t len, i, s;
    char *text = strcmp(name, "-") ? readfile(name, &len) : readall(0, &len);
    int cap = 0;
    l->v = 0;
    l->n = 0;
    l->nonl = 0;
    if (!text) {
        if (newfile && errno == ENOENT)
            return;
        fflush(stdout);
        fprintf(stderr, "diff: %s: %s\n", name, strerror(errno));
        exit(2);
    }
    for (i = s = 0; i <= len; i++) {
        if (i == len && s == len)
            break;
        if (i == len || text[i] == '\n') {
            if (i == len)
                l->nonl = 1;
            text[i] = 0;
            if (l->n == cap) {
                cap = cap ? cap * 2 : 256;
                l->v = xrealloc(l->v, (size_t)cap * sizeof *l->v);
            }
            l->v[l->n++] = text + s;
            s = i + 1;
        }
    }
}

static void range(int a, int b, const char *sep)
{
    if (b <= a + 1)
        printf("%d", b > a ? a + 1 : a);
    else
        printf("%d%s%d", a + 1, sep, b);
}

static int diff_text_main(int argc, char **argv)
{
    Lines a, b;
    int i, brief = 0, unified = 0, ctx = 3, newfile = 0, pre, suf, n, m, x, y, differ = 0;
    int *lcs = 0;
    char *ea, *eb; /* edit marks: 1 = line is not common */
    const char *lab[2];
    int nlab = 0;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p = argv[i];
        if (!strcmp(p, "-q") || !strcmp(p, "--brief"))
            brief = 1;
        else if (!strcmp(p, "-u"))
            unified = 1;
        else if (!strncmp(p, "-U", 2)) {
            unified = 1;
            ctx = atoi(p[2] ? p + 2 : argv[++i]);
        } else if (!strcmp(p, "-N"))
            newfile = 1;
        else if ((!strcmp(p, "-L") || !strcmp(p, "--label")) && i + 1 < argc) {
            if (nlab < 2)
                lab[nlab++] = argv[i + 1];
            i++;
        } else if (!strcmp(p, "-uN") || !strcmp(p, "-Nu") || !strcmp(p, "-Naur") || !strcmp(p, "-ur"))
            unified = newfile = 1;
        else if (strcmp(p, "-a") && strcmp(p, "-p") && strcmp(p, "-b") && strcmp(p, "-w") && strcmp(p, "-s") && strcmp(p, "--text") && strcmp(p, "--report-identical-files"))
            die("bad option %s", p);
    }
    if (argc - i != 2)
        die("need two files");
    if (strcmp(argv[i], "-") && strcmp(argv[i + 1], "-")) {
        /* before anything is loaded: files that are the same bytes (most of diff -r, files of any size), and those
           that differ when that is all that is asked, or that are not text */
        int same = box_same_files(argv[i], argv[i + 1]), fd, k, bin = 0, text = 0;
        for (k = 1; k < i; k++)
            if (!strcmp(argv[k], "-a") || !strcmp(argv[k], "--text"))
                text = 1;
            else if (same == 1 && (!strcmp(argv[k], "-s") || !strcmp(argv[k], "--report-identical-files")))
                printf("Files %s and %s are identical\n", argv[i], argv[i + 1]);
        if (same == 1)
            return 0;
        for (k = 0; k < 2 && same == 0 && !text; k++)
            if ((fd = open(argv[i + k], O_RDONLY)) >= 0) {
                char head[32768];
                long r = read(fd, head, sizeof head);
                if (r > 0 && memchr(head, 0, (size_t)r))
                    bin = 1;
                close(fd);
            }
        if (same == 0 && (brief || bin)) {
            printf("%s %s and %s differ\n", bin && !brief ? "Binary files" : "Files", argv[i], argv[i + 1]);
            return 1;
        }
    }
    load(argv[i], &a, newfile);
    load(argv[i + 1], &b, newfile);
    for (pre = 0; pre < a.n && pre < b.n && !strcmp(a.v[pre], b.v[pre]); pre++)
        ;
    for (suf = 0; suf < a.n - pre && suf < b.n - pre && !strcmp(a.v[a.n - 1 - suf], b.v[b.n - 1 - suf]); suf++)
        ;
    n = a.n - pre - suf;
    m = b.n - pre - suf;
    if (!n && !m && a.nonl == b.nonl)
        return 0;
    if (brief) {
        printf("Files %s and %s differ\n", argv[i], argv[i + 1]);
        return 1;
    }
    ea = xmalloc((size_t)a.n + 1);
    eb = xmalloc((size_t)b.n + 1);
    memset(ea, 0, (size_t)a.n + 1);
    memset(eb, 0, (size_t)b.n + 1);
    memset(ea + pre, 1, (size_t)n);
    memset(eb + pre, 1, (size_t)m);
    if (a.nonl != b.nonl && !n && !m && a.n && b.n)
        ea[a.n - 1] = eb[b.n - 1] = 1;
    if (n && m && (double)n * (double)m <= 2.0e7) {
        int w = m + 1;
        lcs = xmalloc((size_t)(n + 1) * (size_t)w * sizeof *lcs);
        for (x = n; x >= 0; x--)
            for (y = m; y >= 0; y--) {
                if (x == n || y == m)
                    lcs[x * w + y] = 0;
                else if (!strcmp(a.v[pre + x], b.v[pre + y]))
                    lcs[x * w + y] = lcs[(x + 1) * w + y + 1] + 1;
                else
                    lcs[x * w + y] = lcs[(x + 1) * w + y] > lcs[x * w + y + 1] ? lcs[(x + 1) * w + y] : lcs[x * w + y + 1];
            }
        for (x = y = 0; x < n && y < m;) {
            if (!strcmp(a.v[pre + x], b.v[pre + y])) {
                ea[pre + x++] = 0;
                eb[pre + y++] = 0;
            } else if (lcs[(x + 1) * w + y] >= lcs[x * w + y + 1])
                x++;
            else
                y++;
        }
        free(lcs);
    }
    if (unified) {
        printf("--- %s\n+++ %s\n", nlab > 0 ? lab[0] : argv[i], nlab > 1 ? lab[1] : argv[i + 1]);
    }
    for (x = y = 0; x < a.n || y < b.n;) {
        int x0, y0, x1, y1;
        if (x < a.n && y < b.n && !ea[x] && !eb[y]) {
            x++;
            y++;
            continue;
        }
        differ = 1;
        x0 = x;
        y0 = y;
        if (!unified) {
            while (x < a.n && ea[x])
                x++;
            while (y < b.n && eb[y])
                y++;
            range(x0, x, ",");
            putchar(x == x0 ? 'a' : y == y0 ? 'd' : 'c');
            range(y0, y, ",");
            putchar('\n');
            for (x1 = x0; x1 < x; x1++)
                printf("< %s\n", a.v[x1]);
            if (x > x0 && y > y0)
                puts("---");
            for (y1 = y0; y1 < y; y1++)
                printf("> %s\n", b.v[y1]);
        } else {
            int sx = x0 - ctx < 0 ? 0 : x0 - ctx, sy = y0 - (x0 - sx), gap;
            /* extend the hunk while changes are within 2*ctx lines of each other */
            for (;;) {
                while ((x < a.n && ea[x]) || (y < b.n && eb[y])) {
                    if (x < a.n && ea[x])
                        x++;
                    else
                        y++;
                }
                for (gap = 0; x + gap < a.n && y + gap < b.n && !ea[x + gap] && !eb[y + gap] && gap <= 2 * ctx; gap++)
                    ;
                if (gap <= 2 * ctx && (x + gap < a.n || y + gap < b.n)) {
                    x += gap;
                    y += gap;
                    continue;
                }
                break;
            }
            x1 = x + ctx > a.n ? a.n : x + ctx;
            y1 = y + (x1 - x);
            if (y1 > b.n)
                y1 = b.n;
            printf("@@ -%d", x1 - sx ? sx + 1 : sx);
            if (x1 - sx != 1)
                printf(",%d", x1 - sx);
            printf(" +%d", y1 - sy ? sy + 1 : sy);
            if (y1 - sy != 1)
                printf(",%d", y1 - sy);
            puts(" @@");
            {
                int px = sx, py = sy;
                while (px < x1 || py < y1) {
                    if (px < x1 && ea[px])
                        printf("-%s\n", a.v[px++]);
                    else if (py < y1 && eb[py])
                        printf("+%s\n", b.v[py++]);
                    else {
                        printf(" %s\n", a.v[px]);
                        px++;
                        py++;
                    }
                }
            }
            x = x1;
            y = y1;
        }
    }
    if (a.nonl != b.nonl)
        differ = 1;
    return differ;
}

/* diff -r (and -x PATTERN, which a name of either tree matching it leaves out): two directories compared name by name, as GNU
   diff does: "Only in DIR: NAME" for a name one side lacks, each pair of files by the text diff above (with -q: by their bytes,
   "Files A and B differ"), directories in turn; a file against a directory is a difference too. Status 1 on any difference. */
static char **dx_pat;
static int dx_npat, dx_brief;
static char **dx_opts;
static int dx_nopts;

static int dx_skip(const char *name)
{
    int k;
    for (k = 0; k < dx_npat; k++)
        if (fnmatch(dx_pat[k], name, 0) == 0)
            return 1;
    return 0;
}

static int dx_cmpcmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static char **dx_list(const char *d, int *n)
{
    DIR *dp = opendir(d);
    struct dirent *e;
    char **v = 0;
    int cap = 0;
    *n = 0;
    if (!dp)
        return 0;
    v = xmalloc(sizeof *v); /* (an empty directory is a list too, not a failure) */
    cap = 1;
    while ((e = readdir(dp)) != 0) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || dx_skip(e->d_name))
            continue;
        if (*n == cap) {
            cap = cap ? 2 * cap : 32;
            v = xrealloc(v, (size_t)cap * sizeof *v);
        }
        v[(*n)++] = xstrdup(e->d_name);
    }
    closedir(dp);
    qsort(v, (size_t)*n, sizeof *v, dx_cmpcmp);
    return v;
}

static char *dx_join(const char *a, const char *b)
{
    char *p = xmalloc(strlen(a) + strlen(b) + 2);
    sprintf(p, "%s%s%s", a, *a && a[strlen(a) - 1] == '/' ? "" : "/", b);
    return p;
}

static int dx_bytes_differ(const char *a, const char *b)
{
    size_t na, nb;
    char *x = readfile(a, &na), *y = readfile(b, &nb);
    int d = !x || !y || na != nb || memcmp(x, y, na) != 0;
    free(x);
    free(y);
    return d;
}

static int dx_files(const char *a, const char *b)
{
    char **v;
    int k, n = 0, r;
    if (dx_brief) {
        if (!dx_bytes_differ(a, b))
            return 0;
        fflush(stdout);
        printf("Files %s and %s differ\n", a, b);
        return 1;
    }
    v = xmalloc((size_t)(dx_nopts + 4) * sizeof *v);
    v[n++] = "diff";
    for (k = 0; k < dx_nopts; k++)
        v[n++] = dx_opts[k];
    v[n++] = (char *)a, v[n++] = (char *)b, v[n] = 0;
    fflush(stdout);
    if (!dx_bytes_differ(a, b))
        r = 0;
    else {
        printf("diff -r %s %s\n", a, b);
        r = diff_text_main(n, v);
    }
    free(v);
    return r;
}

static int dx_dirs(const char *a, const char *b)
{
    int na, nb, i = 0, j = 0, r = 0;
    char **va = dx_list(a, &na), **vb = dx_list(b, &nb);
    if (!va || !vb) {
        fprintf(stderr, "diff: %s: %s\n", va ? b : a, strerror(errno));
        return 2;
    }
    while (i < na || j < nb) {
        int c = i >= na ? 1 : j >= nb ? -1 : strcmp(va[i], vb[j]);
        if (c < 0) {
            printf("Only in %s: %s\n", a, va[i++]);
            r |= 1;
        } else if (c > 0) {
            printf("Only in %s: %s\n", b, vb[j++]);
            r |= 1;
        } else {
            char *pa = dx_join(a, va[i]), *pb = dx_join(b, vb[j]);
            struct stat sa, sb;
            int da = stat(pa, &sa) == 0 && S_ISDIR(sa.st_mode), db = stat(pb, &sb) == 0 && S_ISDIR(sb.st_mode);
            if (stat(pa, &sa) != 0 && stat(pb, &sb) != 0 && lstat(pa, &sa) == 0 && lstat(pb, &sb) == 0 && S_ISLNK(sa.st_mode) &&
                S_ISLNK(sb.st_mode)) {
                /* two links that lead nowhere: the same if they say the same */
                char la[4096], lb[4096];
                long na = readlink(pa, la, sizeof la), nb2 = readlink(pb, lb, sizeof lb);
                if (na != nb2 || na < 0 || memcmp(la, lb, (size_t)na)) {
                    printf("Symbolic links %s and %s differ\n", pa, pb);
                    r |= 1;
                }
            } else if (da && db)
                r |= dx_dirs(pa, pb);
            else if (da != db) {
                printf("File %s is a %s while file %s is a %s\n", pa, da ? "directory" : "regular file", pb, db ? "directory" : "regular file");
                r |= 1;
            } else
                r |= dx_files(pa, pb);
            free(pa), free(pb);
            i++, j++;
        }
    }
    return r;
}

int diff_main(int argc, char **argv)
{
    int i, rec = 0, n = 1;
    char **v = xmalloc((size_t)(argc + 1) * sizeof *v);
    struct stat sa, sb;
    v[0] = argv[0];
    dx_npat = 0, dx_brief = 0;
    dx_pat = xmalloc((size_t)(argc + 1) * sizeof *dx_pat);
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p = argv[i];
        if (!strcmp(p, "-r") || !strcmp(p, "--recursive"))
            rec = 1;
        else if (!strcmp(p, "-x") && i + 1 < argc)
            dx_pat[dx_npat++] = argv[++i];
        else if (!strncmp(p, "--exclude=", 10))
            dx_pat[dx_npat++] = (char *)p + 10;
        else if (p[1] != '-' && strchr(p, 'r') && strspn(p + 1, "rqNuabwsp") == strlen(p + 1)) {
            /* a cluster with r in it (-rq, -ru, -Naur): r here, the rest as its own options */
            const char *c;
            rec = 1;
            for (c = p + 1; *c; c++)
                if (*c != 'r') {
                    char *o = xmalloc(3);
                    o[0] = '-', o[1] = *c, o[2] = 0;
                    v[n++] = o;
                    if (*c == 'q')
                        dx_brief = 1;
                }
        } else {
            if (!strcmp(p, "-q") || !strcmp(p, "--brief"))
                dx_brief = 1;
            v[n++] = argv[i];
            if ((!strcmp(p, "-L") || !strcmp(p, "--label")) && i + 1 < argc)
                v[n++] = argv[++i];
        }
    }
    if (!rec || argc - i != 2 || stat(argv[i], &sa) != 0 || stat(argv[i + 1], &sb) != 0 || !S_ISDIR(sa.st_mode) || !S_ISDIR(sb.st_mode)) {
        for (; i < argc; i++)
            v[n++] = argv[i];
        v[n] = 0;
        return diff_text_main(n, v);
    }
    dx_opts = v + 1, dx_nopts = n - 1;
    return dx_dirs(argv[i], argv[i + 1]);
}
