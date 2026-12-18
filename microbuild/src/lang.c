/* The build-file language: a loop-free subset of Starlark, evaluated as it is parsed.
     file  := stmt*
     stmt  := NAME '=' expr | expr
     expr  := sum ['if' sum 'else' expr]
     sum   := post (('+' | '%') post)*;  post := term ('[' i ']' | '[' [i] ':' [i] ']')*
     term  := STR | INT | NAME | NAME '(' args ')' | '[' exprs ']' | '{' (expr ':' expr),* '}' | '(' expr ')'
   Built-ins: glob(include, exclude=[]), select({platform: value, "default": value}), env(NAME, default),
   dir(path) (make's $(dir)), exists(path), words(string), cksum([files]), workspace(out="build"), and the rules (each a call with keyword arguments, `name` among them). */
#include "mb.h"
#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

Val *v_new(int t) {
    Val *v = xmalloc(sizeof *v);
    memset(v, 0, sizeof *v);
    v->t = t;
    return v;
}
Val *v_str(const char *s) {
    Val *v = v_new(V_STR);
    v->s = xstrdup(s);
    return v;
}
Val *v_list(void) { return v_new(V_LIST); }
void v_push(Val *l, Val *x) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->a = xrealloc(l->a, (size_t)l->cap * sizeof *l->a);
        if (l->t == V_DICT) l->k = xrealloc(l->k, (size_t)l->cap * sizeof *l->k);
    }
    l->a[l->n++] = x;
}
static void d_set(Val *d, Val *k, Val *v) {
    for (int i = 0; i < d->n; i++)
        if (d->k[i]->t == V_STR && k->t == V_STR && !strcmp(d->k[i]->s, k->s)) {
            d->a[i] = v;
            return;
        }
    v_push(d, v);
    d->k[d->n - 1] = k;
}
Val *v_get(Val *d, const char *key) {
    if (!d || d->t != V_DICT) return NULL;
    for (int i = 0; i < d->n; i++)
        if (d->k[i]->t == V_STR && !strcmp(d->k[i]->s, key)) return d->a[i];
    return NULL;
}

/* ---- lexer ---- */
enum { T_EOF, T_NAME, T_STR, T_INT, T_PUNCT };
typedef struct {
    Ws *w;
    const char *file, *pkg;
    const char *s, *p;
    int line;
    int tok;
    char *text;
    long long ival;
    int tline;
    Strs vn;
    Val **vv;
    int vcap;
} P;

[[noreturn]] static void perr(P *p, const char *m) { die("%s:%d: %s", p->file, p->tline, m); }

static void next(P *p) {
    for (;;) {
        while (*p->p && isspace((unsigned char)*p->p)) {
            if (*p->p == '\n') p->line++;
            p->p++;
        }
        if (*p->p == '#') {
            while (*p->p && *p->p != '\n') p->p++;
            continue;
        }
        break;
    }
    p->tline = p->line;
    free(p->text);
    p->text = NULL;
    const char *s = p->p;
    if (!*s) {
        p->tok = T_EOF;
        return;
    }
    if (isalpha((unsigned char)*s) || *s == '_') {
        while (isalnum((unsigned char)*p->p) || *p->p == '_') p->p++;
        p->tok = T_NAME;
        p->text = xstrndup(s, (size_t)(p->p - s));
        return;
    }
    if (isdigit((unsigned char)*s) || (*s == '-' && isdigit((unsigned char)s[1]))) {
        p->ival = strtoll(s, (char **)&p->p, 0);
        p->tok = T_INT;
        return;
    }
    if (*s == '"' || *s == '\'') {
        char q = *s;
        Buf b = {0};
        p->p++;
        while (*p->p != q) {
            if (!*p->p || *p->p == '\n') perr(p, "an unterminated string");
            char c = *p->p++;
            if (c == '\\') {
                c = *p->p++;
                c = c == 'n' ? '\n' : c == 't' ? '\t' : c == '0' ? '\0' : c;
            }
            bputc(&b, c);
        }
        p->p++;
        p->tok = T_STR;
        p->text = bstr(&b);
        return;
    }
    if (strchr("()[]{},:=+%", *s)) {
        p->p++;
        p->tok = T_PUNCT;
        p->text = xstrndup(s, 1);
        return;
    }
    perr(p, "an unexpected character");
}
static int is(P *p, const char *punct) { return p->tok == T_PUNCT && !strcmp(p->text, punct); }
static void expect(P *p, const char *punct) {
    if (!is(p, punct)) perr(p, fmt("expected '%s'", punct));
    next(p);
}

