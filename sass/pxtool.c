/* pxtool.c - px.h from the command line.
 *   pxtool rt FILE...   parse each PTX file and write every body back: with white space and comments taken
 *                       out, the bodies must stand in the file as they were (the test that nothing is lost)
 *   pxtool ops FILE...  the opcodes of the files with their counts */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "px.h"

static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long sz;
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (char *)malloc((size_t)sz + 1);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) {
        free(b);
        b = 0;
    }
    fclose(f);
    if (b) {
        b[sz] = 0;
        *n = (size_t)sz;
    }
    return b;
}

/* s without white space and comments, in place; the new length */
static size_t strip(char *s, size_t n)
{
    size_t i = 0, o = 0;
    while (i < n) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && s[i] != '\n')
                i++;
        } else if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/'))
                i++;
            i += 2;
        } else if (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')
            i++;
        else
            s[o++] = s[i++];
    }
    s[o] = 0;
    return o;
}

static const char *find(const char *h, size_t hn, const char *nd, size_t nn)
{
    size_t i;
    if (nn > hn)
        return 0;
    for (i = 0; i + nn <= hn; i++)
        if (h[i] == nd[0] && !memcmp(h + i, nd, nn))
            return h + i;
    return 0;
}

struct cnt {
    const char *name;
    long n;
};
static struct cnt *cnts;
static int ncnt, capcnt;

static void count(const char *name)
{
    int i;
    for (i = 0; i < ncnt; i++)
        if (!strcmp(cnts[i].name, name)) {
            cnts[i].n++;
            return;
        }
    if (ncnt == capcnt) {
        capcnt = capcnt ? 2 * capcnt : 256;
        cnts = (struct cnt *)realloc(cnts, (size_t)capcnt * sizeof *cnts);
    }
    cnts[ncnt].name = strcpy((char *)malloc(strlen(name) + 1), name);
    cnts[ncnt++].n = 1;
}

static int cmpcnt(const void *a, const void *b)
{
    long d = ((const struct cnt *)b)->n - ((const struct cnt *)a)->n;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

int main(int argc, char **argv)
{
    int a, bad = 0, ops;
    long nfn = 0, nst = 0;
    if (argc < 3 || (strcmp(argv[1], "rt") && strcmp(argv[1], "ops"))) {
        fprintf(stderr, "usage: pxtool rt FILE... | ops FILE...\n");
        return 2;
    }
    ops = !strcmp(argv[1], "ops");
    for (a = 2; a < argc; a++) {
        size_t n, sn, cap = 1 << 16, len;
        char *text = slurp(argv[a], &n), *buf, line[PX_MAXLINE];
        const char *err, *at;
        struct px_module *m;
        int i, j;
        if (!text) {
            fprintf(stderr, "%s: cannot read\n", argv[a]);
            bad++;
            continue;
        }
        m = px_parse(text, n, &err);
        if (!m) {
            fprintf(stderr, "%s: %s\n", argv[a], err);
            bad++;
            free(text);
            continue;
        }
        sn = strip(text, n);
        at = text;
        buf = (char *)malloc(cap);
        for (i = 0; i < m->nfn; i++) {
            const struct px_func *f = &m->fn[i];
            if (!f->defined)
                continue;
            nfn++;
            len = 0;
            for (j = 0; j < f->nst; j++) {
                int k = px_print(f, &f->st[j], line);
                if (f->st[j].kind == PX_S_INSN) {
                    nst++;
                    if (ops)
                        count(f->st[j].name);
                }
                if (len + (size_t)k + 1 > cap) {
                    cap *= 2;
                    buf = (char *)realloc(buf, cap);
                }
                memcpy(buf + len, line, (size_t)k);
                len += (size_t)k;
            }
            if (ops)
                continue;
            len = strip(buf, len);
            {
                const char *hit = find(at, sn - (size_t)(at - text), buf, len);
                if (!hit) {
                    /* where it first differs from the body that begins after the function's name */
                    fprintf(stderr, "%s: %s: body not as written\n", argv[a], f->name);
                    {
                        size_t pl = len < 120 ? len : 120, k = 0;
                        const char *h = find(at, sn - (size_t)(at - text), buf, pl);
                        if (h) {
                            while (k < len && h[k] == buf[k])
                                k++;
                            fprintf(stderr, "  written: %.100s\n  read as: %.100s\n", h + (k > 30 ? k - 30 : 0), buf + (k > 30 ? k - 30 : 0));
                        }
                    }
                    bad++;
                } else
                    at = hit + len;
            }
        }
        free(buf);
        px_free(m);
        free(text);
    }
    if (ops) {
        int i;
        qsort(cnts, (size_t)ncnt, sizeof *cnts, cmpcnt);
        for (i = 0; i < ncnt; i++)
            printf("%8ld %s\n", cnts[i].n, cnts[i].name);
    }
    printf("%ld functions, %ld statements, %d bad\n", nfn, nst, bad);
    return bad != 0;
}
