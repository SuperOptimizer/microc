/* glob(): '*' and '?' within a path segment (not matching a leading '.'), '**' any number of segments. Each pattern's
   matches are sorted (strcmp) and appended in pattern order without duplicates, as GNU make's $(wildcard) does. */
#include "mb.h"
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int seg_inner(const char *p, const char *pe, const char *s, const char *se) {
    while (p < pe) {
        if (*p == '*') {
            p++;
            for (const char *t = se; t >= s; t--)
                if (seg_inner(p, pe, t, se)) return 1;
            return 0;
        }
        if (s >= se) return 0;
        if (*p != '?' && *p != *s) return 0;
        p++;
        s++;
    }
    return s == se;
}
static int seg_match(const char *p, const char *pe, const char *s, const char *se) {
    if (s < se && *s == '.' && p < pe && *p != '.') return 0; /* a wildcard does not match a leading '.' */
    return seg_inner(p, pe, s, se);
}
/* a whole path against a whole pattern */
static int path_match(const char *p, const char *s) {
    if (!*p) return !*s;
    const char *pe = strchr(p, '/');
    if (!pe) pe = p + strlen(p);
    if (pe - p == 2 && p[0] == '*' && p[1] == '*') {
        const char *rest = *pe ? pe + 1 : pe;
        if (!*rest) return 1;
        for (const char *t = s;;) {
            if (path_match(rest, t)) return 1;
            t = strchr(t, '/');
            if (!t) return 0;
            t++;
        }
    }
    const char *se = strchr(s, '/');
    if (!se) se = s + strlen(s);
    if (!seg_match(p, pe, s, se)) return 0;
    if (!*pe) return !*se;
    if (!*se) return 0;
    return path_match(pe + 1, se + 1);
}

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* every file under dir (relative to base), to depth (-1: any) */
static void walk(const char *base, const char *rel, int depth, Strs *out) {
    char *d = path_join(base, rel);
    DIR *dp = opendir(*d ? d : ".");
    free(d);
    if (!dp) return;
    struct dirent *e;
    while ((e = readdir(dp))) {
        if (e->d_name[0] == '.') continue;
        char *r = path_join(rel, e->d_name);
        char *a = path_join(base, r);
        struct stat st;
        if (stat(a, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (depth != 0) walk(base, r, depth < 0 ? -1 : depth - 1, out);
            } else spush(out, r);
        }
        free(a);
        free(r);
    }
    closedir(dp);
}

void glob_expand(const char *root, const char *pkg, Val *inc, Val *exc, Val *out) {
    char *base = path_join(root, pkg);
    Strs seen = {0};
    for (int i = 0; i < inc->n; i++) {
        if (inc->a[i]->t != V_STR) die("glob(): a pattern that is not a string");
        const char *pat = inc->a[i]->s;
        /* the fixed directory prefix, and how deep the rest may go */
        const char *w = strpbrk(pat, "*?");
        Strs files = {0};
        if (!w) {
            char *a = path_join(base, pat);
            struct stat st;
            if (stat(a, &st) == 0 && !S_ISDIR(st.st_mode)) spush(&files, pat);
            free(a);
        } else {
            const char *sl = w;
            while (sl > pat && sl[-1] != '/') sl--;
            char *pre = xstrndup(pat, (size_t)(sl > pat ? sl - pat - 1 : 0));
            int depth = 0;
            if (strstr(sl, "**")) depth = -1;
            else
                for (const char *c = sl; *c; c++) depth += *c == '/';
            walk(base, pre, depth, &files);
            free(pre);
        }
        qsort(files.v, (size_t)files.n, sizeof *files.v, cmp);
        for (int j = 0; j < files.n; j++) {
            const char *f = files.v[j];
            int keep = path_match(pat, f) && sfind(&seen, f) < 0;
            for (int k = 0; keep && exc && exc->t == V_LIST && k < exc->n; k++)
                if (exc->a[k]->t == V_STR && path_match(exc->a[k]->s, f)) keep = 0;
            if (keep) {
                spush(&seen, f);
                v_push(out, v_str(f));
            }
            free(files.v[j]);
        }
        free(files.v);
    }
    for (int i = 0; i < seen.n; i++) free(seen.v[i]);
    free(seen.v);
    free(base);
}