/* ---- variables ---- */
static Val *var_get(P *p, const char *n) {
    int i = sfind(&p->vn, n);
    return i < 0 ? NULL : p->vv[i];
}
static void var_set(P *p, const char *n, Val *v) {
    int i = sfind(&p->vn, n);
    if (i < 0) {
        spush(&p->vn, n);
        if (p->vn.n > p->vcap) {
            p->vcap = p->vn.cap;
            p->vv = xrealloc(p->vv, (size_t)p->vcap * sizeof *p->vv);
        }
        i = p->vn.n - 1;
    }
    p->vv[i] = v;
}

static const char *RULES[] = {"c_library", "objects", "c_binary", "c_binaries", "gen", "test", "filegroup", "alias", "copy", "install", "rootfs_image", "gpu_kernel", NULL};

static Val *expr(P *p);

static Val *add(P *p, Val *a, Val *b) {
    if (a->t == V_LIST && b->t == V_LIST) {
        Val *l = v_list();
        for (int i = 0; i < a->n; i++) v_push(l, a->a[i]);
        for (int i = 0; i < b->n; i++) v_push(l, b->a[i]);
        return l;
    }
    if (a->t == V_STR && b->t == V_STR) {
        Val *v = v_new(V_STR);
        v->s = fmt("%s%s", a->s, b->s);
        return v;
    }
    if (a->t == V_INT && b->t == V_INT) {
        Val *v = v_new(V_INT);
        v->i = a->i + b->i;
        return v;
    }
    if (a->t == V_DICT && b->t == V_DICT) {
        Val *d = v_new(V_DICT);
        for (int i = 0; i < a->n; i++) d_set(d, a->k[i], a->a[i]);
        for (int i = 0; i < b->n; i++) d_set(d, b->k[i], b->a[i]);
        return d;
    }
    perr(p, "'+' of mismatched types");
}
static Val *modulo(P *p, Val *a, Val *b) {
    if (a->t != V_STR) perr(p, "'%' needs a format string");
    Buf o = {0};
    int ai = 0;
    for (const char *s = a->s; *s; s++) {
        if (*s != '%') {
            bputc(&o, *s);
            continue;
        }
        s++;
        if (*s == '%') {
            bputc(&o, '%');
            continue;
        }
        if (*s != 's' && *s != 'd') perr(p, "only %s and %d are supported");
        Val *x = b->t == V_LIST ? (ai < b->n ? b->a[ai++] : NULL) : (ai++ ? NULL : b);
        if (!x) perr(p, "too few values for the format");
        if (x->t == V_STR) bputs(&o, x->s);
        else if (x->t == V_INT) bprintf(&o, "%lld", x->i);
        else perr(p, "%s of a non-string");
    }
    Val *v = v_new(V_STR);
    v->s = bstr(&o);
    return v;
}

