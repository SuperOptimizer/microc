/* diff: two files or two trees, line by line, as GNU diff shows them.
     diff [-u | -U N | -c | -C N | -y | -q | -e-less normal form] [-r] [-N] [-s] [-a] [-i] [-b] [-w] [-B] [-Z] [-E]
          [--strip-trailing-cr] [-I RE] [-p] [-F RE] [-L LABEL]... [-x PAT]... [-X FILE] [-W COLS] [--left-column]
          [--suppress-common-lines] [--color[=WHEN]] [-t] FILE1 FILE2
   The comparison is Myers' (the shortest script, found from both ends in linear space; a very long search settles for a
   good split, as GNU diff does), over the lines as numbers: lines that are the same under the options have the same one. */
#include "box.h"

typedef struct DFile {
    const char *name, *label;
    char *text;
    size_t len;
    char **line;   /* each line's start */
    size_t *llen;  /* its length without the newline */
    int *cls;      /* its class: equal lines, equal numbers */
    char *changed; /* 1: not in the other file */
    int n, nonl, missing;
    struct stat st;
} DFile;

static int o_format /* 0 normal, 'u', 'c', 'y', 'q' */, o_ctx = 3, o_rec, o_newfile, o_report_same, o_text, o_icase, o_bspace, o_wspace, o_blank, o_ztrail,
    o_tabexp_cmp, o_stripcr, o_noderef, o_func, o_color, o_width = 130, o_left_col, o_suppress, o_expand, o_brief;
static regex_t o_ignore_re, o_func_re;
static int o_have_ignore, o_have_func;
static const char *o_labels[2];
static int o_nlabels;
static char **o_excl;
static int o_nexcl;
static char o_cmdline[512]; /* the options as given, for the "diff -r ..." lines of a tree */
static int d_status;

static void d_fail(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "diff: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

/* ---- lines and their classes */
typedef struct DClass {
    char *key;
    size_t len;
    unsigned hash;
    int next;
} DClass;
static DClass *d_classes;
static int d_nclasses, d_capclasses, *d_buckets, d_nbuckets;

static void line_key(const char *s, size_t n, Buf *k)
{
    size_t i;
    k->n = 0;
    if (o_stripcr && n && s[n - 1] == '\r')
        n--;
    if (!(o_icase || o_bspace || o_wspace || o_ztrail || o_tabexp_cmp)) {
        bput(k, s, n);
        return;
    }
    if (o_ztrail || o_bspace)
        while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
            n--;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
            if (o_wspace)
                continue;
            if (o_bspace) {
                while (i + 1 < n && (s[i + 1] == ' ' || s[i + 1] == '\t'))
                    i++;
                bputc(k, ' ');
                continue;
            }
            if (o_tabexp_cmp && c == '\t') {
                do
                    bputc(k, ' ');
                while (k->n % 8);
                continue;
            }
        }
        bputc(k, o_icase ? tolower(c) : c);
    }
}
static int class_of(const char *s, size_t n)
{
    static Buf k;
    unsigned h = 2166136261u;
    size_t i;
    int c;
    line_key(s, n, &k);
    for (i = 0; i < k.n; i++)
        h = (h ^ (unsigned char)k.s[i]) * 16777619u;
    if (!d_nbuckets) {
        d_nbuckets = 1 << 16;
        d_buckets = xmalloc((size_t)d_nbuckets * sizeof *d_buckets);
        for (c = 0; c < d_nbuckets; c++)
            d_buckets[c] = -1;
    }
    for (c = d_buckets[h & (unsigned)(d_nbuckets - 1)]; c >= 0; c = d_classes[c].next)
        if (d_classes[c].hash == h && d_classes[c].len == k.n && !memcmp(d_classes[c].key, k.s, k.n))
            return c;
    if (d_nclasses == d_capclasses) {
        d_capclasses = d_capclasses ? d_capclasses * 2 : 4096;
        d_classes = xrealloc(d_classes, (size_t)d_capclasses * sizeof *d_classes);
    }
    if (d_nclasses > d_nbuckets * 4) { /* more room */
        int nb = d_nbuckets * 8;
        free(d_buckets);
        d_buckets = xmalloc((size_t)nb * sizeof *d_buckets);
        for (c = 0; c < nb; c++)
            d_buckets[c] = -1;
        for (c = 0; c < d_nclasses; c++) {
            d_classes[c].next = d_buckets[d_classes[c].hash & (unsigned)(nb - 1)];
            d_buckets[d_classes[c].hash & (unsigned)(nb - 1)] = c;
        }
        d_nbuckets = nb;
    }
    c = d_nclasses++;
    d_classes[c].key = xmalloc(k.n + 1);
    memcpy(d_classes[c].key, k.s, k.n);
    d_classes[c].len = k.n;
    d_classes[c].hash = h;
    d_classes[c].next = d_buckets[h & (unsigned)(d_nbuckets - 1)];
    d_buckets[h & (unsigned)(d_nbuckets - 1)] = c;
    return c;
}
static void split_lines(DFile *f)
{
    size_t i, s = 0, cap = 0;
    f->n = 0, f->nonl = 0;
    f->line = 0, f->llen = 0;
    for (i = 0; i <= f->len; i++) {
        if (i == f->len && s == f->len)
            break;
        if (i == f->len || f->text[i] == '\n') {
            if (i == f->len)
                f->nonl = 1;
            if ((size_t)f->n == cap) {
                cap = cap ? cap * 2 : 1024;
                f->line = xrealloc(f->line, cap * sizeof *f->line);
                f->llen = xrealloc(f->llen, cap * sizeof *f->llen);
            }
            f->line[f->n] = f->text + s;
            f->llen[f->n++] = i - s;
            s = i + 1;
        }
    }
    f->cls = xmalloc(((size_t)f->n + 1) * sizeof *f->cls);
    f->changed = xmalloc((size_t)f->n + 3);
    memset(f->changed, 0, (size_t)f->n + 3);
    f->changed++; /* (one before the first and one after the last, both 0, for the scans that look past the ends) */
    for (i = 0; i < (size_t)f->n; i++)
        f->cls[i] = class_of(f->line[i], f->llen[i]);
    if (f->nonl && f->n && !(o_bspace || o_wspace || o_ztrail)) {
        /* a last line without its newline is not the line with it (but for the options that do not look at the ends of lines) */
        Buf k;
        memset(&k, 0, sizeof k);
        bput(&k, f->line[f->n - 1], f->llen[f->n - 1]);
        bput(&k, "\0\\ no newline", 14);
        f->cls[f->n - 1] = class_of(k.s, k.n);
        free(k.s);
    }
}

