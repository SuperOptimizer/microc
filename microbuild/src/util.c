#include "mb.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}
void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) die("out of memory");
    return p;
}
char *xstrdup(const char *s) { return xstrndup(s, strlen(s)); }
char *xstrndup(const char *s, size_t n) {
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}
char *fmt(const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(NULL, 0, f, ap);
    va_end(ap);
    char *p = xmalloc((size_t)n + 1);
    va_start(ap, f);
    vsnprintf(p, (size_t)n + 1, f, ap);
    va_end(ap);
    return p;
}
void bput(Buf *b, const void *p, size_t n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2;
        b->p = xrealloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = 0;
}
void bputs(Buf *b, const char *s) { bput(b, s, strlen(s)); }
void bputc(Buf *b, char c) { bput(b, &c, 1); }
void bprintf(Buf *b, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(NULL, 0, f, ap);
    va_end(ap);
    char *p = xmalloc((size_t)n + 1);
    va_start(ap, f);
    vsnprintf(p, (size_t)n + 1, f, ap);
    va_end(ap);
    bput(b, p, (size_t)n);
    free(p);
}
char *bstr(Buf *b) {
    if (!b->p) bput(b, "", 0);
    return b->p;
}
void die(const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    fputs("microbuild: ", stderr);
    vfprintf(stderr, f, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}
void warn(const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    fputs("microbuild: ", stderr);
    vfprintf(stderr, f, ap);
    fputc('\n', stderr);
    va_end(ap);
}
int readfile(const char *path, Buf *out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && out->cap < out->n + (size_t)st.st_size + 1) {
        out->cap = out->n + (size_t)st.st_size + 1;
        out->p = xrealloc(out->p, out->cap);
    }
    char tmp[65536];
    for (;;) {
        ssize_t r = read(fd, tmp, sizeof tmp);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) break;
        bput(out, tmp, (size_t)r);
    }
    close(fd);
    bstr(out);
    return 0;
}
static unsigned tmpseq;
int writefile_atomic(const char *path, const void *p, size_t n, int mode) {
    char *tmp = fmt("%s.mbtmp.%d.%u", path, (int)getpid(), tmpseq++);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode : 0644);
    if (fd < 0 && errno == ENOENT && mkdirs_for(path) == 0) fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode : 0644);
    if (fd < 0) {
        free(tmp);
        return -1;
    }
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            free(tmp);
            return -1;
        }
        c += w;
        n -= (size_t)w;
    }
    if (mode) fchmod(fd, (mode_t)mode);
    close(fd);
    int r = rename(tmp, path);
    if (r) unlink(tmp);
    free(tmp);
    return r;
}
int mkdirs(const char *dir) {
    if (!*dir) return 0;
    struct stat st;
    if (stat(dir, &st) == 0) return S_ISDIR(st.st_mode) ? 0 : -1;
    char *p = xstrdup(dir);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
    int r = mkdir(p, 0755);
    if (r && errno == EEXIST) r = 0;
    free(p);
    return r;
}
int mkdirs_for(const char *path) {
    char *d = path_dir(path);
    int r = mkdirs(d);
    free(d);
    return r;
}
char *path_join(const char *a, const char *b) {
    if (!*a || b[0] == '/') return xstrdup(b);
    if (!*b) return xstrdup(a);
    return fmt("%s%s%s", a, ends_with(a, "/") ? "" : "/", b);
}
char *path_dir(const char *p) {
    const char *s = strrchr(p, '/');
    if (!s) return xstrdup("");
    if (s == p) return xstrdup("/");
    return xstrndup(p, (size_t)(s - p));
}
char *path_norm(const char *p) {
    /* segments, dropping "." and resolving ".." against a previous real segment */
    int abs = p[0] == '/';
    Strs seg = {0};
    const char *s = p;
    while (*s) {
        while (*s == '/') s++;
        const char *e = s;
        while (*e && *e != '/') e++;
        if (e > s) {
            size_t n = (size_t)(e - s);
            if (n == 1 && s[0] == '.') {
            } else if (n == 2 && s[0] == '.' && s[1] == '.' && seg.n && strcmp(seg.v[seg.n - 1], "..")) {
                free(seg.v[--seg.n]);
            } else spush_own(&seg, xstrndup(s, n));
        }
        s = e;
    }
    Buf b = {0};
    if (abs) bputc(&b, '/');
    for (int i = 0; i < seg.n; i++) {
        if (i) bputc(&b, '/');
        bputs(&b, seg.v[i]);
        free(seg.v[i]);
    }
    free(seg.v);
    return bstr(&b);
}
int starts_with(const char *s, const char *pre) { return strncmp(s, pre, strlen(pre)) == 0; }
int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}
double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
void spush_own(Strs *s, char *x) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->v = xrealloc(s->v, (size_t)s->cap * sizeof *s->v);
    }
    s->v[s->n++] = x;
}
void spush(Strs *s, const char *x) { spush_own(s, xstrdup(x)); }
int sfind(const Strs *s, const char *x) {
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->v[i], x)) return i;
    return -1;
}