static Val *call(P *p, const char *fn) {
    Val *pos = v_list(), *kw = v_new(V_DICT);
    expect(p, "(");
    while (!is(p, ")")) {
        if (p->tok == T_NAME) {
            /* NAME '=' expr is a keyword; else the name starts an expression */
            const char *save = p->p;
            int sl = p->line;
            char *n = xstrdup(p->text);
            next(p);
            if (is(p, "=")) {
                next(p);
                d_set(kw, v_str(n), expr(p));
                free(n);
                goto sep;
            }
            p->p = save;
            p->line = sl;
            free(p->text);
            p->text = n;
            p->tok = T_NAME;
        }
        v_push(pos, expr(p));
    sep:
        if (!is(p, ",")) break;
        next(p);
    }
    expect(p, ")");
    Ws *w = p->w;
    if (!strcmp(fn, "glob")) {
        Val *inc = pos->n > 0 ? pos->a[0] : v_get(kw, "include"), *exc = pos->n > 1 ? pos->a[1] : v_get(kw, "exclude");
        if (!inc || inc->t != V_LIST) perr(p, "glob() needs a list of patterns");
        Val *out = v_list();
        glob_expand(w->root, p->pkg, inc, exc, out);
        return out;
    }
    if (!strcmp(fn, "select")) {
        Val *d = pos->n ? pos->a[0] : NULL;
        if (!d || d->t != V_DICT) perr(p, "select() needs a dict");
        Val *v = v_get(d, w->platform);
        if (!v) v = v_get(d, "default");
        if (!v) perr(p, fmt("select(): no value for platform %s and no default", w->platform));
        return v;
    }
    if (!strcmp(fn, "env")) {
        if (!pos->n || pos->a[0]->t != V_STR) perr(p, "env() needs a name");
        const char *e = getenv(pos->a[0]->s);
        if (e) return v_str(e);
        if (pos->n > 1) return pos->a[1];
        perr(p, fmt("env(): %s is not set and has no default", pos->a[0]->s));
    }
    if (!strcmp(fn, "readfile")) { /* make's $(shell cat F): a file's contents, trailing whitespace trimmed; or the default */
        if (!pos->n || pos->a[0]->t != V_STR) perr(p, "readfile() needs a path");
        Buf b = {0};
        if (readfile(pos->a[0]->s, &b)) {
            free(b.p);
            if (pos->n > 1) return pos->a[1];
            perr(p, fmt("readfile(): no %s and no default", pos->a[0]->s));
        }
        while (b.n && (b.p[b.n - 1] == '\n' || b.p[b.n - 1] == ' ' || b.p[b.n - 1] == '\t' || b.p[b.n - 1] == '\r')) b.n--;
        Val *v = v_new(V_STR);
        v->s = xstrndup(b.p ? b.p : "", b.n);
        free(b.p);
        return v;
    }
    if (!strcmp(fn, "abspath")) { /* make's $(abspath): a path from the workspace root made absolute, lexically */
        if (!pos->n || pos->a[0]->t != V_STR) perr(p, "abspath() needs a string");
        if (pos->a[0]->s[0] == '/') return v_str(path_norm(pos->a[0]->s));
        char *j = path_join(w->root, pos->a[0]->s);
        Val *v = v_str(path_norm(j));
        free(j);
        return v;
    }
    if (!strcmp(fn, "dir")) { /* make's $(dir): "a/b/c" -> "a/b/", "c" -> "./" */
        if (!pos->n || pos->a[0]->t != V_STR) perr(p, "dir() needs a string");
        const char *sl = strrchr(pos->a[0]->s, '/');
        if (!sl) return v_str("./");
        Val *v = v_new(V_STR);
        v->s = xstrndup(pos->a[0]->s, (size_t)(sl - pos->a[0]->s) + 1);
        return v;
    }
    if (!strcmp(fn, "words")) { /* a string split on whitespace: flags from an environment variable */
        if (!pos->n || pos->a[0]->t != V_STR) perr(p, "words() needs a string");
        Val *l = v_list();
        for (char *c = pos->a[0]->s; *c;) {
            while (*c && isspace((unsigned char)*c)) c++;
            char *e = c;
            while (*e && !isspace((unsigned char)*e)) e++;
            if (e > c) v_push(l, v_str(xstrndup(c, (size_t)(e - c))));
            c = e;
        }
        return l;
    }
    if (!strcmp(fn, "cksum")) { /* POSIX cksum of the files' concatenation, as `cat FILES | cksum` (a string) */
        if (!pos->n || pos->a[0]->t != V_LIST) perr(p, "cksum() needs a list of files");
        static uint32_t tab[256];
        if (!tab[1])
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = i << 24;
                for (int k = 0; k < 8; k++) c = c & 0x80000000u ? (c << 1) ^ 0x04C11DB7u : c << 1;
                tab[i] = c;
            }
        uint32_t crc = 0;
        uint64_t len = 0;
        for (int i = 0; i < pos->a[0]->n; i++) {
            Val *f = pos->a[0]->a[i];
            if (f->t != V_STR) perr(p, "cksum(): a file that is not a string");
            char *rel = path_join(p->pkg, f->s), *a = path_join(w->root, rel);
            Buf b = {0};
            if (readfile(a, &b)) perr(p, fmt("cksum(): cannot read %s", rel));
            for (size_t j = 0; j < b.n; j++) crc = (crc << 8) ^ tab[(crc >> 24) ^ (uint8_t)b.p[j]];
            len += b.n;
            free(b.p);
            free(rel);
            free(a);
        }
        for (; len; len >>= 8) crc = (crc << 8) ^ tab[(crc >> 24) ^ (uint8_t)(len & 0xff)];
        Val *v = v_new(V_STR);
        v->s = fmt("%u", ~crc);
        return v;
    }
    if (!strcmp(fn, "exists")) {
        if (!pos->n || pos->a[0]->t != V_STR) perr(p, "exists() needs a path");
        char *a = path_join(w->root, pos->a[0]->s);
        Val *v = v_new(V_BOOL);
        v->i = access(a, F_OK) == 0;
        free(a);
        return v;
    }
    if (!strcmp(fn, "workspace")) {
        Val *o = v_get(kw, "out");
        if (o && o->t == V_STR) w->outdir = xstrdup(o->s);
        return v_new(V_NONE);
    }
    for (int i = 0; RULES[i]; i++)
        if (!strcmp(fn, RULES[i])) {
            Val *n = v_get(kw, "name");
            if (!n || n->t != V_STR) perr(p, fmt("%s() needs name = \"...\"", fn));
            if (pos->n) perr(p, "rules take keyword arguments only");
            for (int j = 0; j < w->nt; j++)
                if (!strcmp(w->t[j]->pkg, p->pkg) && !strcmp(w->t[j]->name, n->s)) perr(p, fmt("a second target named %s", n->s));
            Target *t = xmalloc(sizeof *t);
            memset(t, 0, sizeof *t);
            t->pkg = xstrdup(p->pkg);
            t->name = xstrdup(n->s);
            t->rule = xstrdup(fn);
            t->attrs = kw;
            t->where = fmt("%s:%d", p->file, p->tline);
            if (w->nt == w->capt) {
                w->capt = w->capt ? w->capt * 2 : 64;
                w->t = xrealloc(w->t, (size_t)w->capt * sizeof *w->t);
            }
            w->t[w->nt++] = t;
            return v_new(V_NONE);
        }
    perr(p, fmt("unknown function %s()", fn));
}