/* ---- the comparison */
static int *d_fd, *d_bd; /* the furthest x reached on each diagonal, from the front and from the back */
static DFile *d_a, *d_b;
static int d_too_expensive;

static void midsnake(int alo, int ahi, int blo, int bhi, int *mx, int *my)
{
    const int *a = d_a->cls, *b = d_b->cls;
    int dmin = alo - bhi, dmax = ahi - blo, fmid = alo - blo, bmid = ahi - bhi, fmin = fmid, fmax = fmid, bmin = bmid, bmax = bmid, odd = (fmid - bmid) & 1, c, d;
    int *fd = d_fd, *bd = d_bd;
    fd[fmid] = alo;
    bd[bmid] = ahi;
    for (c = 1;; c++) {
        if (fmin > dmin)
            fd[--fmin - 1] = -1;
        else
            ++fmin;
        if (fmax < dmax)
            fd[++fmax + 1] = -1;
        else
            --fmax;
        for (d = fmax; d >= fmin; d -= 2) {
            int tlo = fd[d - 1], thi = fd[d + 1], x = tlo >= thi ? tlo + 1 : thi, y = x - d;
            while (x < ahi && y < bhi && a[x] == b[y])
                x++, y++;
            fd[d] = x;
            if (odd && bmin <= d && d <= bmax && bd[d] <= x) {
                *mx = x, *my = y;
                return;
            }
        }
        if (bmin > dmin)
            bd[--bmin - 1] = INT_MAX;
        else
            ++bmin;
        if (bmax < dmax)
            bd[++bmax + 1] = INT_MAX;
        else
            --bmax;
        for (d = bmax; d >= bmin; d -= 2) {
            int tlo = bd[d - 1], thi = bd[d + 1], x = tlo < thi ? tlo : thi - 1, y = x - d;
            while (x > alo && y > blo && a[x - 1] == b[y - 1])
                x--, y--;
            bd[d] = x;
            if (!odd && fmin <= d && d <= fmax && x <= fd[d]) {
                *mx = x, *my = y;
                return;
            }
        }
        if (c >= d_too_expensive) {
            /* far enough: split where one of the two searches got furthest */
            int fbest = -1, fx = alo, bbest = INT_MAX, bx = ahi;
            for (d = fmax; d >= fmin; d -= 2) {
                int x = fd[d] < ahi ? fd[d] : ahi, y = x - d;
                if (y > bhi)
                    x = bhi + d, y = bhi;
                if (x + y > fbest && x >= alo && y >= blo)
                    fbest = x + y, fx = x;
            }
            for (d = bmax; d >= bmin; d -= 2) {
                int x = bd[d] > alo ? bd[d] : alo, y = x - d;
                if (y < blo)
                    x = blo + d, y = blo;
                if (x + y < bbest && x <= ahi && y <= bhi)
                    bbest = x + y, bx = x;
            }
            if ((ahi + bhi) - bbest < fbest - (alo + blo))
                *mx = fx, *my = fbest - fx;
            else
                *mx = bx, *my = bbest - bx;
            return;
        }
    }
}
static void compare(int alo, int ahi, int blo, int bhi)
{
    const int *a = d_a->cls, *b = d_b->cls;
    int x, y;
    while (alo < ahi && blo < bhi && a[alo] == b[blo])
        alo++, blo++;
    while (alo < ahi && blo < bhi && a[ahi - 1] == b[bhi - 1])
        ahi--, bhi--;
    if (alo == ahi) {
        while (blo < bhi)
            d_b->changed[blo++] = 1;
        return;
    }
    if (blo == bhi) {
        while (alo < ahi)
            d_a->changed[alo++] = 1;
        return;
    }
    midsnake(alo, ahi, blo, bhi, &x, &y);
    if ((x == alo && y == blo) || (x == ahi && y == bhi)) { /* (no way to split: all of it differs) */
        while (alo < ahi)
            d_a->changed[alo++] = 1;
        while (blo < bhi)
            d_b->changed[blo++] = 1;
        return;
    }
    compare(alo, x, blo, y);
    compare(x, ahi, y, bhi);
}
/* Where a run of changed lines could as well lie a line further on (the line after it is the same as its first), it is moved as far down
   as it goes, joined with the runs it meets, and then back to where the other file has a change of its own: the form GNU diff shows. */
static void shift_boundaries(DFile *f, DFile *o, int lo, int n)
{
    char *changed = f->changed, *other = o->changed;
    const int *eq = f->cls;
    int i = lo, j = lo;
    for (;;) {
        int start, runlength, corresponding;
        while (i < n && !changed[i]) {
            while (other[j++]) {}
            i++;
        }
        if (i == n)
            break;
        start = i;
        while (changed[++i]) {}
        while (other[j])
            j++;
        do {
            runlength = i - start;
            while (start > lo && eq[start - 1] == eq[i - 1]) {
                changed[--start] = 1;
                changed[--i] = 0;
                while (changed[start - 1])
                    start--;
                while (other[--j]) {}
            }
            corresponding = other[j - 1] ? i : n;
            while (i != n && eq[start] == eq[i]) {
                changed[start++] = 0;
                changed[i++] = 1;
                while (changed[i])
                    i++;
                while (other[++j])
                    corresponding = i;
            }
        } while (runlength != i - start);
        while (corresponding < i) {
            changed[--start] = 1;
            changed[--i] = 0;
            while (other[--j]) {}
        }
    }
}

/* ---- the changes, in order */
typedef struct Change {
    int a0, a1, b0, b1; /* lines [a0,a1) of the first are replaced by [b0,b1) of the second */
    int ignorable;
} Change;
static Change *d_ch;
static int d_nch;

