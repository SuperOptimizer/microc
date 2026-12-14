/* ls [OPTIONS] [FILE...], as GNU ls lists:
     -l -n -g -o -G     the long form (numeric owners; without owner; without group)        -h --si   sizes for people
     -a -A -d -R -L -H  all, all but . and .., directories themselves, what is under them, links followed
     -1 -C -x -m -w N   one a line (the default when not at a terminal), columns down (the default at one), across, commas
     -t -S -X -v -U -r  by time, size, extension, numbers in names, not at all; reversed     -c -u   the other two times
     -F -p -i -s -Q -N -q -b    marks for the kinds, inodes, blocks, names in quotes or as they are
     --color[=always|auto|never]  (LS_COLORS, or GNU's colours for the kinds)   --group-directories-first
     --time-style=long-iso|full-iso|iso|+FORMAT  --full-time
   At a terminal a name with a space or the like is shown in quotes, as GNU ls does. */
#include "box.h"
#include <grp.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>

typedef struct LsEnt {
    char *name, *path, *link;
    struct stat st, lst; /* st: what is shown (the link's target with -L); lst: the entry itself */
    int ok, link_ok;     /* link_ok: the link leads somewhere */
    mode_t link_mode;
} LsEnt;

static int o_long, o_numeric, o_noowner, o_nogroup, o_human, o_si, o_all, o_dir, o_rec, o_deref, o_deref_args, o_format /* 1 C x m */,
    o_sort /* n t S X v U */, o_rev, o_time /* m c u */, o_classify, o_slash, o_inode, o_blocks, o_quote /* 0 literal, 1 shell, 2 C */,
    o_color, o_dirsfirst, o_width = 80, o_tty, o_kib, o_hide_ctl, o_escape;
static const char *o_timestyle;
static int ls_status, ls_any_output, ls_color_used;
static LsEnt *ls_also; /* the directories among the operands: their numbers count for the widths of the files beside them */
static size_t ls_nalso;
static time_t ls_now;
static const char *lsc_di = "01;34", *lsc_ln = "01;36", *lsc_ex = "01;32", *lsc_pi = "33", *lsc_so = "01;35", *lsc_bd = "01;33",
                  *lsc_cd = "01;33", *lsc_or, *lsc_su = "37;41", *lsc_sg = "30;43", *lsc_tw = "30;42", *lsc_ow = "34;42", *lsc_st = "37;44",
                  *lsc_fi, *lsc_mi;
static char **lsc_ext, **lsc_extcol;
static int lsc_next;