static Val *term(P *p) {
    if (p->tok == T_STR) {
        Val *v = v_str(p->text);
        next(p);
        return v;
    }
    if (p->tok == T_INT) {
        Val *v = v_new(V_INT);
        v->i = p->ival;
        next(p);
        return v;
    }
    if (p->tok == T_NAME) {
        char *n = xstrdup(p->text);
        next(p);
        if (is(p, "(")) {
            Val *v = call(p, n);
            free(n);
            return v;
        }
        Val *v;
        if (!strcmp(n, "True") || !strcmp(n, "False")) {
            v = v_new(V_BOOL);
            v->i = n[0] == 'T';
        } else if (!strcmp(n, "None")) v = v_new(V_NONE);
        else if (!(v = var_get(p, n))) perr(p, fmt("undefined: %s", n));
        free(n);
        return v;
    }
    if (is(p, "[")) {
        next(p);
        Val *l = v_list();
        while (!is(p, "]")) {
            v_push(l, expr(p));
            if (!is(p, ",")) break;
            next(p);
        }
        expect(p, "]");
        return l;
    }
    if (is(p, "{")) {
        next(p);
        Val *d = v_new(V_DICT);
        while (!is(p, "}")) {
            Val *k = expr(p);
            expect(p, ":");
            d_set(d, k, expr(p));
            if (!is(p, ",")) break;
            next(p);
        }
        expect(p, "}");
        return d;
    }
    if (is(p, "(")) {
        next(p);
        Val *v = expr(p);
        expect(p, ")");
        return v;
    }
    perr(p, "expected a value");
}
static int truthy(Val *v) {
    return v->t == V_BOOL || v->t == V_INT ? v->i != 0 : v->t == V_STR ? v->s[0] != 0 : v->t == V_LIST || v->t == V_DICT ? v->n > 0 : 0;
}
static Val *sum(P *p);
/* expr := sum ['if' sum 'else' expr]; both branches are evaluated (they have no effects but errors) */
static Val *expr(P *p) {
    Val *v = sum(p);
    if (p->tok == T_NAME && !strcmp(p->text, "if")) {
        next(p);
        Val *c = sum(p);
        if (p->tok != T_NAME || strcmp(p->text, "else")) perr(p, "expected 'else'");
        next(p);
        Val *e = expr(p);
        return truthy(c) ? v : e;
    }
    return v;
}
/* postfix := term ('[' INT ']' | '[' [INT] ':' [INT] ']')*: indexing and slicing of lists and strings */
static Val *postfix(P *p) {
    Val *v = term(p);
    while (is(p, "[")) {
        next(p);
        long long a = 0, b = LLONG_MAX;
        int slice = 0, has_a = 0;
        if (p->tok == T_INT) {
            a = p->ival;
            has_a = 1;
            next(p);
        }
        if (is(p, ":")) {
            slice = 1;
            next(p);
            if (p->tok == T_INT) {
                b = p->ival;
                next(p);
            }
        }
        expect(p, "]");
        if (!slice && !has_a) perr(p, "an index is needed");
        long long n = v->t == V_LIST ? v->n : v->t == V_STR ? (long long)strlen(v->s) : -1;
        if (n < 0) perr(p, "only lists and strings can be indexed");
        if (a < 0) a += n;
        if (b < 0) b += n;
        if (b > n) b = n;
        if (a < 0) a = 0;
        if (!slice) {
            if (a >= n) perr(p, "index out of range");
            if (v->t == V_LIST) v = v->a[a];
            else {
                char c[2] = {v->s[a], 0};
                v = v_str(c);
            }
            continue;
        }
        if (v->t == V_LIST) {
            Val *l = v_list();
            for (long long i = a; i < b; i++) v_push(l, v->a[i]);
            v = l;
        } else {
            Val *x = v_new(V_STR);
            x->s = a < b ? xstrndup(v->s + a, (size_t)(b - a)) : xstrdup("");
            v = x;
        }
    }
    return v;
}
static Val *sum(P *p) {
    Val *v = postfix(p);
    for (;;) {
        if (is(p, "+")) {
            next(p);
            v = add(p, v, postfix(p));
        } else if (is(p, "%")) {
            next(p);
            v = modulo(p, v, postfix(p));
        } else return v;
    }
}

