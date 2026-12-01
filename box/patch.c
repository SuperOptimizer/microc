/* patch: apply a unified diff (what `diff -u` and `git diff` write) to the files it names.
   patch [-pN] [-R] [-N] [-s] [-d DIR] [-i PATCHFILE] [-o OUTFILE] [--dry-run] [FILE]
   A hunk is looked for where it says, then further and further away from there, then with one and with two of its
   outer context lines left out (fuzz); one that fits nowhere goes to FILE.rej and the status is 1. Files are made
   and removed as the patch says (/dev/null, "new file mode"); a patch that is already in is noticed. */
#include "box.h"

typedef struct Line {
    const char *s;
    size_t n;
} Line;

typedef struct Lines {
    Line *v;
    size_t n, cap;
    int nonl; /* the last line has no newline */
} Lines;

static void push(Lines *l, const char *s, size_t n)
{
    if (l->n == l->cap) {
        l->cap = l->cap * 2 + 64;
        l->v = xrealloc(l->v, l->cap * sizeof *l->v);
    }
    l->v[l->n].s = s;
    l->v[l->n++].n = n;
}

static void split(Lines *l, const char *text, size_t len)
{
    size_t i = 0;
    memset(l, 0, sizeof *l);
    while (i < len) {
        const char *nl = memchr(text + i, '\n', len - i);
        size_t n = nl ? (size_t)(nl - (text + i)) : len - i;
        push(l, text + i, n);
        if (!nl)
            l->nonl = 1;
        i += n + 1;
    }
}

static int same(const Line *a, const Line *b) { return a->n == b->n && !memcmp(a->s, b->s, a->n); }

/* the name in a "--- " / "+++ " line: to the tab or the end, without its first `strip` directories; 0 for /dev/null */
static char *header_name(const Line *l, int strip)
{
    const char *s = l->s + 4, *e = l->s + l->n, *t;
    int i;
    for (t = s; t < e && *t != '\t'; t++)
        ;
    e = t;
    while (e > s && (e[-1] == ' ' || e[-1] == '\r'))
        e--;
    if (e - s == 9 && !memcmp(s, "/dev/null", 9))
        return 0;
    for (i = 0; i < strip; i++) {
        const char *sl = memchr(s, '/', (size_t)(e - s));
        if (!sl)
            break;
        s = sl + 1;
        while (s < e && *s == '/')
            s++;
    }
    return xstrndup(s, (size_t)(e - s));
}

static int starts(const Line *l, const char *p)
{
    size_t n = strlen(p);
    return l->n >= n && !memcmp(l->s, p, n);
}

/* where in f, from `from` on, the lines a[0..na) lie: tried at `want`, then nearer and farther; -1 if nowhere */
static long find(const Lines *f, size_t from, long want, const Line *a, size_t na)
{
    long d, max = (long)f->n + 1;
    for (d = 0; d <= max; d++) {
        int k;
        for (k = 0; k < 2; k++) {
            long at = k ? want - d : want + d;
            size_t i;
            if ((k && !d) || at < (long)from || (size_t)at + na > f->n)
                continue;
            for (i = 0; i < na && same(&f->v[(size_t)at + i], &a[i]); i++)
                ;
            if (i == na)
                return at;
        }
    }
    return -1;
}

static void make_dirs(const char *path)
{
    char *d = xstrdup(path), *s;
    for (s = d + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(d, 0777);
            *s = '/';
        }
    free(d);
}