static void ls_fail(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "ls: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

static void colors_init(void)
{
    const char *e = getenv("LS_COLORS");
    char *t, *p, *nx;
    if (!e || !*e)
        return;
    t = xstrdup(e);
    for (p = t; p && *p; p = nx) {
        char *eq;
        if ((nx = strchr(p, ':')) != 0)
            *nx++ = 0;
        if (!(eq = strchr(p, '=')))
            continue;
        *eq++ = 0;
        if (p[0] == '*') {
            lsc_ext = xrealloc(lsc_ext, (size_t)(lsc_next + 1) * sizeof *lsc_ext);
            lsc_extcol = xrealloc(lsc_extcol, (size_t)(lsc_next + 1) * sizeof *lsc_extcol);
            lsc_ext[lsc_next] = p + 1;
            lsc_extcol[lsc_next++] = eq;
        } else if (!strcmp(p, "di")) lsc_di = eq;
        else if (!strcmp(p, "ln")) lsc_ln = eq;
        else if (!strcmp(p, "ex")) lsc_ex = eq;
        else if (!strcmp(p, "pi")) lsc_pi = eq;
        else if (!strcmp(p, "so")) lsc_so = eq;
        else if (!strcmp(p, "bd")) lsc_bd = eq;
        else if (!strcmp(p, "cd")) lsc_cd = eq;
        else if (!strcmp(p, "or")) lsc_or = eq;
        else if (!strcmp(p, "mi")) lsc_mi = eq;
        else if (!strcmp(p, "su")) lsc_su = eq;
        else if (!strcmp(p, "sg")) lsc_sg = eq;
        else if (!strcmp(p, "tw")) lsc_tw = eq;
        else if (!strcmp(p, "ow")) lsc_ow = eq;
        else if (!strcmp(p, "st")) lsc_st = eq;
        else if (!strcmp(p, "fi")) lsc_fi = eq;
    }
}
static const char *color_of(const char *name, mode_t m, int ok, int orphan)
{
    int i;
    size_t n, k;
    const char *c = 0;
    if (!ok)
        return lsc_mi;
    if (orphan)
        return lsc_or ? lsc_or : lsc_ln;
    if (S_ISDIR(m))
        c = (m & S_ISVTX) && (m & S_IWOTH) ? lsc_tw : m & S_IWOTH ? lsc_ow : m & S_ISVTX ? lsc_st : lsc_di;
    else if (S_ISLNK(m))
        c = lsc_ln;
    else if (S_ISFIFO(m))
        c = lsc_pi;
    else if (S_ISSOCK(m))
        c = lsc_so;
    else if (S_ISBLK(m))
        c = lsc_bd;
    else if (S_ISCHR(m))
        c = lsc_cd;
    else if (m & S_ISUID)
        c = lsc_su;
    else if (m & S_ISGID)
        c = lsc_sg;
    else if (m & 0111)
        c = lsc_ex;
    else {
        n = strlen(name);
        for (i = 0; i < lsc_next; i++)
            if ((k = strlen(lsc_ext[i])) <= n && !strcmp(name + n - k, lsc_ext[i]))
                return lsc_extcol[i];
        c = lsc_fi;
    }
    return c && *c ? c : 0;
}

/* the name as it is shown: into b; its width on the screen is returned */
static int show_name(Buf *b, const char *s, int pad_unquoted)
{
    const unsigned char *p;
    int need = 0, w = 0, has_single = 0;
    size_t start = b->n;
    if (o_quote == 2) {
        bputc(b, '"');
        for (p = (const unsigned char *)s; *p; p++) {
            if (*p == '"' || *p == '\\')
                bputc(b, '\\');
            bputc(b, *p);
        }
        bputc(b, '"');
    } else if (o_quote == 1 || o_quote == 3) {
        for (p = (const unsigned char *)s; *p; p++) {
            if (strchr(" !\"#$&'()*;<=>?[\\]^`{|}~\t\n", *p) || *p < 32 || *p == 127)
                need = 1;
            if (*p == '\'')
                has_single = 1;
        }
        if (!*s)
            need = 1;
        if (need) {
            int ctl = 0;
            for (p = (const unsigned char *)s; *p; p++)
                if (*p < 32 || *p == 127)
                    ctl = 1;
            if (ctl && o_quote == 1) { /* 'a'$'\n''b' */
                int open = 0;
                for (p = (const unsigned char *)s; *p; p++) {
                    if (*p < 32 || *p == 127) {
                        char esc[16];
                        if (open)
                            bputc(b, '\''), open = 0;
                        snprintf(esc, sizeof esc, *p == '\n' ? "$'\\n'" : *p == '\t' ? "$'\\t'" : *p == '\r' ? "$'\\r'" : "$'\\%03o'", *p);
                        bputs(b, esc);
                    } else {
                        if (!open)
                            bputc(b, '\''), open = 1;
                        if (*p == '\'')
                            bputs(b, "'\\'");
                        bputc(b, *p);
                    }
                }
                if (open)
                    bputc(b, '\'');
            } else if (has_single && !strchr(s, '"') && !strchr(s, '$') && !strchr(s, '`') && !strchr(s, '\\')) {
                bputc(b, '"');
                bputs(b, s);
                bputc(b, '"');
            } else {
                bputc(b, '\'');
                for (p = (const unsigned char *)s; *p; p++) {
                    if (*p == '\'')
                        bputs(b, "'\\'");
                    bputc(b, *p);
                }
                bputc(b, '\'');
            }
        } else {
            if (pad_unquoted)
                bputc(b, ' ');
            bputs(b, s);
        }
    } else
        for (p = (const unsigned char *)s; *p; p++) {
            if (o_escape && (*p == ' ' || *p == '\\')) {
                bputc(b, '\\');
                bputc(b, *p);
            } else if ((*p < 32 || *p == 127) && o_escape) {
                char esc[8];
                snprintf(esc, sizeof esc, *p == '\n' ? "\\n" : *p == '\t' ? "\\t" : "\\%03o", *p);
                bputs(b, esc);
            } else
                bputc(b, (*p < 32 || *p == 127) && o_hide_ctl ? '?' : *p);
        }
    for (p = (const unsigned char *)b->s + start; p < (const unsigned char *)b->s + b->n; p++)
        if ((*p & 0xc0) != 0x80)
            w++;
    return w;
}
static int needs_quote(const char *s)
{
    const unsigned char *p;
    if (o_quote != 1 && o_quote != 3)
        return 0;
    if (!*s)
        return 1;
    for (p = (const unsigned char *)s; *p; p++)
        if (strchr(" !\"#$&'()*;<=>?[\\]^`{|}~\t\n", *p) || *p < 32 || *p == 127)
            return 1;
    return 0;
}
static char mark_of(const LsEnt *e)
{
    mode_t m = e->lst.st_mode;
    if (!e->ok)
        return 0;
    if (o_deref)
        m = e->st.st_mode;
    if (S_ISDIR(m))
        return '/';
    if (!o_classify)
        return 0;
    if (S_ISLNK(m))
        return '@';
    if (S_ISFIFO(m))
        return '|';
    if (S_ISSOCK(m))
        return '=';
    if (S_ISREG(m) && (m & 0111))
        return '*';
    return 0;
}
/* the name with its colour and its mark, for a column or the end of a long line; the width */
static int put_entry_name(Buf *b, const LsEnt *e, int pad_unquoted)
{
    const char *c = o_color ? color_of(e->name, e->lst.st_mode, e->ok, S_ISLNK(e->lst.st_mode) && !e->link_ok && e->ok) : 0;
    if (c && !strcmp(c, "target")) /* ln=target: a link in the colour of what it leads to */
        c = e->link_ok ? color_of(e->name, e->link_mode, 1, 0) : lsc_or && strcmp(lsc_or, "target") ? lsc_or : 0;
    int w;
    char m;
    if (c) {
        if (!ls_color_used) {
            bputs(b, "\033[0m");
            ls_color_used = 1;
        }
        bputs(b, "\033[");
        bputs(b, c);
        bputc(b, 'm');
    }
    w = show_name(b, e->name, pad_unquoted);
    if (c)
        bputs(b, "\033[0m");
    if ((o_classify || o_slash) && (m = mark_of(e)) != 0 && !(o_long && S_ISLNK(e->lst.st_mode) && !o_deref)) {
        bputc(b, m);
        w++;
    }
    return w;
}

static void human(char *out, size_t n, unsigned long long v)
{
    static const char units[] = "KMGTPE";
    double d = (double)v, base = o_si ? 1000 : 1024;
    int u = -1;
    if (d < base) {
        snprintf(out, n, "%llu", v);
        return;
    }
    while (d >= base && u < 5) {
        d /= base;
        u++;
    }
    /* (rounded up, one decimal below ten: GNU's way) */
    if (d < 10) {
        double r = (double)(long long)(d * 10);
        if (r < d * 10)
            r += 1;
        if (r >= 100)
            snprintf(out, n, "%d%c", 10, o_si && u == 0 ? 'k' : units[u]);
        else
            snprintf(out, n, "%d.%d%c", (int)r / 10, (int)r % 10, o_si && u == 0 ? 'k' : units[u]);
    } else {
        double r = (double)(long long)d;
        if (r < d)
            r += 1;
        if (r >= base && u < 5)
            snprintf(out, n, "1.0%c", units[u + 1]);
        else
            snprintf(out, n, "%d%c", (int)r, o_si && u == 0 ? 'k' : units[u]);
    }
}
static void mode_text(mode_t m, char *s)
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
static const char *owner_of(uid_t u)
{
    static char b[40];
    static uid_t last = (uid_t)-1;
    struct passwd *p;
    if (u == last)
        return b;
    last = u;
    if (!o_numeric && (p = getpwuid(u)) != 0)
        snprintf(b, sizeof b, "%s", p->pw_name);
    else
        snprintf(b, sizeof b, "%u", (unsigned)u);
    return b;
}
static const char *group_of(gid_t g)
{
    static char b[40];
    static gid_t last = (gid_t)-1;
    struct group *p;
    if (g == last)
        return b;
    last = g;
    if (!o_numeric && (p = getgrgid(g)) != 0)
        snprintf(b, sizeof b, "%s", p->gr_name);
    else
        snprintf(b, sizeof b, "%u", (unsigned)g);
    return b;
}
static struct timespec time_of(const struct stat *s)
{
    return o_time == 'c' ? s->st_ctim : o_time == 'u' ? s->st_atim : s->st_mtim;
}
static void time_text(const struct stat *s, char *out, size_t n)
{
    struct timespec ts = time_of(s);
    time_t t = ts.tv_sec;
    struct tm *tm = localtime(&t);
    const char *style = o_timestyle ? o_timestyle : "locale";
    if (!strcmp(style, "full-iso")) {
        char a[64], z[16];
        strftime(a, sizeof a, "%Y-%m-%d %H:%M:%S", tm);
        strftime(z, sizeof z, "%z", tm);
        snprintf(out, n, "%s.%09ld %s", a, (long)ts.tv_nsec, z);
    } else if (!strcmp(style, "long-iso"))
        strftime(out, n, "%Y-%m-%d %H:%M", tm);
    else if (!strcmp(style, "iso"))
        strftime(out, n, t > ls_now - 15778476 && t <= ls_now ? "%m-%d %H:%M" : "%Y-%m-%d ", tm);
    else if (style[0] == '+')
        strftime(out, n, style + 1, tm);
    else
        strftime(out, n, t > ls_now - 15778476 && t <= ls_now ? "%b %e %H:%M" : "%b %e  %Y", tm);
}
static unsigned long long blocks_of(const struct stat *s)
{
    return ((unsigned long long)s->st_blocks + 1) / 2; /* in units of 1024 bytes */
}

/* numbers in names by their value (-v) */
static int vercmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            const char *x = a, *y = b;
            size_t nx, ny;
            while (*x == '0')
                x++;
            while (*y == '0')
                y++;
            for (nx = 0; isdigit((unsigned char)x[nx]); nx++) {}
            for (ny = 0; isdigit((unsigned char)y[ny]); ny++) {}
            if (nx != ny)
                return nx < ny ? -1 : 1;
            if (strncmp(x, y, nx))
                return strncmp(x, y, nx);
            a = x + nx, b = y + ny;
        } else {
            if (*a != *b)
                return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
            a++, b++;
        }
    }
    return *a ? 1 : *b ? -1 : 0;
}
static int ent_cmp(const void *pa, const void *pb)
{
    const LsEnt *a = pa, *b = pb;
    int r = 0;
    if (o_dirsfirst) {
        int da = a->ok && (S_ISDIR(a->st.st_mode) || (a->link_ok && S_ISDIR(a->link_mode))), db = b->ok && (S_ISDIR(b->st.st_mode) || (b->link_ok && S_ISDIR(b->link_mode)));
        if (da != db)
            return db - da;
    }
    if (o_sort == 't') {
        struct timespec x = time_of(&a->st), y = time_of(&b->st);
        r = x.tv_sec != y.tv_sec ? (x.tv_sec < y.tv_sec ? 1 : -1) : x.tv_nsec != y.tv_nsec ? (x.tv_nsec < y.tv_nsec ? 1 : -1) : 0;
    } else if (o_sort == 'S')
        r = a->st.st_size != b->st.st_size ? (a->st.st_size < b->st.st_size ? 1 : -1) : 0;
    else if (o_sort == 'X') {
        const char *x = strrchr(a->name, '.'), *y = strrchr(b->name, '.');
        r = strcmp(x ? x : "", y ? y : "");
    } else if (o_sort == 'v')
        r = vercmp(a->name, b->name);
    if (!r)
        r = strcmp(a->name, b->name);
    return o_rev ? -r : r;
}