static int line_blank(const DFile *f, int i)
{
    size_t k, n = f->llen[i];
    if (o_stripcr && n && f->line[i][n - 1] == '\r')
        n--;
    if (o_wspace || o_bspace || o_ztrail) {
        for (k = 0; k < n; k++)
            if (!isspace((unsigned char)f->line[i][k]))
                return 0;
        return 1;
    }
    return n == 0;
}
static int line_ignored(const DFile *f, int i)
{
    char *copy;
    int r;
    if (o_blank && line_blank(f, i))
        return 1;
    if (!o_have_ignore)
        return 0;
    copy = xstrndup(f->line[i], f->llen[i]);
    r = regexec(&o_ignore_re, copy, 0, 0, 0) == 0;
    free(copy);
    return r;
}
static void collect_changes(DFile *a, DFile *b)
{
    int x = 0, y = 0, cap = 0;
    d_ch = 0, d_nch = 0;
    while (x < a->n || y < b->n) {
        if (!a->changed[x] && !b->changed[y] && x < a->n && y < b->n) {
            x++, y++;
            continue;
        }
        if (d_nch == cap)
            d_ch = xrealloc(d_ch, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *d_ch);
        d_ch[d_nch].a0 = x, d_ch[d_nch].b0 = y;
        while (x < a->n && a->changed[x])
            x++;
        while (y < b->n && b->changed[y])
            y++;
        d_ch[d_nch].a1 = x, d_ch[d_nch].b1 = y;
        d_ch[d_nch].ignorable = 0;
        if (o_blank || o_have_ignore) {
            int k, all = 1;
            for (k = d_ch[d_nch].a0; k < x && all; k++)
                all = line_ignored(a, k);
            for (k = d_ch[d_nch].b0; k < y && all; k++)
                all = line_ignored(b, k);
            d_ch[d_nch].ignorable = all;
        }
        if (d_ch[d_nch].a0 == x && d_ch[d_nch].b0 == y) { /* (cannot be: both at a common line) */
            x++, y++;
            continue;
        }
        d_nch++;
    }
}