int patch_main(int argc, char **argv)
{
    int strip = -1, reverse = 0, forward = 0, silent = 0, dry = 0, i, st = 0;
    const char *pfile = 0, *only = 0, *outfile = 0;
    char *ptext;
    size_t plen, li;
    Lines p;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            if (!only)
                only = a;
            else if (!pfile)
                pfile = a;
            continue;
        }
        if (!strcmp(a, "--dry-run"))
            dry = 1;
        else if (!strncmp(a, "--strip=", 8))
            strip = atoi(a + 8);
        else if (!strcmp(a, "--reverse"))
            reverse = 1;
        else if (!strcmp(a, "--forward"))
            forward = 1;
        else if (!strcmp(a, "--silent") || !strcmp(a, "--quiet"))
            silent = 1;
        else if (!strncmp(a, "--input=", 8))
            pfile = a + 8;
        else if (!strncmp(a, "--directory=", 12)) {
            if (chdir(a + 12) < 0)
                die("%s: %s", a + 12, strerror(errno));
        } else if (!strcmp(a, "--batch") || !strcmp(a, "--unified") || !strcmp(a, "--no-backup-if-mismatch"))
            ;
        else if (a[1] == '-')
            die("unknown option %s", a);
        else {
            const char *q;
            for (q = a + 1; *q; q++) {
                if (*q == 'R')
                    reverse = 1;
                else if (*q == 'N')
                    forward = 1;
                else if (*q == 's')
                    silent = 1;
                else if (*q == 'u' || *q == 't' || *q == 'f' || *q == 'E' || *q == 'l')
                    ;
                else if (*q == 'p' || *q == 'i' || *q == 'd' || *q == 'o' || *q == 'F') {
                    const char *v = q[1] ? q + 1 : i + 1 < argc ? argv[++i] : 0;
                    if (!v)
                        die("-%c needs an argument", *q);
                    if (*q == 'p')
                        strip = atoi(v);
                    else if (*q == 'i')
                        pfile = v;
                    else if (*q == 'o')
                        outfile = v;
                    else if (*q == 'd' && chdir(v) < 0)
                        die("%s: %s", v, strerror(errno));
                    break;
                } else
                    die("unknown option -%c", *q);
            }
        }
    }
    ptext = pfile && strcmp(pfile, "-") ? readfile(pfile, &plen) : readall(0, &plen);
    if (!ptext)
        die("%s: %s", pfile, strerror(errno));
    split(&p, ptext, plen);
    for (li = 0; li < p.n;) {
        char *oldname, *newname, *name, *ftext = 0;
        size_t flen = 0, cur = 0, hunkno = 0, k;
        long offset = 0;
        Lines f, out, rej;
        int failed = 0, newmode = -1, exists, removes;
        struct stat sb;
        /* what stands before the "---" line may say the mode of a new file */
        if (starts(&p.v[li], "new file mode ") || starts(&p.v[li], "new mode "))
            newmode = (int)strtol(p.v[li].s + (p.v[li].s[4] == 'f' ? 14 : 9), 0, 8) & 0777;
        if (!(starts(&p.v[li], "--- ") && li + 1 < p.n && starts(&p.v[li + 1], "+++ "))) {
            li++;
            continue;
        }
        for (k = li; k-- > 0 && !starts(&p.v[k], "diff ") && !starts(&p.v[k], "+++ ");)
            if (starts(&p.v[k], "new file mode "))
                newmode = (int)strtol(p.v[k].s + 14, 0, 8) & 0777;
        oldname = header_name(&p.v[li], strip < 0 ? 1000 : strip);
        newname = header_name(&p.v[li + 1], strip < 0 ? 1000 : strip);
        li += 2;
        if (reverse) {
            char *t = oldname;
            oldname = newname;
            newname = t;
        }
        /* the file: the one named on the command line; else the new name, or the old one if only that is there */
        if (only)
            name = xstrdup(only);
        else if (newname && oldname && lstat(newname, &sb) < 0 && lstat(oldname, &sb) == 0)
            name = xstrdup(oldname);
        else
            name = xstrdup(newname ? newname : oldname ? oldname : "");
        if (!*name)
            die("a patch that names no file");
        removes = !newname;
        exists = stat(name, &sb) == 0;
        if (exists) {
            ftext = readfile(name, &flen);
            if (!ftext)
                die("%s: %s", name, strerror(errno));
        }
        split(&f, ftext ? ftext : "", flen);
        memset(&out, 0, sizeof out);
        memset(&rej, 0, sizeof rej);
        if (!silent)
            printf("patching file %s\n", name);
        while (li < p.n && starts(&p.v[li], "@@ -")) {
            Lines o, n;
            long ostart, ocount = 1, nstart, ncount = 1, at = -1;
            const char *h = p.v[li].s + 4;
            char *e;
            size_t first = li, lead = 0, trail = 0, fuzz, skip_front = 0, skip_back = 0;
            int o_nonl = 0, n_nonl = 0, last = 0;
            ostart = strtol(h, &e, 10);
            if (*e == ',')
                ocount = strtol(e + 1, &e, 10);
            while (*e == ' ')
                e++;
            if (*e != '+')
                die("line %lu of the patch: not a hunk header", (unsigned long)li + 1);
            nstart = strtol(e + 1, &e, 10);
            if (*e == ',')
                ncount = strtol(e + 1, &e, 10);
            li++;
            memset(&o, 0, sizeof o);
            memset(&n, 0, sizeof n);
            while (li < p.n && ((long)o.n < ocount || (long)n.n < ncount || (p.v[li].n && p.v[li].s[0] == '\\'))) {
                const Line *l = &p.v[li];
                int c = l->n ? l->s[0] : ' ';
                Line body;
                body.s = l->n ? l->s + 1 : l->s;
                body.n = l->n ? l->n - 1 : 0;
                if (c == '\\') { /* "\ No newline at end of file": of the line before */
                    if (last == ' ' || last == '-')
                        o_nonl = 1;
                    if (last == ' ' || last == '+')
                        n_nonl = 1;
                    li++;
                    continue;
                }
                if (c != ' ' && c != '-' && c != '+')
                    break;
                if (c != '+')
                    push(&o, body.s, body.n);
                if (c != '-')
                    push(&n, body.s, body.n);
                last = c;
                li++;
            }
            if ((long)o.n != ocount || (long)n.n != ncount)
                die("the hunk at line %lu of the patch is cut short", (unsigned long)first + 1);
            if (reverse) {
                Lines t = o;
                long tl = ostart;
                int tn = o_nonl;
                o = n;
                n = t;
                ostart = nstart;
                nstart = tl;
                o_nonl = n_nonl;
                n_nonl = tn;
            }
            hunkno++;
            /* the context at both ends, which fuzz may leave out */
            while (lead < o.n && lead < n.n && o.v[lead].s == n.v[lead].s)
                lead++;
            while (trail < o.n - lead && trail < n.n - lead && o.v[o.n - 1 - trail].s == n.v[n.n - 1 - trail].s)
                trail++;
            for (fuzz = 0; fuzz <= 2 && at < 0; fuzz++) {
                long want;
                skip_front = fuzz < lead ? fuzz : lead;
                skip_back = fuzz < trail ? fuzz : trail;
                if (fuzz && skip_front + skip_back == 0)
                    break;
                if (fuzz && o.n - skip_front - skip_back == 0)
                    break;
                want = (o.n ? ostart - 1 : ostart) + offset + (long)skip_front;
                if (want < (long)cur)
                    want = (long)cur;
                if (o.n == 0)
                    at = want <= (long)f.n ? want : (long)f.n;
                else {
                    at = find(&f, cur, want, o.v + skip_front, o.n - skip_front - skip_back);
                    /* (a hunk that ends without a newline fits only the end of the file, and the other way round) */
                    if (at >= 0 && !skip_back && (size_t)at + o.n - skip_front == f.n && o_nonl != f.nonl)
                        at = -1;
                }
                if (at >= 0)
                    break;
            }
            if (at < 0) {
                /* is it in already? then its new lines are where the old ones were looked for */
                long already = n.n ? find(&f, cur, nstart - 1 + offset < (long)cur ? (long)cur : nstart - 1 + offset, n.v, n.n) : -1;
                if (already >= 0) {
                    if (!silent)
                        printf("Hunk #%lu is in already (a patch applied before, or the wrong way round): left out\n", (unsigned long)hunkno);
                    if (!forward)
                        st = 1;
                    for (k = cur; k < (size_t)already + n.n; k++)
                        push(&out, f.v[k].s, f.v[k].n);
                    cur = (size_t)already + n.n;
                    free(o.v);
                    free(n.v);
                    continue;
                }
                if (!silent)
                    printf("Hunk #%lu FAILED at %ld.\n", (unsigned long)hunkno, ostart);
                failed++;
                for (k = first; k < li; k++)
                    push(&rej, p.v[k].s, p.v[k].n);
                free(o.v);
                free(n.v);
                continue;
            }
            at -= (long)skip_front;
            if (!silent && (at != (o.n ? ostart - 1 : ostart) + offset || fuzz))
                printf("Hunk #%lu succeeded at %ld%s%s (offset %ld line%s).\n", (unsigned long)hunkno, at + 1, fuzz ? " with fuzz " : "",
                       fuzz == 1 ? "1" : fuzz == 2 ? "2" : "", at - ((o.n ? ostart - 1 : ostart)),
                       at - (o.n ? ostart - 1 : ostart) == 1 ? "" : "s");
            offset = at - (o.n ? ostart - 1 : ostart);
            for (k = cur; k < (size_t)at + skip_front; k++)
                push(&out, f.v[k].s, f.v[k].n);
            for (k = skip_front; k < n.n - skip_back; k++)
                push(&out, n.v[k].s, n.v[k].n);
            cur = (size_t)at + o.n - skip_back;
            if (cur >= f.n && !skip_back)
                out.nonl = n_nonl; /* this hunk is the file's end */
            else if (cur >= f.n)
                out.nonl = f.nonl;
            free(o.v);
            free(n.v);
        }
        if (!hunkno)
            die("%s: the patch has no hunks for it", name);
        if (cur < f.n) {
            for (k = cur; k < f.n; k++)
                push(&out, f.v[k].s, f.v[k].n);
            out.nonl = f.nonl;
        }
        if (failed) {
            st = 1;
            if (!silent)
                printf("%d out of %lu hunk%s FAILED -- saving rejects to file %s.rej\n", failed, (unsigned long)hunkno, hunkno == 1 ? "" : "s",
                       outfile ? outfile : name);
        }
        if (!dry) {
            const char *to = outfile ? outfile : name;
            if (removes && out.n == 0 && !failed && !outfile) {
                if (exists && unlink(name) < 0)
                    die("%s: %s", name, strerror(errno));
            } else {
                char *tmp = xmalloc(strlen(to) + 16);
                FILE *fp;
                sprintf(tmp, "%s.patch-tmp", to);
                make_dirs(to);
                fp = fopen(tmp, "w");
                if (!fp)
                    die("%s: %s", tmp, strerror(errno));
                for (k = 0; k < out.n; k++) {
                    fwrite(out.v[k].s, 1, out.v[k].n, fp);
                    if (k + 1 < out.n || !out.nonl)
                        putc('\n', fp);
                }
                if (fclose(fp) != 0)
                    die("%s: %s", tmp, strerror(errno));
                chmod(tmp, (mode_t)(newmode >= 0 ? newmode : exists ? (int)(sb.st_mode & 0777) : 0644));
                if (rename(tmp, to) < 0)
                    die("%s: %s", to, strerror(errno));
                free(tmp);
            }
            if (failed) {
                char *rn = xmalloc(strlen(to) + 8);
                FILE *fp;
                sprintf(rn, "%s.rej", to);
                fp = fopen(rn, "w");
                if (fp) {
                    fprintf(fp, "--- %s\n+++ %s\n", name, name);
                    for (k = 0; k < rej.n; k++) {
                        fwrite(rej.v[k].s, 1, rej.v[k].n, fp);
                        putc('\n', fp);
                    }
                    fclose(fp);
                }
                free(rn);
            }
        }
        free(f.v);
        free(out.v);
        free(rej.v);
        free(ftext);
        free(oldname);
        free(newname);
        free(name);
    }
    free(p.v);
    free(ptext);
    return st;
}