static void ent_load(LsEnt *e, const char *path, const char *name, int is_arg)
{
    memset(e, 0, sizeof *e);
    e->name = xstrdup(name);
    e->path = xstrdup(path);
    if (lstat(path, &e->lst) < 0) {
        fflush(stdout);
        fprintf(stderr, "ls: cannot access '%s': %s\n", path, strerror(errno));
        ls_status = is_arg ? 2 : (ls_status ? ls_status : 1);
        return;
    }
    e->ok = 1;
    e->st = e->lst;
    if (S_ISLNK(e->lst.st_mode) && (o_long || o_color || o_deref || o_dirsfirst || is_arg)) { /* (not otherwise: reading a link marks it as read) */
        char t[4096];
        struct stat ts;
        long n = o_long ? readlink(path, t, sizeof t - 1) : -1;
        if (n >= 0) {
            t[n] = 0;
            e->link = xstrdup(t);
        }
        if (stat(path, &ts) < 0 && ((o_deref && (is_arg || o_long || o_blocks || o_inode || o_sort == 't' || o_sort == 'S' || o_color || o_classify)) || (is_arg && o_deref_args))) {
            fflush(stdout);
            fprintf(stderr, "ls: cannot access '%s': %s\n", path, strerror(errno));
            ls_status = is_arg ? 2 : (ls_status ? ls_status : 1);
            e->ok = 0;
            return;
        } else if (stat(path, &ts) == 0) {
            e->link_ok = 1;
            e->link_mode = ts.st_mode;
            if (o_deref || (is_arg && (o_deref_args || (!o_long && !o_dir && !o_classify && S_ISDIR(ts.st_mode)))))
                e->st = ts, e->lst = ts;
        }
    }
}
static void ent_free(LsEnt *v, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        free(v[i].name);
        free(v[i].path);
        free(v[i].link);
    }
    free(v);
}