/* ---- output */
static const char *C_HEAD = "", *C_LINE = "", *C_DEL = "", *C_ADD = "", *C_END = "";
static void put_line(const DFile *f, int i)
{
    if (o_expand) {
        size_t k, col = 0;
        for (k = 0; k < f->llen[i]; k++) {
            if (f->line[i][k] == '\t')
                do
                    putchar(' ');
                while (++col % 8);
            else
                putchar(f->line[i][k]), col++;
        }
    } else
        fwrite(f->line[i], 1, f->llen[i], stdout);
}
static void put_marked(const char *mark, const char *color, const DFile *f, int i)
{
    if (*color)
        fputs(color, stdout);
    fputs(mark, stdout);
    /* (a mark before an empty line has no blank after it in the unified and context forms; GNU diff 3.9 and later) */
    put_line(f, i);
    if (*color)
        fputs(C_END, stdout);
    putchar('\n');
    if (i == f->n - 1 && f->nonl)
        puts("\\ No newline at end of file");
}
static void time_of(const DFile *f, char *out, size_t n)
{
    char a[64], z[16];
    struct timespec ts = f->st.st_mtim;
    time_t t;
    struct tm *tm;
    if (f->missing)
        ts.tv_sec = 0, ts.tv_nsec = 0;
    t = ts.tv_sec;
    tm = localtime(&t);
    strftime(a, sizeof a, "%Y-%m-%d %H:%M:%S", tm);
    strftime(z, sizeof z, "%z", tm);
    snprintf(out, n, "%s.%09ld %s", a, (long)ts.tv_nsec, z);
}
static void file_header(const char *mark, const DFile *f, int which)
{
    char tm[96];
    fputs(C_HEAD, stdout);
    if (o_nlabels > which)
        printf("%s %s", mark, o_labels[which]);
    else if (o_format == 'c') {
        time_t t = f->missing ? 0 : f->st.st_mtime;
        strftime(tm, sizeof tm, "%a %b %e %H:%M:%S %Y", localtime(&t));
        printf("%s %s\t%s", mark, f->name, tm);
    } else {
        time_of(f, tm, sizeof tm);
        printf("%s %s\t%s", mark, f->name, tm);
    }
    fputs(C_END, stdout);
    putchar('\n');
}
/* the line a hunk lies in: the last one before it that begins as a function does (-p), or matches -F */
static void put_function(const DFile *a, int before, int *last_found, int *last_from)
{
    int i;
    for (i = before - 1; i >= *last_from; i--) {
        const char *s = a->line[i];
        size_t n = a->llen[i];
        int hit;
        if (o_have_func) {
            char *copy = xstrndup(s, n);
            hit = regexec(&o_func_re, copy, 0, 0, 0) == 0;
            free(copy);
        } else
            hit = n > 0 && (isalpha((unsigned char)s[0]) || s[0] == '$' || s[0] == '_');
        if (hit) {
            *last_found = i;
            break;
        }
    }
    *last_from = before > 0 ? before : 0;
    if (*last_found >= 0) {
        const char *s = a->line[*last_found];
        size_t n = a->llen[*last_found];
        if (n > 40)
            n = 40;
        while (n && isspace((unsigned char)s[n - 1]))
            n--;
        putchar(' ');
        fwrite(s, 1, n, stdout);
    }
}
static void range_normal(int lo, int hi) /* lines lo+1..hi, or the one before when empty */
{
    if (hi <= lo + 1)
        printf("%d", hi > lo ? lo + 1 : lo);
    else
        printf("%d,%d", lo + 1, hi);
}
static void out_normal(DFile *a, DFile *b)
{
    int k, i;
    for (k = 0; k < d_nch; k++) {
        Change *c = &d_ch[k];
        if (c->ignorable)
            continue;
        fputs(C_LINE, stdout);
        range_normal(c->a0, c->a1);
        putchar(c->a0 == c->a1 ? 'a' : c->b0 == c->b1 ? 'd' : 'c');
        range_normal(c->b0, c->b1);
        fputs(C_END, stdout);
        putchar('\n');
        for (i = c->a0; i < c->a1; i++)
            put_marked("< ", C_DEL, a, i);
        if (c->a0 < c->a1 && c->b0 < c->b1)
            puts("---");
        for (i = c->b0; i < c->b1; i++)
            put_marked("> ", C_ADD, b, i);
    }
}
/* the changes that go into one hunk with those around them: from, up to (not including) */
static int hunk_end(int from, int ctx)
{
    int k = from, last = from;
    for (k = from + 1; k < d_nch; k++) {
        if (d_ch[k].ignorable) {
            if (d_ch[k].a0 - d_ch[last].a1 > 2 * ctx)
                break;
            continue;
        }
        if (d_ch[k].a0 - d_ch[last].a1 > 2 * ctx)
            break;
        last = k;
    }
    return last + 1;
}
static void out_unified(DFile *a, DFile *b)
{
    int k = 0, last_found = -1, last_from = 0, header = 0;
    while (k < d_nch) {
        int end, a0, a1, b0, b1, x, y, j;
        if (d_ch[k].ignorable) {
            k++;
            continue;
        }
        end = hunk_end(k, o_ctx);
        if (!header) {
            file_header("---", a, 0);
            file_header("+++", b, 1);
            header = 1;
        }
        a0 = d_ch[k].a0 - o_ctx < 0 ? 0 : d_ch[k].a0 - o_ctx;
        b0 = d_ch[k].b0 - (d_ch[k].a0 - a0);
        a1 = d_ch[end - 1].a1 + o_ctx > a->n ? a->n : d_ch[end - 1].a1 + o_ctx;
        b1 = d_ch[end - 1].b1 + (a1 - d_ch[end - 1].a1);
        fputs(C_LINE, stdout);
        printf("@@ -%d", a1 - a0 ? a0 + 1 : a0);
        if (a1 - a0 != 1)
            printf(",%d", a1 - a0);
        printf(" +%d", b1 - b0 ? b0 + 1 : b0);
        if (b1 - b0 != 1)
            printf(",%d", b1 - b0);
        printf(" @@");
        fputs(C_END, stdout);
        if (o_func)
            put_function(a, a0, &last_found, &last_from);
        putchar('\n');
        x = a0, y = b0;
        for (j = k; j < end; j++) {
            for (; x < d_ch[j].a0; x++, y++)
                put_marked(" ", "", a, x);
            for (; x < d_ch[j].a1; x++)
                put_marked("-", C_DEL, a, x);
            for (; y < d_ch[j].b1; y++)
                put_marked("+", C_ADD, b, y);
        }
        for (; x < a1; x++, y++)
            put_marked(" ", "", a, x);
        k = end;
    }
}
static void range_context(int lo, int hi)
{
    if (hi <= lo)
        printf("%d", lo);
    else if (hi == lo + 1)
        printf("%d", hi);
    else
        printf("%d,%d", lo + 1, hi);
}
static void out_context(DFile *a, DFile *b)
{
    int k = 0, last_found = -1, last_from = 0, header = 0;
    while (k < d_nch) {
        int end, a0, a1, b0, b1, x, y, j, dels = 0, adds = 0;
        if (d_ch[k].ignorable) {
            k++;
            continue;
        }
        end = hunk_end(k, o_ctx);
        if (!header) {
            file_header("***", a, 0);
            file_header("---", b, 1);
            header = 1;
        }
        a0 = d_ch[k].a0 - o_ctx < 0 ? 0 : d_ch[k].a0 - o_ctx;
        b0 = d_ch[k].b0 - (d_ch[k].a0 - a0);
        a1 = d_ch[end - 1].a1 + o_ctx > a->n ? a->n : d_ch[end - 1].a1 + o_ctx;
        b1 = d_ch[end - 1].b1 + (a1 - d_ch[end - 1].a1);
        for (j = k; j < end; j++) {
            dels += d_ch[j].a1 - d_ch[j].a0;
            adds += d_ch[j].b1 - d_ch[j].b0;
        }
        printf("***************");
        if (o_func)
            put_function(a, a0, &last_found, &last_from);
        putchar('\n');
        fputs(C_LINE, stdout);
        printf("*** ");
        range_context(a0, a1);
        printf(" ****");
        fputs(C_END, stdout);
        putchar('\n');
        if (dels) {
            x = a0;
            for (j = k; j < end; j++) {
                for (; x < d_ch[j].a0; x++)
                    put_marked("  ", C_DEL, a, x); /* (GNU diff colours the whole of each part) */
                for (; x < d_ch[j].a1; x++)
                    put_marked(d_ch[j].b0 < d_ch[j].b1 ? "! " : "- ", C_DEL, a, x);
            }
            for (; x < a1; x++)
                put_marked("  ", C_DEL, a, x);
        }
        fputs(C_LINE, stdout);
        printf("--- ");
        range_context(b0, b1);
        printf(" ----");
        fputs(C_END, stdout);
        putchar('\n');
        if (adds) {
            y = b0;
            for (j = k; j < end; j++) {
                for (; y < d_ch[j].b0; y++)
                    put_marked("  ", C_ADD, b, y);
                for (; y < d_ch[j].b1; y++)
                    put_marked(d_ch[j].a0 < d_ch[j].a1 ? "! " : "+ ", C_ADD, b, y);
            }
            for (; y < b1; y++)
                put_marked("  ", C_ADD, b, y);
        }
        k = end;
    }
}
/* side by side: the halves and the column of the mark as GNU diff reckons them */
static int sd_half, sd_col2;
static int sd_tab_to(int from, int to)
{
    int tab;
    if (!o_expand)
        for (tab = from + 8 - from % 8; tab <= to; tab += 8) {
            putchar('\t');
            from = tab;
        }
    while (from++ < to)
        putchar(' ');
    return to;
}
static int sd_half_line(const DFile *f, int i, int indent, int bound)
{
    int in = 0, out = 0;
    size_t k;
    for (k = 0; k < f->llen[i]; k++) {
        unsigned char c = (unsigned char)f->line[i][k];
        if (c == '\t') {
            int spaces = 8 - in % 8; /* (from the start of this half, as GNU diff counts) */
            if (in == out) {
                int tabstop = out + spaces;
                if (o_expand) {
                    if (bound < tabstop)
                        tabstop = bound;
                    for (; out < tabstop; out++)
                        putchar(' ');
                } else if (tabstop < bound) {
                    out = tabstop;
                    putchar('\t');
                }
            }
            in += spaces;
        } else if (c == '\r') {
            putchar(c);
            sd_tab_to(0, indent);
            in = out = 0;
        } else if (c == '\b') {
            if (in && out > --in)
                out = in;
            else if (in == out)
                putchar(c);
        } else {
            if (in++ < bound) {
                out = in;
                putchar(c);
            }
        }
    }
    return out;
}
static void sd_line(const DFile *a, int x, int sep, const DFile *b, int y)
{
    int col = 0, left_nl = 0, right_nl = 0;
    if (a && x >= 0) {
        left_nl = !(x == a->n - 1 && a->nonl);
        col = sd_half_line(a, x, 0, sd_half);
    }
    if (b && y >= 0)
        right_nl = !(y == b->n - 1 && b->nonl);
    if (sep != ' ') {
        col = sd_tab_to(col, (sd_half + sd_col2 - 1) >> 1) + 1;
        if (sep == '|' && left_nl != right_nl)
            sep = left_nl ? '/' : '\\'; /* one of the two lacks its newline */
        putchar(sep);
    }
    if (b && y >= 0 && b->llen[y]) {
        col = sd_tab_to(col, sd_col2);
        sd_half_line(b, y, col, sd_half);
    }
    if (left_nl || right_nl)
        putchar('\n');
}
static void out_side(DFile *a, DFile *b)
{
    int k, x = 0, y = 0;
    {
        int t = o_expand ? 1 : 8, w = o_width, tg = t + 3, un = (w >> 1) + (tg >> 1) + (w & tg & 1), off = un - un % t;
        sd_half = off <= 3 ? 0 : (off - 3 < w - off ? off - 3 : w - off);
        if (sd_half < 0)
            sd_half = 0;
        sd_col2 = sd_half ? off : w;
    }
    for (k = 0; k <= d_nch; k++) {
        int a0 = k < d_nch ? d_ch[k].a0 : a->n, i;
        for (; x < a0; x++, y++)
            if (!o_suppress) {
                if (o_left_col)
                    sd_line(a, x, '(', 0, -1);
                else
                    sd_line(a, x, ' ', b, y);
            }
        if (k == d_nch)
            break;
        /* changed lines side by side as far as both have them, then the rest of the longer side */
        for (i = 0; x + i < d_ch[k].a1 && y + i < d_ch[k].b1; i++)
            sd_line(a, x + i, '|', b, y + i);
        for (; x + i < d_ch[k].a1; i++)
            sd_line(a, x + i, '<', 0, -1);
        for (; y + i < d_ch[k].b1; i++)
            sd_line(0, -1, '>', b, y + i);
        x = d_ch[k].a1, y = d_ch[k].b1;
    }
}

