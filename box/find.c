/* find: the primaries of GNU find that people and build scripts use; errors and statuses as it has them. */
#include "box.h"
#include <grp.h>
#include <pwd.h>
#include <sys/sysmacros.h>

int box_parse_mode(const char *s, int old, int dir); /* fops.c */
static void f_die(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "find: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}
#define die f_die

enum { F_TRUE, F_NAME, F_INAME, F_PATH, F_TYPE, F_NEWER, F_PRUNE, F_PRINT, F_PRINT0, F_PRINTF, F_EXEC, F_AND, F_OR,
       F_NOT, F_EMPTY, F_DELETE, F_QUIT, F_SIZE, F_MTIME, F_PERM, F_FALSE, F_REGEX,
       F_MIN, F_NEWERXY, F_USER, F_GROUP, F_NOUSER, F_NOGROUP, F_LS, F_SAMEFILE, F_INUM, F_LINKS, F_ACCESS, F_LNAME, F_IPATH, F_XTYPE, F_EXECDIR };

typedef struct Expr {
    int op;
    struct Expr *a, *b;
    const char *s;
    char **argv; /* -exec */
    int argc, plus;
    long n;
    int cmp; /* -1 less, 0 equal, 1 more */
    char **batch;
    int nbatch;
    regex_t re; /* -regex / -iregex */
    int which;  /* a, c, m: which time; r, w, x: which access */
    struct timespec ts;
    dev_t dev;
    ino_t ino;
} Expr;

static char **fv;
static int fi_, fn_;
static int maxdepth = 1000000, mindepth, depthfirst, follow, hasaction, pruned, quit, fstatus, xdev;
static time_t f_now;
static struct timespec f_now_ts;
static int depth_asked, has_prune, has_delete, follow_args;
static Expr *execs[32];
static int regex_ext; /* -regextype posix-extended / egrep: extended; otherwise (emacs, posix-basic) basic */
static int nexecs;

static Expr *f_or(void);

static Expr *f_new(int op, Expr *a, Expr *b)
{
    Expr *e = xmalloc(sizeof *e);
    memset(e, 0, sizeof *e);
    e->op = op;
    e->a = a;
    e->b = b;
    return e;
}

static const char *f_arg(const char *what)
{
    if (fi_ >= fn_)
        die("missing argument to '%s'", what);
    return fv[fi_++];
}

static void f_num(Expr *e, const char *s)
{
    e->cmp = *s == '+' ? 1 : *s == '-' ? -1 : 0;
    e->n = atol(*s == '+' || *s == '-' ? s + 1 : s);
    e->s = s;
}

static Expr *f_primary(void)
{
    const char *a;
    Expr *e;
    if (fi_ >= fn_)
        die("missing expression");
    a = fv[fi_++];
    if (!strcmp(a, "(")) {
        e = f_or();
        if (fi_ >= fn_ || strcmp(fv[fi_], ")"))
            die("invalid expression; I was expecting to find a ')' somewhere but did not see one.");
        fi_++;
        return e;
    }
    if (!strcmp(a, "!") || !strcmp(a, "-not"))
        return f_new(F_NOT, f_primary(), 0);
    if (!strcmp(a, "-name") || !strcmp(a, "-iname") || !strcmp(a, "-path") || !strcmp(a, "-wholename")) {
        e = f_new(a[1] == 'n' ? F_NAME : a[1] == 'i' ? F_INAME : F_PATH, 0, 0);
        e->s = f_arg(a);
        return e;
    }
    if (!strcmp(a, "-regextype")) {
        const char *t = f_arg(a);
        regex_ext = !strcmp(t, "posix-extended") || !strcmp(t, "egrep") || !strcmp(t, "posix-egrep") || !strcmp(t, "awk");
        return f_new(F_TRUE, 0, 0);
    }
    if (!strcmp(a, "-regex") || !strcmp(a, "-iregex")) {
        /* the whole path matches (as GNU find's): the pattern anchored at both ends */
        char *p;
        size_t n;
        e = f_new(F_REGEX, 0, 0);
        e->s = f_arg(a);
        n = strlen(e->s);
        p = xmalloc(n + 5);
        if (regex_ext)
            sprintf(p, "^(%s)$", e->s);
        else
            sprintf(p, "^\\(%s\\)$", e->s);
        if (regcomp(&e->re, p, REG_NOSUB | (regex_ext ? REG_EXTENDED : 0) | (a[1] == 'i' ? REG_ICASE : 0)) != 0)
            die("-regex %s: not a regular expression", e->s);
        free(p);
        return e;
    }
    if (!strcmp(a, "-type") || !strcmp(a, "-xtype")) {
        const char *q;
        e = f_new(a[1] == 'x' ? F_XTYPE : F_TYPE, 0, 0);
        e->s = f_arg(a);
        for (q = e->s; *q; q++)
            if ((q - e->s) % 2 == 0 ? !strchr("fdlpscb", *q) : *q != ',')
                die(q[0] == ',' || (q - e->s) % 2 ? "Must separate multiple arguments to %s using: ','" : "Unknown argument to %s: %c", a, *q);
        if (!*e->s)
            die("Arguments to %s should contain at least one letter", a);
        return e;
    }
    if (!strcmp(a, "-newer")) {
        struct stat st;
        e = f_new(F_NEWER, 0, 0);
        e->s = f_arg(a);
        if (stat(e->s, &st) < 0)
            die("%s: %s", e->s, strerror(errno));
        e->n = (long)st.st_mtime;
        return e;
    }
    if (!strcmp(a, "-size") || !strcmp(a, "-mtime") || !strcmp(a, "-perm")) {
        e = f_new(a[1] == 's' ? F_SIZE : a[1] == 'm' ? F_MTIME : F_PERM, 0, 0);
        f_num(e, f_arg(a));
        e->which = 'm';
        if (e->op == F_SIZE) {
            const char *q = e->s + (*e->s == '+' || *e->s == '-');
            size_t d = strspn(q, "0123456789");
            if (!d)
                die("invalid argument `%s' to `-size'", e->s);
            if (q[d] && (!strchr("bcwkMG", q[d]) || q[d + 1]))
                die("invalid -size type `%c'", q[d]);
        }
        if (e->op == F_PERM) {
            const char *m = *e->s == '-' || *e->s == '/' ? e->s + 1 : e->s;
            int v = isdigit((unsigned char)*m) ? (int)strtol(m, 0, 8) : box_parse_mode(m, 0, 0);
            if (v < 0 || (isdigit((unsigned char)*m) && m[strspn(m, "01234567")]))
                die("invalid mode '%s'", e->s);
            e->n = v;
        }
        return e;
    }
    if (!strcmp(a, "-mmin") || !strcmp(a, "-amin") || !strcmp(a, "-cmin") || !strcmp(a, "-atime") || !strcmp(a, "-ctime")) {
        e = f_new(a[2] == 'm' ? F_MIN : F_MTIME, 0, 0);
        e->which = a[1];
        f_num(e, f_arg(a));
        return e;
    }
    if (!strncmp(a, "-newer", 6) && strlen(a) == 8 && strchr("acm", a[6]) && strchr("acmt", a[7])) {
        const char *v;
        struct stat st;
        e = f_new(F_NEWERXY, 0, 0);
        e->which = a[6];
        v = f_arg(a);
        if (a[7] == 't') {
            time_t t;
            long ns = 0;
            if (!box_getdate(v, time(0), &t, &ns))
                die("I cannot figure out how to interpret '%s' as a date or time", v);
            e->ts.tv_sec = t, e->ts.tv_nsec = ns;
        } else {
            if (stat(v, &st) < 0)
                die("'%s': %s", v, strerror(errno));
            e->ts = a[7] == 'a' ? st.st_atim : a[7] == 'c' ? st.st_ctim : st.st_mtim;
        }
        return e;
    }
    if (!strcmp(a, "-anewer") || !strcmp(a, "-cnewer")) {
        struct stat st;
        const char *v = f_arg(a);
        e = f_new(F_NEWERXY, 0, 0);
        e->which = a[1];
        if (stat(v, &st) < 0)
            die("'%s': %s", v, strerror(errno));
        e->ts = st.st_mtim;
        return e;
    }
    if (!strcmp(a, "-user") || !strcmp(a, "-uid")) {
        const char *v = f_arg(a);
        struct passwd *pw = a[2] == 's' ? getpwnam(v) : 0;
        char *end;
        e = f_new(F_USER, 0, 0);
        e->n = pw ? (long)pw->pw_uid : strtol(v, &end, 10);
        if (!pw && (!*v || *end))
            die(a[2] == 's' ? "'%s' is not the name of a known user" : "invalid argument '%s' to '-uid'", v);
        return e;
    }
    if (!strcmp(a, "-group") || !strcmp(a, "-gid")) {
        const char *v = f_arg(a);
        struct group *gr = a[2] == 'r' ? getgrnam(v) : 0;
        char *end;
        e = f_new(F_GROUP, 0, 0);
        e->n = gr ? (long)gr->gr_gid : strtol(v, &end, 10);
        if (!gr && (!*v || *end))
            die(a[2] == 'r' ? "'%s' is not the name of an existing group" : "invalid argument '%s' to '-gid'", v);
        return e;
    }
    if (!strcmp(a, "-nouser"))
        return f_new(F_NOUSER, 0, 0);
    if (!strcmp(a, "-nogroup"))
        return f_new(F_NOGROUP, 0, 0);
    if (!strcmp(a, "-ls")) {
        hasaction = 1;
        return f_new(F_LS, 0, 0);
    }
    if (!strcmp(a, "-samefile")) {
        struct stat st;
        const char *v = f_arg(a);
        e = f_new(F_SAMEFILE, 0, 0);
        if (stat(v, &st) < 0)
            die("'%s': %s", v, strerror(errno));
        e->dev = st.st_dev, e->ino = st.st_ino;
        return e;
    }
    if (!strcmp(a, "-inum") || !strcmp(a, "-links")) {
        e = f_new(a[1] == 'i' ? F_INUM : F_LINKS, 0, 0);
        f_num(e, f_arg(a));
        return e;
    }
    if (!strcmp(a, "-readable") || !strcmp(a, "-writable") || !strcmp(a, "-executable")) {
        e = f_new(F_ACCESS, 0, 0);
        e->which = a[1] == 'e' ? 'x' : a[1];
        return e;
    }
    if (!strcmp(a, "-lname") || !strcmp(a, "-ilname")) {
        e = f_new(F_LNAME, 0, 0);
        e->s = f_arg(a);
        e->which = a[1] == 'i';
        return e;
    }
    if (!strcmp(a, "-ipath") || !strcmp(a, "-iwholename")) {
        e = f_new(F_IPATH, 0, 0);
        e->s = f_arg(a);
        return e;
    }
    if (!strcmp(a, "-daystart") || !strcmp(a, "-ignore_readdir_race") || !strcmp(a, "-noignore_readdir_race") || !strcmp(a, "-nowarn") || !strcmp(a, "-warn"))
        return f_new(F_TRUE, 0, 0);
    if (!strcmp(a, "-maxdepth")) {
        const char *v = f_arg(a);
        if (!*v || v[strspn(v, "0123456789")])
            die("Expected a positive decimal integer argument to %s, but got '%s'", a, v);
        maxdepth = atoi(v);
        return f_new(F_TRUE, 0, 0);
    }
    if (!strcmp(a, "-mindepth")) {
        const char *v = f_arg(a);
        if (!*v || v[strspn(v, "0123456789")])
            die("Expected a positive decimal integer argument to %s, but got '%s'", a, v);
        mindepth = atoi(v);
        return f_new(F_TRUE, 0, 0);
    }
    if (!strcmp(a, "-depth") || !strcmp(a, "-d")) {
        depthfirst = 1;
        depth_asked = 1;
        return f_new(F_TRUE, 0, 0);
    }
    if (!strcmp(a, "-follow")) {
        follow = 1;
        return f_new(F_TRUE, 0, 0);
    }
    if (!strcmp(a, "-xdev") || !strcmp(a, "-mount")) {
        xdev = 1;
        return f_new(F_TRUE, 0, 0);
    }
    if (!strcmp(a, "-noleaf") || !strcmp(a, "-true"))
        return f_new(F_TRUE, 0, 0);
    if (!strcmp(a, "-false"))
        return f_new(F_FALSE, 0, 0);
    if (!strcmp(a, "-prune")) {
        has_prune = 1;
        return f_new(F_PRUNE, 0, 0);
    }
    if (!strcmp(a, "-empty"))
        return f_new(F_EMPTY, 0, 0);
    if (!strcmp(a, "-quit")) {
        return f_new(F_QUIT, 0, 0);
    }
    if (!strcmp(a, "-delete")) {
        hasaction = 1;
        depthfirst = 1;
        has_delete = 1;
        return f_new(F_DELETE, 0, 0);
    }
    if (!strcmp(a, "-print") || !strcmp(a, "-print0")) {
        hasaction = 1;
        return f_new(a[6] ? F_PRINT0 : F_PRINT, 0, 0);
    }
    if (!strcmp(a, "-printf")) {
        hasaction = 1;
        e = f_new(F_PRINTF, 0, 0);
        e->s = f_arg(a);
        return e;
    }
    if (!strcmp(a, "-exec") || !strcmp(a, "-execdir")) {
        hasaction = 1;
        e = f_new(a[5] ? F_EXECDIR : F_EXEC, 0, 0);
        e->argv = fv + fi_;
        while (fi_ < fn_ && strcmp(fv[fi_], ";") && !(!strcmp(fv[fi_], "+") && fi_ > 0 && !strcmp(fv[fi_ - 1], "{}"))) {
            fi_++;
            e->argc++;
        }
        if (fi_ >= fn_)
            die("missing argument to '%s'", a);
        if (!strcmp(fv[fi_], "+") && e->op == F_EXEC) {
            e->plus = 1;
            e->argc--;
            if (nexecs < 32)
                execs[nexecs++] = e;
        }
        fi_++;
        return e;
    }
    die(a[0] == '-' ? "unknown predicate '%s'" : "paths must precede expression: '%s'", a);
    return 0;
}

static Expr *f_and(void)
{
    Expr *e = f_primary();
    while (fi_ < fn_ && strcmp(fv[fi_], "-o") && strcmp(fv[fi_], "-or") && strcmp(fv[fi_], ")")) {
        if (!strcmp(fv[fi_], "-a") || !strcmp(fv[fi_], "-and"))
            fi_++;
        e = f_new(F_AND, e, f_primary());
    }
    return e;
}

static Expr *f_or(void)
{
    Expr *e = f_and();
    while (fi_ < fn_ && (!strcmp(fv[fi_], "-o") || !strcmp(fv[fi_], "-or"))) {
        fi_++;
        e = f_new(F_OR, e, f_and());
    }
    return e;
}

static void run_batch(Expr *e)
{
    char **v;
    int i;
    if (!e->nbatch)
        return;
    v = xmalloc((size_t)(e->argc + e->nbatch + 1) * sizeof *v);
    memcpy(v, e->argv, (size_t)e->argc * sizeof *v);
    memcpy(v + e->argc, e->batch, (size_t)e->nbatch * sizeof *v);
    v[e->argc + e->nbatch] = 0;
    if (box_spawn(v))
        fstatus = 1;
    for (i = 0; i < e->nbatch; i++)
        free(e->batch[i]);
    free(v);
    e->nbatch = 0;
}

static const char *f_base(const char *path)
{
    static char buf[4096];
    const char *s = strrchr(path, '/');
    size_t n = strlen(path);
    if (!s || s[1] || n < 2 || n >= sizeof buf)
        return s && s[1] ? s + 1 : path;
    /* d/ and d//: the name is d */
    memcpy(buf, path, n + 1);
    while (n > 1 && buf[n - 1] == '/')
        buf[--n] = 0;
    s = strrchr(buf, '/');
    return s && s[1] ? s + 1 : buf;
}

static void f_mode_text(mode_t m, char *s)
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
static char f_kind(mode_t m)
{
    return S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISREG(m) ? 'f' : S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : 'U';
}
static const char *f_user(uid_t u)
{
    static char b[40];
    struct passwd *p = getpwuid(u);
    if (p)
        snprintf(b, sizeof b, "%s", p->pw_name);
    else
        snprintf(b, sizeof b, "%u", (unsigned)u);
    return b;
}
static const char *f_group(gid_t g)
{
    static char b[40];
    struct group *p = getgrgid(g);
    if (p)
        snprintf(b, sizeof b, "%s", p->gr_name);
    else
        snprintf(b, sizeof b, "%u", (unsigned)g);
    return b;
}
/* %Tk, %Ak, %Ck: one field of a time */
static void f_time(struct timespec ts, int k, char *out, size_t n)
{
    time_t t = ts.tv_sec;
    struct tm *tm = localtime(&t);
    char a[64];
    switch (k) {
    case '@': snprintf(out, n, "%lld.%09ld0", (long long)ts.tv_sec, (long)ts.tv_nsec); break;
    case 'S': snprintf(out, n, "%02d.%09ld0", tm->tm_sec, (long)ts.tv_nsec); break;
    case 'T': snprintf(out, n, "%02d:%02d:%02d.%09ld0", tm->tm_hour, tm->tm_min, tm->tm_sec, (long)ts.tv_nsec); break;
    case '+': snprintf(out, n, "%04d-%02d-%02d+%02d:%02d:%02d.%09ld0", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, (long)ts.tv_nsec); break;
    case 'c': strftime(out, n, "%a %b %e %H:%M:%S %Y", tm); break;
    case 0: strftime(a, sizeof a, "%a %b %d %H:%M:%S", tm), snprintf(out, n, "%s.%09ld0 %d", a, (long)ts.tv_nsec, tm->tm_year + 1900); break;
    default: {
        char f[3];
        f[0] = '%', f[1] = (char)k, f[2] = 0;
        if (!strchr("aAbBdDeFgGhHIjklmMnprRstuUVwWxXyYzZ", k) || !strftime(out, n, f, tm))
            snprintf(out, n, "%%%c", k);
    }
    }
}
static void f_printf(const char *fmt, const char *path, const char *start, struct stat *st, int depth)
{
    const char *p;
    for (p = fmt; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'c') {
                fflush(stdout);
                return;
            }
            if (*p >= '0' && *p <= '7') {
                int v = 0, k = 0;
                for (; k < 3 && *p >= '0' && *p <= '7'; k++, p++)
                    v = v * 8 + *p - '0';
                p--;
                putchar(v);
            } else
                putchar(*p == 'n' ? '\n' : *p == 't' ? '\t' : *p == 'a' ? 7 : *p == 'b' ? 8 : *p == 'f' ? 12 : *p == 'r' ? '\r' : *p == 'v' ? 11 : *p);
        } else if (*p == '%' && p[1] == '%') {
            putchar('%');
            p++;
        } else if (*p == '%' && p[1]) {
            char spec[40], text[4200], num[64];
            const char *str = text;
            size_t k = 0;
            int isnum = 0;
            spec[k++] = '%';
            for (p++; *p && strchr("-+ #0123456789.", *p) && k < sizeof spec - 4; p++)
                spec[k++] = *p;
            spec[k] = 0;
            text[0] = 0;
            switch (*p) {
            case 'p': str = path; break;
            case 'f': {
                /* (the name as it was given: d/ stays d/) */
                size_t n = strlen(path);
                while (n > 1 && path[n - 1] == '/')
                    n--;
                while (n > 0 && path[n - 1] != '/')
                    n--;
                str = path[n] ? path + n : path;
                break;
            }
            case 'P': {
                size_t n = strlen(start);
                const char *r = path + (strlen(path) < n ? 0 : n);
                while (*r == '/')
                    r++;
                str = r;
                break;
            }
            case 'H': str = start; break;
            case 'h': {
                const char *sl = strrchr(path, '/');
                if (sl && sl != path)
                    snprintf(text, sizeof text, "%.*s", (int)(sl - path), path);
                else
                    snprintf(text, sizeof text, sl ? "/" : ".");
                break;
            }
            case 's': snprintf(num, sizeof num, "%lld", (long long)st->st_size), str = num, isnum = 1; break;
            case 'b': snprintf(num, sizeof num, "%lld", (long long)st->st_blocks), str = num, isnum = 1; break;
            case 'k': snprintf(num, sizeof num, "%lld", ((long long)st->st_blocks + 1) / 2), str = num, isnum = 1; break;
            case 'm': snprintf(num, sizeof num, "%o", (unsigned)(st->st_mode & 07777)), str = num, isnum = 1; break;
            case 'M': f_mode_text(st->st_mode, text); break;
            case 'n': snprintf(num, sizeof num, "%lu", (unsigned long)st->st_nlink), str = num, isnum = 1; break;
            case 'i': snprintf(num, sizeof num, "%llu", (unsigned long long)st->st_ino), str = num, isnum = 1; break;
            case 'd': snprintf(num, sizeof num, "%d", depth), str = num, isnum = 1; break;
            case 'D': snprintf(num, sizeof num, "%llu", (unsigned long long)st->st_dev), str = num, isnum = 1; break;
            case 'U': snprintf(num, sizeof num, "%u", (unsigned)st->st_uid), str = num, isnum = 1; break;
            case 'G': snprintf(num, sizeof num, "%u", (unsigned)st->st_gid), str = num, isnum = 1; break;
            case 'u': str = f_user(st->st_uid); break;
            case 'g': str = f_group(st->st_gid); break;
            case 'l': {
                long n = S_ISLNK(st->st_mode) ? readlink(path, text, sizeof text - 1) : 0;
                text[n > 0 ? n : 0] = 0;
                break;
            }
            case 'y': text[0] = f_kind(st->st_mode), text[1] = 0; break;
            case 'Y': {
                struct stat t;
                if (!S_ISLNK(st->st_mode))
                    text[0] = f_kind(st->st_mode);
                else if (stat(path, &t) == 0)
                    text[0] = f_kind(t.st_mode);
                else
                    text[0] = errno == ELOOP ? 'L' : 'N';
                text[1] = 0;
                break;
            }
            case 'T': case 'A': case 'C': {
                struct timespec ts = *p == 'T' ? st->st_mtim : *p == 'A' ? st->st_atim : st->st_ctim;
                if (!p[1]) {
                    text[0] = 0;
                    break;
                }
                p++;
                f_time(ts, *p, text, sizeof text);
                break;
            }
            case 't': f_time(st->st_mtim, 0, text, sizeof text); break;
            case 'a': f_time(st->st_atim, 0, text, sizeof text); break;
            case 'c': f_time(st->st_ctim, 0, text, sizeof text); break;
            case 'S': snprintf(text, sizeof text, "%g", st->st_size ? (double)st->st_blocks * 512 / (double)st->st_size : 1.0); break;
            default:
                fflush(stdout);
                fprintf(stderr, "find: warning: unrecognized format directive `%%%c'\n", *p);
                putchar('%');
                putchar(*p);
                continue;
            }
            (void)isnum;
            spec[k++] = 's', spec[k] = 0;
            printf(spec, str);
        } else
            putchar(*p);
    }
}