static int digits(unsigned long long v)
{
    int n = 1;
    for (; v >= 10; v /= 10)
        n++;
    return n;
}
static void indent(Buf *b, int from, int to)
{
    while (from < to) {
        if (!o_color && to / 8 > (from + 1) / 8) {
            bputc(b, '\t');
            from += 8 - from % 8;
        } else {
            bputc(b, ' ');
            from++;
        }
    }
}

/* a set of entries: one directory's, or the operands that are not directories */
static void list(LsEnt *v, size_t n, int total)
{
    size_t i;
    Buf out;
    int any_quoted = 0, wino = 0, wblk = 0;
    char num[64];
    memset(&out, 0, sizeof out);
    if (o_sort != 'U')
        qsort(v, n, sizeof *v, ent_cmp);
    for (i = 0; i < n; i++) {
        if (needs_quote(v[i].name))
            any_quoted = 1;
        if (v[i].ok && digits((unsigned long long)v[i].st.st_ino) > wino)
            wino = digits((unsigned long long)v[i].st.st_ino);
        if (v[i].ok) {
            if (o_human)
                human(num, sizeof num, blocks_of(&v[i].st) * 1024);
            else
                snprintf(num, sizeof num, "%llu", blocks_of(&v[i].st));
            if ((int)strlen(num) > wblk)
                wblk = (int)strlen(num);
        }
    }
    for (i = 0; !total && o_long && i < ls_nalso; i++) {
        if (digits((unsigned long long)ls_also[i].st.st_ino) > wino)
            wino = digits((unsigned long long)ls_also[i].st.st_ino);
        if (o_human)
            human(num, sizeof num, blocks_of(&ls_also[i].st) * 1024);
        else
            snprintf(num, sizeof num, "%llu", blocks_of(&ls_also[i].st));
        if ((int)strlen(num) > wblk)
            wblk = (int)strlen(num);
    }
    if (total && (o_long || o_blocks)) {
        unsigned long long sum = 0;
        for (i = 0; i < n; i++)
            if (v[i].ok)
                sum += blocks_of(&v[i].st);
        if (o_human)
            human(num, sizeof num, sum * 1024);
        else
            snprintf(num, sizeof num, "%llu", sum);
        bputs(&out, "total ");
        bputs(&out, num);
        bputc(&out, '\n');
    }
    if (o_long) {
        int wl = 0, wo = 0, wg = 0, ws = 0, wmaj = 0, wmin = 0;
        char sz[64];
        for (i = 0; i < n + (total ? 0 : ls_nalso); i++) {
            const struct stat *s = i < n ? &v[i].st : &ls_also[i - n].st;
            int k;
            if (i < n && !v[i].ok)
                continue;
            if ((k = digits((unsigned long long)s->st_nlink)) > wl)
                wl = k;
            if ((k = (int)strlen(owner_of(s->st_uid))) > wo)
                wo = k;
            if ((k = (int)strlen(group_of(s->st_gid))) > wg)
                wg = k;
            if (S_ISCHR(s->st_mode) || S_ISBLK(s->st_mode)) {
                if ((k = digits((unsigned long long)major(s->st_rdev))) > wmaj)
                    wmaj = k;
                if ((k = digits((unsigned long long)minor(s->st_rdev))) > wmin)
                    wmin = k;
            } else {
                if (o_human)
                    human(sz, sizeof sz, (unsigned long long)s->st_size);
                else
                    snprintf(sz, sizeof sz, "%llu", (unsigned long long)s->st_size);
                if ((k = (int)strlen(sz)) > ws)
                    ws = k;
            }
        }
        if (wmaj && wmaj + wmin + 2 > ws)
            ws = wmaj + wmin + 2;
        for (i = 0; i < n; i++) {
            const struct stat *s = &v[i].st;
            char mode[12], tm[96], line[512];
            if (!v[i].ok) {
                if (o_inode)
                    snprintf(line, sizeof line, "%*s ", wino, "?"), bputs(&out, line);
                if (o_blocks)
                    snprintf(line, sizeof line, "%*s ", wblk, "?"), bputs(&out, line);
                snprintf(line, sizeof line, "%-10s %*s", S_ISLNK(v[i].lst.st_mode) ? "l?????????" : "-?????????", wl, "?");
                bputs(&out, line);
                if (!o_noowner)
                    snprintf(line, sizeof line, " %-*s", wo, "?"), bputs(&out, line);
                if (!o_nogroup)
                    snprintf(line, sizeof line, " %-*s", wg, "?"), bputs(&out, line);
                snprintf(line, sizeof line, " %*s            ? ", ws, "?");
                bputs(&out, line);
                put_entry_name(&out, &v[i], any_quoted);
                bputc(&out, '\n');
                continue;
            }
            if (o_inode) {
                snprintf(line, sizeof line, "%*llu ", wino, (unsigned long long)s->st_ino);
                bputs(&out, line);
            }
            if (o_blocks) {
                if (o_human)
                    human(num, sizeof num, blocks_of(s) * 1024);
                else
                    snprintf(num, sizeof num, "%llu", blocks_of(s));
                snprintf(line, sizeof line, "%*s ", wblk, num);
                bputs(&out, line);
            }
            mode_text(s->st_mode, mode);
            snprintf(line, sizeof line, "%s %*llu", mode, wl, (unsigned long long)s->st_nlink);
            bputs(&out, line);
            if (!o_noowner) {
                snprintf(line, sizeof line, " %-*s", wo, owner_of(s->st_uid));
                bputs(&out, line);
            }
            if (!o_nogroup) {
                snprintf(line, sizeof line, " %-*s", wg, group_of(s->st_gid));
                bputs(&out, line);
            }
            if (S_ISCHR(s->st_mode) || S_ISBLK(s->st_mode))
                snprintf(line, sizeof line, " %*s%*u, %*u", ws - wmaj - wmin - 2, "", wmaj, (unsigned)major(s->st_rdev), wmin, (unsigned)minor(s->st_rdev));
            else {
                if (o_human)
                    human(sz, sizeof sz, (unsigned long long)s->st_size);
                else
                    snprintf(sz, sizeof sz, "%llu", (unsigned long long)s->st_size);
                snprintf(line, sizeof line, " %*s", ws, sz);
            }
            bputs(&out, line);
            time_text(s, tm, sizeof tm);
            bputc(&out, ' ');
            bputs(&out, tm);
            bputc(&out, ' ');
            put_entry_name(&out, &v[i], any_quoted);
            if (S_ISLNK(v[i].lst.st_mode) && v[i].link) {
                LsEnt t;
                bputs(&out, " -> ");
                memset(&t, 0, sizeof t);
                t.name = v[i].link;
                t.ok = v[i].link_ok;
                /* (GNU ls looks at the kind of the target only for -F or when LS_COLORS speaks of links that lead nowhere) */
                t.lst.st_mode = t.st.st_mode = o_classify || lsc_or || lsc_mi || !strcmp(lsc_ln, "target") ? v[i].link_mode : S_IFREG;
                t.link_ok = 1;
                if (o_color && !v[i].link_ok) {
                    /* (where it leads is not there: shown plainly, or as LS_COLORS says of missing files) */
                    t.ok = lsc_mi != 0 ? 0 : 1;
                    t.lst.st_mode = S_IFREG;
                    if (lsc_or && !lsc_mi) {
                        bputs(&out, "\033[");
                        bputs(&out, lsc_or);
                        bputc(&out, 'm');
                        show_name(&out, v[i].link, 0);
                        bputs(&out, "\033[0m");
                        bputc(&out, '\n');
                        continue;
                    }
                }
                {
                    int saved = o_classify;
                    put_entry_name(&out, &t, 0);
                    o_classify = saved;
                }
            }
            bputc(&out, '\n');
        }
    } else if (o_format == '1' || o_format == 'm') {
        int col = 0;
        for (i = 0; i < n; i++) {
            Buf one;
            int w;
            memset(&one, 0, sizeof one);
            if (o_inode) {
                snprintf(num, sizeof num, o_format == 'm' ? "%llu " : "%*llu ", o_format == 'm' ? (unsigned long long)v[i].st.st_ino : (unsigned long long)wino,
                         (unsigned long long)v[i].st.st_ino);
                if (o_format != 'm')
                    snprintf(num, sizeof num, "%*llu ", wino, (unsigned long long)v[i].st.st_ino);
                bputs(&one, num);
            }
            if (o_blocks) {
                char bl[64];
                if (o_human)
                    human(bl, sizeof bl, blocks_of(&v[i].st) * 1024);
                else
                    snprintf(bl, sizeof bl, "%llu", blocks_of(&v[i].st));
                snprintf(num, sizeof num, "%*s ", o_format == 'm' ? 0 : wblk, bl);
                bputs(&one, num);
            }
            w = (int)one.n + put_entry_name(&one, &v[i], o_format == '1' && any_quoted && o_tty);
            if (o_format == 'm') {
                if (i) {
                    if (col + 2 + w + (i + 1 < n ? 1 : 0) > o_width && o_width > 0) {
                        bputs(&out, ",\n");
                        col = 0;
                    } else {
                        bputs(&out, ", ");
                        col += 2;
                    }
                }
                col += w;
                bput(&out, one.s, one.n);
            } else {
                bput(&out, one.s, one.n);
                bputc(&out, '\n');
            }
            free(one.s);
        }
        if (o_format == 'm' && n)
            bputc(&out, '\n');
    } else {
        /* columns: as many as fit the width, each as wide as its widest name and two more */
        Buf *cells = xmalloc((n + 1) * sizeof *cells);
        int *w = xmalloc((n + 1) * sizeof *w), *colw = xmalloc((n + 1) * sizeof *colw), ncol, nrow = 1, r, c;
        for (i = 0; i < n; i++) {
            memset(&cells[i], 0, sizeof cells[i]);
            w[i] = 0;
            if (o_inode) {
                snprintf(num, sizeof num, "%*llu ", wino, (unsigned long long)v[i].st.st_ino);
                bputs(&cells[i], num);
                w[i] += (int)strlen(num);
            }
            if (o_blocks) {
                char bl[64];
                if (o_human)
                    human(bl, sizeof bl, blocks_of(&v[i].st) * 1024);
                else
                    snprintf(bl, sizeof bl, "%llu", blocks_of(&v[i].st));
                snprintf(num, sizeof num, "%*s ", wblk, bl);
                bputs(&cells[i], num);
                w[i] += (int)strlen(num);
            }
            w[i] += put_entry_name(&cells[i], &v[i], any_quoted);
        }
        for (ncol = (int)n < o_width / 3 + 1 ? (int)n : o_width / 3 + 1; ncol > 1; ncol--) {
            int sum = 0;
            nrow = (int)((n + (size_t)ncol - 1) / (size_t)ncol);
            for (c = 0; c < ncol; c++) {
                colw[c] = 0;
                for (r = 0; r < nrow; r++) {
                    size_t at = o_format == 'x' ? (size_t)r * (size_t)ncol + (size_t)c : (size_t)c * (size_t)nrow + (size_t)r;
                    if (at < n && w[at] + (c + 1 < ncol ? 2 : 0) > colw[c])
                        colw[c] = w[at] + (c + 1 < ncol ? 2 : 0);
                }
                sum += colw[c];
            }
            /* (a count of columns that leaves the last ones empty is not one GNU ls picks) */
            if (sum < o_width && (o_format == 'x' || (size_t)(ncol - 1) * (size_t)nrow < n))
                break;
        }
        if (ncol <= 1) {
            ncol = 1, nrow = (int)n;
            colw[0] = 0;
        }
        for (r = 0; r < nrow; r++) {
            int pos = 0, target = 0;
            for (c = 0; c < ncol; c++) {
                size_t at = o_format == 'x' ? (size_t)r * (size_t)ncol + (size_t)c : (size_t)c * (size_t)nrow + (size_t)r;
                if (at >= n)
                    break;
                indent(&out, pos, target);
                pos = target;
                bput(&out, cells[at].s, cells[at].n);
                pos += w[at];
                target += colw[c];
            }
            bputc(&out, '\n');
        }
        for (i = 0; i < n; i++)
            free(cells[i].s);
        free(cells);
        free(w);
        free(colw);
    }
    fwrite(out.s, 1, out.n, stdout);
    free(out.s);
    if (n)
        ls_any_output = 1;
}