/* ---- two files */
static int load_file(DFile *f, const char *name)
{
    memset(f, 0, sizeof *f);
    f->name = name;
    if (!strcmp(name, "-")) {
        f->text = readall(0, &f->len);
        fstat(0, &f->st);
        return f->text != 0;
    }
    if (stat(name, &f->st) < 0) {
        if (o_newfile && (errno == ENOENT || errno == ENOTDIR)) {
            f->missing = 1;
            f->text = xstrdup("");
            return 1;
        }
        return 0;
    }
    f->text = readfile(name, &f->len);
    return f->text != 0;
}
static int looks_binary(const DFile *f)
{
    size_t n = f->len < 32768 ? f->len : 32768;
    return n && memchr(f->text, 0, n) != 0;
}
/* 0: the same, 1: they differ, 2: trouble */
static int diff_files(const char *na, const char *nb)
{
    static DFile a, b;
    int i, total, differ = 0;
    struct stat sa, sb;
    if (strcmp(na, "-") && strcmp(nb, "-") && stat(na, &sa) == 0 && stat(nb, &sb) == 0 && S_ISREG(sa.st_mode) && S_ISREG(sb.st_mode)) {
        /* what is the same byte for byte is the same, and is not loaded to find that out */
        int same = (sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino) ? 1 : sa.st_size == sb.st_size ? box_same_files(na, nb) : 0;
        if (same == 1 && o_format == 'y' && !o_brief)
            same = -1; /* (side by side shows the lines all the same) */
        if (same == 1) {
            if (o_report_same)
                printf("Files %s and %s are identical\n", na, nb);
            return 0;
        }
        if (same == 0 && o_brief && !(o_icase || o_bspace || o_wspace || o_blank || o_ztrail || o_tabexp_cmp || o_stripcr || o_have_ignore)) {
            printf("Files %s and %s differ\n", na, nb);
            return 1;
        }
    }
    if (!load_file(&a, na)) {
        fflush(stdout);
        fprintf(stderr, "diff: %s: %s\n", na, strerror(errno));
        return 2;
    }
    if (!load_file(&b, nb)) {
        fflush(stdout);
        fprintf(stderr, "diff: %s: %s\n", nb, strerror(errno));
        free(a.text);
        return 2;
    }
    if (!o_text && (looks_binary(&a) || looks_binary(&b))) {
        differ = a.len != b.len || memcmp(a.text, b.text, a.len);
        if (differ)
            printf(o_brief ? "Files %s and %s differ\n" : "Binary files %s and %s differ\n", na, nb);
        else if (o_report_same)
            printf("Files %s and %s are identical\n", na, nb);
        free(a.text);
        free(b.text);
        return differ;
    }
    split_lines(&a);
    split_lines(&b);
    d_a = &a, d_b = &b;
    total = a.n + b.n + 3;
    d_fd = xmalloc((size_t)(2 * total + 4) * sizeof *d_fd);
    d_bd = xmalloc((size_t)(2 * total + 4) * sizeof *d_bd);
    d_fd += total + 1, d_bd += total + 1;
    for (d_too_expensive = 1, i = total; i; i >>= 2)
        d_too_expensive <<= 1;
    if (d_too_expensive < 4096)
        d_too_expensive = 4096;
    {
        /* The lines the two files begin and end with alike, byte for byte, are left out of the comparison, but for as many as the
           context shows (GNU diff's "horizon"): a change is never moved into them. */
        int pre = 0, suf = 0, horizon = o_format == 'u' || o_format == 'c' ? o_ctx : 0, lo, sx;
        while (pre < a.n && pre < b.n && a.llen[pre] == b.llen[pre] && !memcmp(a.line[pre], b.line[pre], a.llen[pre]) &&
               !((pre == a.n - 1 && a.nonl) != (pre == b.n - 1 && b.nonl)))
            pre++;
        while (suf < a.n - pre && suf < b.n - pre && a.llen[a.n - 1 - suf] == b.llen[b.n - 1 - suf] &&
               !memcmp(a.line[a.n - 1 - suf], b.line[b.n - 1 - suf], a.llen[a.n - 1 - suf]) && (suf > 0 || a.nonl == b.nonl))
            suf++;
        lo = pre > horizon ? pre - horizon : 0;
        sx = suf > horizon ? suf - horizon : 0;
        compare(lo, a.n - sx, lo, b.n - sx);
        shift_boundaries(&a, &b, lo, a.n - sx);
        shift_boundaries(&b, &a, lo, b.n - sx);
    }
    free(d_fd - total - 1);
    free(d_bd - total - 1);
    collect_changes(&a, &b);
    for (i = 0; i < d_nch; i++)
        if (!d_ch[i].ignorable)
            differ = 1;
    if (o_brief) {
        if (differ)
            printf("Files %s and %s differ\n", na, nb);
    } else if (o_format == 'y')
        out_side(&a, &b);
    else if (differ) {
        if (o_format == 'u')
            out_unified(&a, &b);
        else if (o_format == 'c')
            out_context(&a, &b);
        else
            out_normal(&a, &b);
    }
    if (!differ && o_report_same)
        printf("Files %s and %s are identical\n", na, nb);
    free(d_ch);
    free(a.text), free(a.line), free(a.llen), free(a.cls), free(a.changed - 1);
    free(b.text), free(b.line), free(b.llen), free(b.cls), free(b.changed - 1);
    return differ;
}