void ws_load_pkg(Ws *w, const char *pkg) {
    if (sfind(&w->pkgs_loaded, pkg) >= 0) return;
    spush(&w->pkgs_loaded, pkg);
    char *rel = path_join(pkg, "BUILD");
    char *abs = path_join(w->root, rel);
    Buf b = {0};
    if (readfile(abs, &b)) die("no BUILD file in %s", *pkg ? pkg : "the workspace root");
    spush(&w->buildfiles, abs);
    P p = {.w = w, .file = rel, .pkg = pkg, .s = bstr(&b), .line = 1};
    p.p = p.s;
    next(&p);
    while (p.tok != T_EOF) {
        if (p.tok == T_NAME) {
            const char *save = p.p;
            int sl = p.line;
            char *n = xstrdup(p.text);
            next(&p);
            if (is(&p, "=")) {
                next(&p);
                var_set(&p, n, expr(&p));
                free(n);
                continue;
            }
            p.p = save;
            p.line = sl;
            free(p.text);
            p.text = n;
            p.tok = T_NAME;
        }
        expr(&p);
    }
    free(abs);
}

char *label_canon(const char *l, const char *from) {
    if (starts_with(l, "//")) {
        l += 2;
        const char *c = strchr(l, ':');
        if (c) return xstrdup(l);
        const char *s = strrchr(l, '/');
        return fmt("%s:%s", l, s ? s + 1 : l);
    }
    if (l[0] == ':') return fmt("%s%s", from, l);
    return fmt("%s:%s", from, l);
}
Target *ws_find(Ws *w, const char *label, const char *from) {
    char *c = label_canon(label, from);
    char *colon = strchr(c, ':');
    char *pkg = xstrndup(c, (size_t)(colon - c));
    ws_load_pkg(w, pkg);
    Target *r = NULL;
    for (int i = 0; i < w->nt; i++)
        if (!strcmp(w->t[i]->pkg, pkg) && !strcmp(w->t[i]->name, colon + 1)) r = w->t[i];
    free(pkg);
    free(c);
    return r;
}