static void list_dir(const char *path, int header)
{
    DIR *d = opendir(path);
    struct dirent *de;
    LsEnt *v = 0;
    size_t n = 0, cap = 0, i;
    if (!d) {
        fflush(stdout);
        fprintf(stderr, "ls: cannot open directory '%s': %s\n", path, strerror(errno));
        ls_status = ls_status == 2 ? 2 : (header == 2 ? 2 : 1);
        return;
    }
    if (header) {
        Buf b;
        memset(&b, 0, sizeof b);
        if (ls_any_output)
            bputc(&b, '\n');
        show_name(&b, path, 0);
        bputs(&b, ":\n");
        fwrite(b.s, 1, b.n, stdout);
        free(b.s);
        ls_any_output = 1;
    }
    while ((de = readdir(d)) != 0) {
        char *full;
        size_t pl = strlen(path);
        if (de->d_name[0] == '.' && (!o_all || (o_all == 'A' && (!de->d_name[1] || !strcmp(de->d_name, "..")))))
            continue;
        if (n == cap)
            v = xrealloc(v, (cap = cap ? cap * 2 : 64) * sizeof *v);
        full = xmalloc(pl + strlen(de->d_name) + 2);
        sprintf(full, "%s%s%s", path, pl && path[pl - 1] == '/' ? "" : "/", de->d_name);
        ent_load(&v[n++], full, de->d_name, 0);
        free(full);
    }
    closedir(d);
    list(v, n, 1);
    ls_any_output = 1;
    if (o_rec)
        for (i = 0; i < n; i++)
            if (v[i].ok && S_ISDIR(v[i].lst.st_mode) && strcmp(v[i].name, ".") && strcmp(v[i].name, ".."))
                list_dir(v[i].path, 1);
    ent_free(v, n);
}