/* ---- two trees */
static int excluded(const char *name)
{
    int i;
    for (i = 0; i < o_nexcl; i++)
        if (fnmatch(o_excl[i], name, 0) == 0)
            return 1;
    return 0;
}
static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static char **list_dir(const char *d, int *n)
{
    DIR *dir = opendir(d);
    struct dirent *de;
    char **v = 0;
    int cap = 0;
    *n = 0;
    if (!dir)
        return 0;
    while ((de = readdir(dir)) != 0) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || excluded(de->d_name))
            continue;
        if (*n == cap)
            v = xrealloc(v, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *v);
        v[(*n)++] = xstrdup(de->d_name);
    }
    closedir(dir);
    if (!v)
        v = xmalloc(sizeof *v);
    qsort(v, (size_t)*n, sizeof *v, name_cmp);
    return v;
}
static char *join(const char *a, const char *b)
{
    char *p = xmalloc(strlen(a) + strlen(b) + 2);
    sprintf(p, "%s%s%s", a, *a && a[strlen(a) - 1] == '/' ? "" : "/", b);
    return p;
}
static const char *kind_name(const struct stat *s)
{
    return S_ISDIR(s->st_mode) ? "directory" : S_ISREG(s->st_mode) ? (s->st_size ? "regular file" : "regular empty file") : S_ISFIFO(s->st_mode) ? "fifo" :
           S_ISCHR(s->st_mode) ? "character special file" : S_ISBLK(s->st_mode) ? "block special file" : S_ISSOCK(s->st_mode) ? "socket" : "weird file";
}
static void diff_pair(const char *pa, const char *pb, int depth);
static void diff_dirs(const char *a, const char *b, int depth)
{
    int na = 0, nb = 0, i = 0, j = 0;
    char **va = list_dir(a, &na), **vb = list_dir(b, &nb);
    if (!va || !vb) {
        struct stat s;
        /* (-N: a directory one side lacks is an empty one) */
        if (o_newfile && ((!va && stat(a, &s) < 0) || (!vb && stat(b, &s) < 0))) {
            if (!va)
                va = xmalloc(sizeof *va), na = 0;
            if (!vb)
                vb = xmalloc(sizeof *vb), nb = 0;
        } else {
            fflush(stdout);
            fprintf(stderr, "diff: %s: %s\n", va ? b : a, strerror(errno));
            d_status = 2;
            return;
        }
    }
    while (i < na || j < nb) {
        int c = i >= na ? 1 : j >= nb ? -1 : strcmp(va[i], vb[j]);
        char *pa = join(a, c <= 0 ? va[i] : vb[j]), *pb = join(b, c <= 0 ? va[i] : vb[j]);
        if (c && !o_newfile) {
            printf("Only in %s: %s\n", c < 0 ? a : b, c < 0 ? va[i] : vb[j]);
            if (d_status < 1)
                d_status = 1;
        } else
            diff_pair(pa, pb, depth + 1);
        free(pa);
        free(pb);
        if (c <= 0)
            i++;
        if (c >= 0)
            j++;
    }
}
static void diff_pair(const char *pa, const char *pb, int depth)
{
    struct stat sa, sb;
    int ha = (strcmp(pa, "-") ? stat(pa, &sa) : fstat(0, &sa)) == 0, hb = (strcmp(pb, "-") ? stat(pb, &sb) : fstat(0, &sb)) == 0, r;
    if (depth > 0) {
        struct stat la, lb;
        int xa = lstat(pa, &la) == 0, xb = lstat(pb, &lb) == 0, ka = xa && S_ISLNK(la.st_mode), kb = xb && S_ISLNK(lb.st_mode);
        if ((ka || kb) && xa && xb && (o_noderef || (ka && kb && !ha && !hb))) {
            /* links as links: with --no-dereference, and always for two that lead nowhere (the same if they say the same) */
            char ta[4096], tb[4096];
            long na = ka ? readlink(pa, ta, sizeof ta - 1) : -1, nb = kb ? readlink(pb, tb, sizeof tb - 1) : -1;
            if (ka && kb) {
                if (na < 0 || nb < 0 || na != nb || memcmp(ta, tb, (size_t)na)) {
                    ta[na < 0 ? 0 : na] = 0, tb[nb < 0 ? 0 : nb] = 0;
                    if (o_noderef)
                        printf("Symbolic links '%s' -> '%s' and '%s' -> '%s' differ\n", pa, ta, pb, tb);
                    else
                        printf("Symbolic links %s and %s differ\n", pa, pb);
                    if (d_status < 1)
                        d_status = 1;
                }
            } else {
                printf("File %s is a %s while file %s is a %s\n", pa, ka ? "symbolic link" : kind_name(&la), pb, kb ? "symbolic link" : kind_name(&lb));
                if (d_status < 1)
                    d_status = 1;
            }
            return;
        }
    }
    if (o_newfile && ha != hb && S_ISDIR((ha ? sa : sb).st_mode)) {
        /* -N: a directory one side lacks is an empty one there */
        if (depth == 0 || o_rec)
            diff_dirs(pa, pb, depth);
        else
            printf("Common subdirectories: %s and %s\n", pa, pb);
        return;
    }
    if (!ha && !hb) {
        fflush(stdout);
        fprintf(stderr, "diff: %s: %s\n", pa, strerror(errno));
        d_status = 2;
        return;
    }
    if (depth > 0 && (!ha || !hb) && o_newfile) {
        /* in a tree with -N: what one side lacks is empty there */
        if ((ha && S_ISDIR(sa.st_mode)) || (hb && S_ISDIR(sb.st_mode))) {
            if (o_rec)
                diff_dirs(pa, pb, depth);
            return;
        }
    } else if (!ha || !hb) {
        if (!(o_newfile && depth <= 0)) {
            fflush(stdout);
            fprintf(stderr, "diff: %s: %s\n", ha ? pb : pa, strerror(errno));
            d_status = 2;
            return;
        }
    }
    if (ha && hb && S_ISDIR(sa.st_mode) && S_ISDIR(sb.st_mode)) {
        if (depth == 0 || o_rec)
            diff_dirs(pa, pb, depth);
        else
            printf("Common subdirectories: %s and %s\n", pa, pb);
        return;
    }
    if (ha && hb && S_ISDIR(sa.st_mode) != S_ISDIR(sb.st_mode)) {
        if (depth == 0 && strcmp(pa, "-") && strcmp(pb, "-")) {
            /* diff FILE DIR: FILE and the file of that name in DIR */
            const char *file = S_ISDIR(sa.st_mode) ? pb : pa, *base = strrchr(file, '/');
            char *in = join(S_ISDIR(sa.st_mode) ? pa : pb, base ? base + 1 : file);
            if (S_ISDIR(sa.st_mode))
                diff_pair(in, pb, -1);
            else
                diff_pair(pa, in, -1);
            free(in);
            return;
        }
        printf("File %s is a %s while file %s is a %s\n", pa, kind_name(&sa), pb, kind_name(&sb));
        if (d_status < 1)
            d_status = 1;
        return;
    }
    if (ha && hb && (!S_ISREG(sa.st_mode) || !S_ISREG(sb.st_mode)) && depth > 0 && ((sa.st_mode & S_IFMT) != (sb.st_mode & S_IFMT))) {
        printf("File %s is a %s while file %s is a %s\n", pa, kind_name(&sa), pb, kind_name(&sb));
        if (d_status < 1)
            d_status = 1;
        return;
    }
    if (ha && hb && depth > 0 && !S_ISREG(sa.st_mode) && !S_ISREG(sb.st_mode)) /* two fifos, two devices: nothing to read */
        return;
    if (depth > 0 && !o_brief && !(ha && hb && sa.st_size == sb.st_size && box_same_files(pa, pb) == 1)) {
        /* in a tree, what a pair of files shows is headed by the command that shows it; the head is there only when lines follow, so the
           lines are made first, into a file of their own */
        FILE *mem = tmpfile();
        if (mem) {
            char *buf;
            size_t len = 0;
            int saved;
            fflush(stdout);
            saved = dup(1);
            dup2(fileno(mem), 1);
            r = diff_files(pa, pb);
            fflush(stdout);
            dup2(saved, 1);
            close(saved);
            lseek(fileno(mem), 0, SEEK_SET);
            buf = readall(fileno(mem), &len);
            fclose(mem);
            if (r == 1 && len && strncmp(buf, "Files ", 6) && strncmp(buf, "Binary files ", 13))
                printf("diff%s %s %s\n", o_cmdline, pa, pb);
            if (buf && len)
                fwrite(buf, 1, len, stdout);
            free(buf);
            if (r > d_status)
                d_status = r;
            return;
        }
    }
    r = diff_files(pa, pb);
    if (r > d_status)
        d_status = r;
}