static int f_depth;
static int f_type_is(const char *list, mode_t m)
{
    const char *p;
    char k = f_kind(m);
    for (p = list; *p; p++)
        if (*p == k)
            return 1;
    return 0;
}
static int f_lower_match(const char *pat, const char *text)
{
    char *a = xstrdup(pat), *b = xstrdup(text), *p;
    int r;
    for (p = a; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    for (p = b; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    r = fnmatch(a, b, 0) == 0;
    free(a);
    free(b);
    return r;
}
static int f_eval(Expr *e, const char *path, const char *start, struct stat *st)
{
    switch (e->op) {
    case F_XTYPE: {
        struct stat t;
        if (S_ISLNK(st->st_mode))
            return stat(path, &t) == 0 ? f_type_is(e->s, t.st_mode) : strchr(e->s, 'l') != 0;
        return f_type_is(e->s, st->st_mode);
    }
    case F_MIN: {
        struct timespec t = e->which == 'a' ? st->st_atim : e->which == 'c' ? st->st_ctim : st->st_mtim;
        double mins = ((double)(f_now_ts.tv_sec - t.tv_sec) + (double)(f_now_ts.tv_nsec - t.tv_nsec) / 1e9) / 60.0;
        return e->cmp > 0 ? mins > (double)e->n : e->cmp < 0 ? mins < (double)e->n : mins > (double)(e->n - 1) && mins <= (double)e->n;
    }
    case F_NEWERXY: {
        struct timespec t = e->which == 'a' ? st->st_atim : e->which == 'c' ? st->st_ctim : st->st_mtim;
        return t.tv_sec > e->ts.tv_sec || (t.tv_sec == e->ts.tv_sec && t.tv_nsec > e->ts.tv_nsec);
    }
    case F_USER: return (long)st->st_uid == e->n;
    case F_GROUP: return (long)st->st_gid == e->n;
    case F_NOUSER: return getpwuid(st->st_uid) == 0;
    case F_NOGROUP: return getgrgid(st->st_gid) == 0;
    case F_SAMEFILE: return st->st_dev == e->dev && st->st_ino == e->ino;
    case F_INUM: return e->cmp > 0 ? (long)st->st_ino > e->n : e->cmp < 0 ? (long)st->st_ino < e->n : (long)st->st_ino == e->n;
    case F_LINKS: return e->cmp > 0 ? (long)st->st_nlink > e->n : e->cmp < 0 ? (long)st->st_nlink < e->n : (long)st->st_nlink == e->n;
    case F_ACCESS: return access(path, e->which == 'r' ? R_OK : e->which == 'w' ? W_OK : X_OK) == 0;
    case F_LNAME: {
        char t[4096];
        long n;
        if (!S_ISLNK(st->st_mode) || (n = readlink(path, t, sizeof t - 1)) < 0)
            return 0;
        t[n] = 0;
        return e->which ? f_lower_match(e->s, t) : fnmatch(e->s, t, 0) == 0;
    }
    case F_IPATH: return f_lower_match(e->s, path);
    case F_LS: {
        char mode[12], tm[64], link[4200];
        time_t t = st->st_mtime;
        long n;
        f_mode_text(st->st_mode, mode);
        strftime(tm, sizeof tm, t > f_now - 15778476 && t <= f_now + 3600 ? "%b %e %H:%M" : "%b %e  %Y", localtime(&t));
        link[0] = 0;
        if (S_ISLNK(st->st_mode) && (n = readlink(path, link + 4, sizeof link - 5)) >= 0) {
            memcpy(link, " -> ", 4);
            link[n + 4] = 0;
        }
        if (S_ISCHR(st->st_mode) || S_ISBLK(st->st_mode))
            printf("%9llu %6lld %s %3lu %-8s %-8s %3u, %3u %s %s%s\n", (unsigned long long)st->st_ino, ((long long)st->st_blocks + 1) / 2, mode,
                   (unsigned long)st->st_nlink, f_user(st->st_uid), f_group(st->st_gid), (unsigned)major(st->st_rdev), (unsigned)minor(st->st_rdev), tm, path, link);
        else
            printf("%9llu %6lld %s %3lu %-8s %-8s %8lld %s %s%s\n", (unsigned long long)st->st_ino, ((long long)st->st_blocks + 1) / 2, mode,
                   (unsigned long)st->st_nlink, f_user(st->st_uid), f_group(st->st_gid), (long long)st->st_size, tm, path, link);
        return 1;
    }
    case F_EXECDIR: {
        char **v = xmalloc((size_t)(e->argc + 1) * sizeof *v), *dir = xstrdup(path), *sl = strrchr(dir, '/'), *name;
        int i, status = 1;
        pid_t pid;
        name = xmalloc(strlen(path) + 3);
        sprintf(name, "./%s", sl ? sl + 1 : path);
        if (sl)
            *(sl == dir ? sl + 1 : sl) = 0;
        for (i = 0; i < e->argc; i++) {
            const char *a = e->argv[i], *h = strstr(a, "{}");
            if (h) {
                Buf b;
                memset(&b, 0, sizeof b);
                for (; h; a = h + 2, h = strstr(a, "{}")) {
                    bput(&b, a, (size_t)(h - a));
                    bputs(&b, name);
                }
                bputs(&b, a);
                v[i] = bstr(&b);
            } else
                v[i] = e->argv[i];
        }
        v[e->argc] = 0;
        fflush(stdout);
        if ((pid = fork()) == 0) {
            if (sl && chdir(dir) < 0)
                _exit(126);
            box_exec(v, environ);
            _exit(127);
        }
        if (pid > 0)
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        free(v);
        free(dir);
        free(name);
        return pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    case F_TRUE: return 1;
    case F_FALSE: return 0;
    case F_AND: return f_eval(e->a, path, start, st) && !quit && f_eval(e->b, path, start, st);
    case F_OR: return f_eval(e->a, path, start, st) || (!quit && f_eval(e->b, path, start, st));
    case F_NOT: return !f_eval(e->a, path, start, st);
    case F_NAME: return fnmatch(e->s, f_base(path), 0) == 0;
    case F_INAME: {
        char *a = xstrdup(e->s), *b = xstrdup(f_base(path)), *p;
        int r;
        for (p = a; *p; p++)
            *p = (char)tolower((unsigned char)*p);
        for (p = b; *p; p++)
            *p = (char)tolower((unsigned char)*p);
        r = fnmatch(a, b, 0) == 0;
        free(a);
        free(b);
        return r;
    }
    case F_PATH: return fnmatch(e->s, path, 0) == 0;
    case F_REGEX: return regexec(&e->re, path, 0, 0, 0) == 0;
    case F_TYPE: return f_type_is(e->s, st->st_mode);
    case F_NEWER: return (long)st->st_mtime > e->n;
    case F_SIZE: {
        long unit = strchr(e->s, 'c') ? 1 : strchr(e->s, 'w') ? 2 : strchr(e->s, 'k') ? 1024 : strchr(e->s, 'M') ? 1024 * 1024 : strchr(e->s, 'G') ? 1024L * 1024 * 1024 : 512;
        long sz = ((long)st->st_size + unit - 1) / unit;
        return e->cmp > 0 ? sz > e->n : e->cmp < 0 ? sz < e->n : sz == e->n;
    }
    case F_MTIME: {
        long days = ((long)f_now - (long)(e->which == 'a' ? st->st_atime : e->which == 'c' ? st->st_ctime : st->st_mtime)) / 86400;
        return e->cmp > 0 ? days > e->n : e->cmp < 0 ? days < e->n : days == e->n;
    }
    case F_PERM:
        if (*e->s == '-')
            return ((long)st->st_mode & e->n) == e->n;
        if (*e->s == '/' || *e->s == '+')
            return ((long)st->st_mode & e->n) != 0 || !e->n;
        return ((long)st->st_mode & 07777) == e->n;
    case F_EMPTY:
        if (S_ISREG(st->st_mode))
            return st->st_size == 0;
        if (S_ISDIR(st->st_mode)) {
            DIR *d = opendir(path);
            struct dirent *de;
            int empty = 1;
            while (d && (de = readdir(d)) != 0)
                if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
                    empty = 0;
            if (d)
                closedir(d);
            return empty;
        }
        return 0;
    case F_PRUNE:
        pruned = 1;
        return 1;
    case F_QUIT:
        quit = 1;
        return 1;
    case F_PRINT:
        puts(path);
        if (ferror(stdout))
            exit(1);
        return 1;
    case F_PRINT0:
        fputs(path, stdout);
        putchar(0);
        return 1;
    case F_PRINTF:
        f_printf(e->s, path, start, st, f_depth);
        return 1;
    case F_DELETE:
        if (!strcmp(path, "."))
            return 1;
        if ((S_ISDIR(st->st_mode) ? rmdir(path) : unlink(path)) < 0) {
            fflush(stdout);
            fprintf(stderr, "find: cannot delete '%s': %s\n", path, strerror(errno));
            fstatus = 1;
            return 0;
        }
        return 1;
    case F_EXEC: {
        char **v;
        int i, r;
        if (e->plus) {
            e->batch = xrealloc(e->batch, (size_t)(e->nbatch + 1) * sizeof *e->batch);
            e->batch[e->nbatch++] = xstrdup(path);
            if (e->nbatch >= 2000)
                run_batch(e);
            return 1;
        }
        v = xmalloc((size_t)(e->argc + 1) * sizeof *v);
        for (i = 0; i < e->argc; i++) {
            const char *s = e->argv[i], *h = strstr(s, "{}");
            if (h) {
                Buf b;
                memset(&b, 0, sizeof b);
                for (; h; s = h + 2, h = strstr(s, "{}")) {
                    bput(&b, s, (size_t)(h - s));
                    bputs(&b, path);
                }
                bputs(&b, s);
                v[i] = bstr(&b);
            } else
                v[i] = e->argv[i];
        }
        v[e->argc] = 0;
        r = box_spawn(v);
        free(v);
        return r == 0;
    }
    }
    return 0;
}

static int cmpn(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static dev_t f_topdev;
static void f_walk(Expr *e, const char *path, const char *start, int depth)
{
    struct stat st;
    int isdir;
    if (quit)
        return;
    if ((follow || (follow_args && depth == 0) ? stat(path, &st) : lstat(path, &st)) < 0 && lstat(path, &st) < 0) {
        fflush(stdout);
        fprintf(stderr, "find: '%s': %s\n", path, strerror(errno));
        fstatus = 1;
        return;
    }
    isdir = S_ISDIR(st.st_mode);
    if (depth == 0)
        f_topdev = st.st_dev;
    pruned = 0;
    f_depth = depth;
    if (!depthfirst && depth >= mindepth)
        f_eval(e, path, start, &st);
    if (isdir && !pruned && depth < maxdepth && !quit && !(xdev && st.st_dev != f_topdev)) {
        DIR *d = opendir(path);
        struct dirent *de;
        char **names = 0;
        int n = 0, i;
        size_t plen = strlen(path);
        if (!d) {
            fflush(stdout);
            fprintf(stderr, "find: '%s': %s\n", path, strerror(errno));
            fstatus = 1;
        } else {
            while ((de = readdir(d)) != 0) {
                char *p;
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                p = xmalloc(plen + strlen(de->d_name) + 2);
                strcpy(p, path);
                if (plen && path[plen - 1] != '/')
                    strcat(p, "/");
                strcat(p, de->d_name);
                names = xrealloc(names, (size_t)(n + 1) * sizeof *names);
                names[n++] = p;
            }
            closedir(d);
            qsort(names, (size_t)n, sizeof *names, cmpn);
            for (i = 0; i < n; i++) {
                f_walk(e, names[i], start, depth + 1);
                free(names[i]);
            }
            free(names);
        }
    }
    f_depth = depth;
    if (depthfirst && depth >= mindepth)
        f_eval(e, path, start, &st);
}

int find_main(int argc, char **argv)
{
    int i, first, j;
    Expr *e;
    static char *dot[] = { (char *)".", 0 };
    maxdepth = 1000000;
    mindepth = depthfirst = follow = hasaction = quit = fstatus = nexecs = xdev = 0;
    clock_gettime(CLOCK_REALTIME, &f_now_ts);
    f_now = f_now_ts.tv_sec;
    depth_asked = has_prune = has_delete = follow_args = 0;
    for (i = 1; i < argc && (!strcmp(argv[i], "-L") || !strcmp(argv[i], "-H") || !strcmp(argv[i], "-P")); i++) {
        follow = argv[i][1] == 'L';
        follow_args = argv[i][1] == 'H';
    }
    first = i;
    while (i < argc && argv[i][0] != '-' && strcmp(argv[i], "!") && strcmp(argv[i], "("))
        i++;
    fv = argv;
    fi_ = i;
    fn_ = argc;
    e = fi_ < fn_ ? f_or() : f_new(F_TRUE, 0, 0);
    if (fi_ < fn_)
        die(!strcmp(fv[fi_], ")") ? "invalid expression; you have too many ')'" : "paths must precede expression: '%s'", fv[fi_]);
    if (has_delete && has_prune && !depth_asked)
        die("The -delete action automatically turns on -depth, but -prune does nothing when -depth is in effect.  If you want to carry on anyway, "
            "just explicitly use the -depth option.");
    if (!hasaction)
        e = f_new(F_AND, e, f_new(F_PRINT, 0, 0));
    if (first == i)
        f_walk(e, dot[0], dot[0], 0);
    for (j = first; j < i; j++)
        f_walk(e, argv[j], argv[j], 0);
    for (j = 0; j < nexecs; j++)
        run_batch(execs[j]);
    return fstatus;
}