int ls_main(int argc, char **argv)
{
    int i, nops = 0, only_ops = 0, color = 0, format_set = 0, quote_set = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    LsEnt *files, *dirs;
    size_t nf = 0, nd = 0, k;
    struct winsize w;
    o_tty = isatty(1);
    if (getenv("COLUMNS") && atoi(getenv("COLUMNS")) > 0)
        o_width = atoi(getenv("COLUMNS"));
    if (o_tty && ioctl(1, TIOCGWINSZ, &w) == 0 && w.ws_col)
        o_width = w.ws_col;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only_ops || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            only_ops = 1;
            continue;
        }
        if (a[1] == '-') {
            const char *eq = strchr(a, '=');
            if (!strncmp(a, "--color", 7) || !strncmp(a, "--colour", 8))
                color = !eq || !strcmp(eq + 1, "always") || !strcmp(eq + 1, "yes") || !strcmp(eq + 1, "force") ? 1 :
                        !strcmp(eq + 1, "never") || !strcmp(eq + 1, "no") || !strcmp(eq + 1, "none") ? 0 : o_tty;
            else if (!strcmp(a, "--all")) o_all = 'a';
            else if (!strcmp(a, "--almost-all")) o_all = 'A';
            else if (!strcmp(a, "--directory")) o_dir = 1;
            else if (!strcmp(a, "--recursive")) o_rec = 1;
            else if (!strcmp(a, "--human-readable")) o_human = 1;
            else if (!strcmp(a, "--si")) o_human = o_si = 1;
            else if (!strcmp(a, "--reverse")) o_rev = 1;
            else if (!strcmp(a, "--classify") || !strncmp(a, "--classify=", 11)) o_classify = 1;
            else if (!strncmp(a, "--indicator-style=", 18)) o_classify = !strcmp(a + 18, "classify"), o_slash = !strcmp(a + 18, "slash");
            else if (!strcmp(a, "--inode")) o_inode = 1;
            else if (!strcmp(a, "--size")) o_blocks = 1;
            else if (!strcmp(a, "--numeric-uid-gid")) o_long = o_numeric = 1;
            else if (!strcmp(a, "--no-group")) o_nogroup = 1;
            else if (!strcmp(a, "--dereference")) o_deref = 1;
            else if (!strcmp(a, "--dereference-command-line")) o_deref_args = 1;
            else if (!strcmp(a, "--literal")) o_quote = 0, quote_set = 1;
            else if (!strcmp(a, "--quote-name")) o_quote = 2, quote_set = 1;
            else if (!strcmp(a, "--escape")) o_quote = 0, quote_set = 1, o_escape = 1;
            else if (!strcmp(a, "--hide-control-chars")) o_hide_ctl = 1;
            else if (!strncmp(a, "--quoting-style=", 16))
                o_quote = !strcmp(a + 16, "literal") || !strcmp(a + 16, "escape") ? 0 : !strcmp(a + 16, "c") ? 2 : !strcmp(a + 16, "shell") ? 3 : 1,
                quote_set = 1, o_escape = !strcmp(a + 16, "escape");
            else if (!strcmp(a, "--group-directories-first")) o_dirsfirst = 1;
            else if (!strcmp(a, "--full-time")) o_long = 1, o_timestyle = "full-iso";
            else if (!strncmp(a, "--time-style=", 13)) o_timestyle = a + 13;
            else if (!strncmp(a, "--time=", 7)) o_time = a[7] == 'c' || a[7] == 's' ? 'c' : a[7] == 'a' || a[7] == 'u' ? 'u' : 'm';
            else if (!strncmp(a, "--sort=", 7))
                o_sort = a[7] == 't' ? 't' : a[7] == 's' ? 'S' : a[7] == 'e' ? 'X' : a[7] == 'v' ? 'v' : a[7] == 'n' && a[8] == 'o' ? 'U' : 0;
            else if (!strncmp(a, "--format=", 9))
                o_long = a[9] == 'l' || a[9] == 'v', o_format = a[9] == 's' ? '1' : a[9] == 'c' && a[10] == 'o' ? 'm' : a[9] == 'a' || a[9] == 'h' ? 'x' : 'C',
                format_set = 1;
            else if (!strncmp(a, "--width=", 8)) o_width = atoi(a + 8);
            else if (!strcmp(a, "--help")) {
                puts("usage: ls [-laAdRLH1CxmtSXvUrcuFpisQNqbhgoGnk] [-w COLS] [--color[=WHEN]] [--group-directories-first] "
                     "[--time-style=STYLE] [FILE...]");
                return 0;
            } else if (!strcmp(a, "--version")) {
                puts("ls (mbox)");
                return 0;
            } else if (strcmp(a, "--show-control-chars") && strncmp(a, "--block-size", 12) && strcmp(a, "--author") && strncmp(a, "--hyperlink", 11) &&
                       strcmp(a, "--context") && strncmp(a, "--tabsize", 9))
                ls_fail("unrecognized option '%s'", a);
            continue;
        }
        for (p = a + 1; *p; p++)
            switch (*p) {
            case 'l': o_long = 1, format_set = 1; break;
            case 'n': o_long = o_numeric = 1, format_set = 1; break;
            case 'g': o_long = o_noowner = 1, format_set = 1; break;
            case 'o': o_long = o_nogroup = 1, format_set = 1; break;
            case 'G': o_nogroup = 1; break;
            case 'h': o_human = 1; break;
            case 'a': o_all = 'a'; break;
            case 'A': o_all = 'A'; break;
            case 'd': o_dir = 1; break;
            case 'R': o_rec = 1; break;
            case 'L': o_deref = 1; break;
            case 'H': o_deref_args = 1; break;
            case '1': o_format = '1', o_long = 0, format_set = 1; break;
            case 'C': o_format = 'C', o_long = 0, format_set = 1; break;
            case 'x': o_format = 'x', o_long = 0, format_set = 1; break;
            case 'm': o_format = 'm', o_long = 0, format_set = 1; break;
            case 't': o_sort = 't'; break;
            case 'S': o_sort = 'S'; break;
            case 'X': o_sort = 'X'; break;
            case 'v': o_sort = 'v'; break;
            case 'U': o_sort = 'U'; break;
            case 'f': o_sort = 'U', o_all = 'a', color = 0; break;
            case 'r': o_rev = 1; break;
            case 'c': o_time = 'c'; break;
            case 'u': o_time = 'u'; break;
            case 'F': o_classify = 1; break;
            case 'p': o_slash = 1; break;
            case 'i': o_inode = 1; break;
            case 's': o_blocks = 1; break;
            case 'Q': o_quote = 2, quote_set = 1; break;
            case 'N': o_quote = 0, quote_set = 1; break;
            case 'q': o_hide_ctl = 1; break;
            case 'b': o_quote = 0, quote_set = 1, o_escape = 1; break;
            case 'k': o_kib = 1; break;
            case 'w':
                o_width = atoi(p[1] ? p + 1 : i + 1 < argc ? argv[++i] : "80");
                p = "x";
                break;
            case 'T': case 'I':
                if (!p[1])
                    i++;
                p = "x";
                break;
            case 'Z': case 'B': break;
            default: ls_fail("invalid option -- '%c'", *p);
            }
    }
    if (!format_set || (!o_long && !o_format))
        o_format = o_long ? 0 : o_tty ? 'C' : '1';
    if (!quote_set)
        o_quote = o_tty ? 1 : 0;
    if (o_tty && !quote_set)
        o_hide_ctl = 1;
    if ((o_time == 'c' || o_time == 'u') && !o_long && !o_sort)
        o_sort = 't';
    o_color = color;
    if (o_color)
        colors_init();
    if (o_width <= 0)
        o_width = 1 << 20;
    ls_now = time(0);
    if (!nops)
        ops[nops++] = (char *)".";
    files = xmalloc((size_t)(nops + 1) * sizeof *files);
    dirs = xmalloc((size_t)(nops + 1) * sizeof *dirs);
    for (i = 0; i < nops; i++) {
        LsEnt e;
        ent_load(&e, ops[i], ops[i], 1);
        if (!e.ok) {
            free(e.name);
            free(e.path);
            continue;
        }
        if (S_ISDIR(e.st.st_mode) && !o_dir && !(S_ISLNK(e.lst.st_mode)))
            dirs[nd++] = e;
        else
            files[nf++] = e;
    }
    ls_also = dirs, ls_nalso = nd;
    list(files, nf, 0);
    if (o_sort != 'U')
        qsort(dirs, nd, sizeof *dirs, ent_cmp);
    for (k = 0; k < nd; k++)
        list_dir(dirs[k].path, nops > 1 || o_rec ? (nf || nd > 1 || o_rec ? 1 : 1) : 0);
    return ls_status;
}