int diff_main(int argc, char **argv)
{
    int i, nops = 0, only = 0, color = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    size_t cl = 0;
    o_format = 0, o_ctx = 3, o_rec = o_newfile = o_report_same = o_text = o_icase = o_bspace = o_wspace = o_blank = o_ztrail = o_tabexp_cmp = o_stripcr = 0;
    o_func = o_color = o_left_col = o_suppress = o_expand = o_brief = o_have_ignore = o_have_func = o_nlabels = o_nexcl = o_noderef = 0;
    o_width = 130;
    o_excl = xmalloc((size_t)(argc + 1) * sizeof *o_excl);
    o_cmdline[0] = 0;
    d_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p, *v;
        int first_arg = i;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            only = 1;
            continue;
        }
        if (a[1] == '-') {
            const char *eq = strchr(a, '=');
            size_t nl = eq ? (size_t)(eq - a) : strlen(a);
#define DL(name) (strlen(name) == nl && !strncmp(a, name, nl))
#define DV() (eq ? eq + 1 : i + 1 < argc ? argv[++i] : (d_fail("option '%s' requires an argument", a), ""))
            if (DL("--brief")) o_brief = 1;
            else if (DL("--unified")) o_format = 'u', o_ctx = eq ? atoi(eq + 1) : 3;
            else if (DL("--context")) o_format = 'c', o_ctx = eq ? atoi(eq + 1) : 3;
            else if (DL("--normal")) o_format = 0;
            else if (DL("--side-by-side")) o_format = 'y';
            else if (DL("--recursive")) o_rec = 1;
            else if (DL("--new-file") || DL("--unidirectional-new-file")) o_newfile = 1;
            else if (DL("--report-identical-files")) o_report_same = 1;
            else if (DL("--text")) o_text = 1;
            else if (DL("--ignore-case")) o_icase = 1;
            else if (DL("--ignore-space-change")) o_bspace = 1;
            else if (DL("--ignore-all-space")) o_wspace = 1;
            else if (DL("--ignore-blank-lines")) o_blank = 1;
            else if (DL("--ignore-trailing-space")) o_ztrail = 1;
            else if (DL("--ignore-tab-expansion")) o_tabexp_cmp = 1;
            else if (DL("--strip-trailing-cr")) o_stripcr = 1;
            else if (DL("--show-c-function")) o_func = 1;
            else if (DL("--expand-tabs")) o_expand = 1;
            else if (DL("--left-column")) o_left_col = 1;
            else if (DL("--suppress-common-lines")) o_suppress = 1;
            else if (DL("--no-dereference")) o_noderef = 1;
            else if (DL("--minimal") || DL("--speed-large-files") || DL("--initial-tab") || DL("--suppress-blank-empty")) ;
            else if (DL("--width")) o_width = atoi(DV());
            else if (DL("--label")) {
                v = DV();
                if (o_nlabels < 2)
                    o_labels[o_nlabels++] = v;
            } else if (DL("--exclude")) o_excl[o_nexcl++] = (char *)DV();
            else if (DL("--exclude-from")) {
                char *t = readfile(DV(), 0), *q;
                if (!t)
                    d_fail("%s: %s", eq ? eq + 1 : argv[i], strerror(errno));
                for (q = strtok(t, "\n"); q; q = strtok(0, "\n"))
                    if (*q) {
                        o_excl = xrealloc(o_excl, (size_t)(o_nexcl + argc + 2) * sizeof *o_excl);
                        o_excl[o_nexcl++] = q;
                    }
            } else if (DL("--ignore-matching-lines")) {
                if (regcomp(&o_ignore_re, DV(), REG_NOSUB | REG_NEWLINE))
                    d_fail("%s: bad regular expression", a);
                o_have_ignore = 1;
            } else if (DL("--show-function-line")) {
                if (regcomp(&o_func_re, DV(), REG_NOSUB | REG_NEWLINE))
                    d_fail("%s: bad regular expression", a);
                o_func = o_have_func = 1;
            } else if (DL("--color") || DL("--colour"))
                color = !eq || !strcmp(eq + 1, "always") ? 1 : !strcmp(eq + 1, "auto") ? isatty(1) : 0;
            else if (DL("--help")) {
                puts("usage: diff [-u | -U N | -c | -C N | -y | -q] [-r] [-N] [-s] [-a] [-i] [-b] [-w] [-B] [-Z] [-p] [-L LABEL] [-x PAT] [--color] FILE1 FILE2");
                return 0;
            } else if (DL("--version")) {
                puts("diff (mbox)");
                return 0;
            } else {
                fflush(stdout);
                fprintf(stderr, "diff: unrecognized option '%s'\n", a);
                return 2;
            }
        } else
            for (p = a + 1; *p; p++) {
                switch (*p) {
                case 'q': o_brief = 1; break;
                case 'u': o_format = 'u'; break;
                case 'c': o_format = 'c'; break;
                case 'y': o_format = 'y'; break;
                case 'r': o_rec = 1; break;
                case 'N': case 'P': o_newfile = 1; break;
                case 's': o_report_same = 1; break;
                case 'a': o_text = 1; break;
                case 'i': o_icase = 1; break;
                case 'b': o_bspace = 1; break;
                case 'w': o_wspace = 1; break;
                case 'B': o_blank = 1; break;
                case 'Z': o_ztrail = 1; break;
                case 'E': o_tabexp_cmp = 1; break;
                case 'p': o_func = 1; break;
                case 't': o_expand = 1; break;
                case 'd': case 'H': case 'T': break;
                case 'U': case 'C': case 'L': case 'x': case 'X': case 'I': case 'F': case 'W': case 'S': {
                    int o = *p;
                    v = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                    if (!v) {
                        fflush(stdout);
                        fprintf(stderr, "diff: option requires an argument -- '%c'\n", o);
                        return 2;
                    }
                    if (o == 'U' || o == 'C') {
                        if (!*v || v[strspn(v, "0123456789")])
                            d_fail("invalid context length '%s'", v);
                        o_format = o == 'U' ? 'u' : 'c', o_ctx = atoi(v);
                    } else if (o == 'L') {
                        if (o_nlabels < 2)
                            o_labels[o_nlabels++] = v;
                    } else if (o == 'x')
                        o_excl[o_nexcl++] = (char *)v;
                    else if (o == 'X') {
                        char *t = readfile(v, 0), *q;
                        if (!t)
                            d_fail("%s: %s", v, strerror(errno));
                        for (q = strtok(t, "\n"); q; q = strtok(0, "\n"))
                            if (*q) {
                                o_excl = xrealloc(o_excl, (size_t)(o_nexcl + argc + 2) * sizeof *o_excl);
                                o_excl[o_nexcl++] = q;
                            }
                    } else if (o == 'I') {
                        if (regcomp(&o_ignore_re, v, REG_NOSUB | REG_NEWLINE))
                            d_fail("%s: bad regular expression", v);
                        o_have_ignore = 1;
                    } else if (o == 'F') {
                        if (regcomp(&o_func_re, v, REG_NOSUB | REG_NEWLINE))
                            d_fail("%s: bad regular expression", v);
                        o_func = o_have_func = 1;
                    } else if (o == 'W')
                        o_width = atoi(v);
                    p = "x";
                    break;
                }
                default:
                    if (isdigit((unsigned char)*p)) { /* -3: lines of context */
                        o_ctx = (int)strtol(p, (char **)&p, 10);
                        p--;
                        break;
                    }
                    fflush(stdout);
                    fprintf(stderr, "diff: invalid option -- '%c'\n", *p);
                    return 2;
                }
            }
        /* (as given, for the head lines of a tree's pairs) */
        for (; first_arg <= i && cl < sizeof o_cmdline - 2; first_arg++) {
            const char *w = argv[first_arg];
            int plain = *w != 0;
            for (p = w; *p; p++)
                if (!isalnum((unsigned char)*p) && !strchr("_+-./:,@%", *p))
                    plain = 0;
            cl += (size_t)snprintf(o_cmdline + cl, sizeof o_cmdline - cl, plain ? " %s" : " '%s'", w);
        }
    }
    if (nops < 2) {
        fflush(stdout);
        fprintf(stderr, nops ? "diff: missing operand after '%s'\n" : "diff: missing operand after 'diff'\n", nops ? ops[nops - 1] : "");
        return 2;
    }
    if (nops > 2) {
        fflush(stdout);
        fprintf(stderr, "diff: extra operand '%s'\n", ops[2]);
        return 2;
    }
    if (color)
        C_HEAD = "\033[1m", C_LINE = "\033[36m", C_DEL = "\033[31m", C_ADD = "\033[32m", C_END = "\033[0m";
    else
        C_HEAD = C_LINE = C_DEL = C_ADD = C_END = "";
    if (!strcmp(ops[0], "-") && !strcmp(ops[1], "-"))
        return 0;
    diff_pair(ops[0], ops[1], 0);
    return d_status;
}
