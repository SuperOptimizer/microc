/* od [-A d|o|x|n] [-t TYPE]... [-j SKIP] [-N COUNT] [-w[BYTES]] [-v] [-bcdosxilfDFOX] [FILE...], as coreutils writes it:
   TYPE is c, a, or d / o / u / x with a size (1 2 4 8, or C S I L) and f with 4 / 8 (or F D); several letters in one TYPE are
   several types. Each type has its line under the same address; fields line up across the types (coreutils' widths). A line
   equal to the one before prints as "*" unless -v. (ufsm's test_wbench_stats reads floats with od -An -tf4.) */
#include "box.h"
#include <math.h>

typedef struct {
    char kind; /* c a d o u x f */
    int size, width, pad;
} OdType;

static int od_natural(char k, int s)
{
    static const int d[9] = {0, 5, 7, 0, 12, 0, 0, 0, 21}, u[9] = {0, 4, 6, 0, 11, 0, 0, 0, 21}, o[9] = {0, 4, 7, 0, 12, 0, 0, 0, 23};
    switch (k) {
    case 'c': case 'a': return 4;
    case 'd': return d[s];
    case 'u': return u[s];
    case 'o': return o[s];
    case 'x': return 2 * s + 1;
    default: return s == 4 ? 16 : 25;
    }
}

static int od_add(OdType *t, int n, const char *s)
{
    while (*s) {
        char k = *s++;
        int size = 0;
        if (k == 'z')
            continue;
        if (k == 'c' || k == 'a')
            size = 1;
        else if (strchr("doux", k)) {
            if (isdigit((unsigned char)*s))
                size = (int)strtol(s, (char **)&s, 10);
            else if (*s && strchr("CSIL", *s))
                size = *s == 'C' ? 1 : *s == 'S' ? 2 : *s == 'I' ? 4 : 8, s++;
            else
                size = 4;
        } else if (k == 'f') {
            if (isdigit((unsigned char)*s))
                size = (int)strtol(s, (char **)&s, 10);
            else if (*s && strchr("FDL", *s))
                size = *s == 'F' ? 4 : 8, s++;
            else
                size = 8;
            if (size != 4 && size != 8)
                die("invalid type size %d for f (4 or 8)", size);
        } else
            die("invalid type string '%c'", k);
        if (size != 1 && size != 2 && size != 4 && size != 8)
            die("invalid type size %d", size);
        if (n >= 16)
            die("too many types");
        t[n].kind = k;
        t[n].size = size;
        t[n].width = od_natural(k, size);
        t[n].pad = 0;
        n++;
    }
    return n;
}

static unsigned long long od_get(const unsigned char *p, int s)
{
    unsigned long long v = 0;
    int j;
    for (j = s - 1; j >= 0; j--)
        v = v << 8 | p[j];
    return v;
}

static void od_field(const OdType *t, const unsigned char *p, int w)
{
    static const char *const names[33] = {"nul", "soh", "stx", "etx", "eot", "enq", "ack", "bel", "bs", "ht", "nl", "vt", "ff", "cr",
                                          "so", "si", "dle", "dc1", "dc2", "dc3", "dc4", "nak", "syn", "etb", "can", "em", "sub",
                                          "esc", "fs", "gs", "rs", "us", "sp"};
    unsigned long long v = od_get(p, t->size);
    char b[64];
    switch (t->kind) {
    case 'c':
        if (v == 0) strcpy(b, "\\0");
        else if (v == '\a') strcpy(b, "\\a");
        else if (v == '\b') strcpy(b, "\\b");
        else if (v == '\f') strcpy(b, "\\f");
        else if (v == '\n') strcpy(b, "\\n");
        else if (v == '\r') strcpy(b, "\\r");
        else if (v == '\t') strcpy(b, "\\t");
        else if (v == '\v') strcpy(b, "\\v");
        else if (v >= 32 && v < 127) sprintf(b, "%c", (int)v);
        else sprintf(b, "%03llo", v);
        break;
    case 'a':
        v &= 0x7f;
        if (v <= 32) strcpy(b, names[v]);
        else if (v == 127) strcpy(b, "del");
        else sprintf(b, "%c", (int)v);
        break;
    case 'd': {
        long long s = t->size == 8 ? (long long)v : (long long)(v ^ (1ULL << (8 * t->size - 1))) - (long long)(1ULL << (8 * t->size - 1));
        sprintf(b, "%lld", s);
        break;
    }
    case 'u': sprintf(b, "%llu", v); break;
    case 'o': sprintf(b, "%0*llo", (8 * t->size + 2) / 3, v); break;
    case 'x': sprintf(b, "%0*llx", 2 * t->size, v); break;
    default: {
        double d;
        if (t->size == 4) {
            float f;
            unsigned u32 = (unsigned)v;
            memcpy(&f, &u32, 4);
            d = f;
        } else
            memcpy(&d, &v, 8);
        if (isnan(d))
            strcpy(b, "NaN");
        else if (isinf(d))
            strcpy(b, d < 0 ? "-inf" : "inf");
        else
            sprintf(b, t->size == 4 ? "%#.8g" : "%#.17g", d);
        break;
    }
    }
    printf("%*s", w, b);
}

int od_main(int argc, char **argv)
{
    OdType t[16];
    int nt = 0, i, k, addr = 'o', verbose = 0, nfiles = 0, fi = 0, star = 0, lw = 16, l, bw = 0, have_prev = 0;
    int big = 1;
    long long skip = 0, limit = -1, off = 0;
    unsigned char *line, *prev;
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files);
    FILE *f = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            files[nfiles++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            while (++i < argc)
                files[nfiles++] = argv[i];
            break;
        }
        if (!strncmp(a, "--format=", 9)) {
            nt = od_add(t, nt, a + 9);
            continue;
        }
        if (!strncmp(a, "--address-radix=", 16)) {
            addr = a[16];
            continue;
        }
        if (!strcmp(a, "--output-duplicates")) {
            verbose = 1;
            continue;
        }
        for (k = 1; a[k]; k++) {
            char c = a[k];
            const char *v;
            if (c == 'A' || c == 't' || c == 'j' || c == 'N' || (c == 'w')) {
                v = a[k + 1] ? a + k + 1 : c == 'w' ? 0 : i + 1 < argc ? argv[++i] : 0;
                if (!v && c != 'w')
                    die("option -%c needs an argument", c);
                if (c == 'A') {
                    addr = v[0];
                    if (!strchr("doxn", addr))
                        die("invalid address radix '%s'", v);
                } else if (c == 't')
                    nt = od_add(t, nt, v);
                else if (c == 'w')
                    lw = v ? atoi(v) : 32;
                else {
                    char *e;
                    long long n = strtoll(v, &e, 0);
                    if (*e == 'b') n *= 512;
                    else if (*e == 'k' || *e == 'K') n *= 1024;
                    else if (*e == 'm' || *e == 'M') n *= 1024 * 1024;
                    if (c == 'j') skip = n; else limit = n;
                }
                break;
            }
            switch (c) {
            case 'v': verbose = 1; break;
            case 'b': nt = od_add(t, nt, "o1"); break;
            case 'c': nt = od_add(t, nt, "c"); break;
            case 'a': nt = od_add(t, nt, "a"); break;
            case 'd': nt = od_add(t, nt, "u2"); break;
            case 'D': nt = od_add(t, nt, "u4"); break;
            case 'o': nt = od_add(t, nt, "o2"); break;
            case 'O': nt = od_add(t, nt, "o4"); break;
            case 's': nt = od_add(t, nt, "d2"); break;
            case 'i': nt = od_add(t, nt, "d4"); break;
            case 'l': nt = od_add(t, nt, "d8"); break;
            case 'x': nt = od_add(t, nt, "x2"); break;
            case 'X': nt = od_add(t, nt, "x4"); break;
            case 'f': nt = od_add(t, nt, "f4"); break;
            case 'F': nt = od_add(t, nt, "f8"); break;
            default: die("invalid option -- '%c'", c);
            }
        }
    }
    if (!nt)
        nt = od_add(t, nt, "o2");
    /* the line width must hold whole fields of every type; fields line up: every type's fields of one block (the largest
       size) take the same width, the widest type's */
    {
        big = 1;
        for (k = 0; k < nt; k++)
            if (t[k].size > big)
                big = t[k].size;
        if (lw < big || lw % big)
            lw = (lw / big + 1) * big;
        for (k = 0; k < nt; k++)
            if (t[k].width * (big / t[k].size) > bw)
                bw = t[k].width * (big / t[k].size);
        for (k = 0; k < nt; k++) {
            int per = big / t[k].size, room = bw - t[k].width * per;
            t[k].pad = room / per; /* (spread over the fields; the first ones take what is left) */
            t[k].width += t[k].pad;
            t[k].pad = room - t[k].pad * per;
        }
    }
    off = skip; /* (addresses count the skipped bytes, as coreutils) */
    if (limit >= 0)
        limit += skip;
    line = xmalloc((size_t)lw + 8);
    prev = xmalloc((size_t)lw + 8);
    for (;;) {
        int c;
        l = 0;
        while (l < lw && (limit < 0 || off + l < limit)) {
            if (!f) {
                if (nfiles ? fi >= nfiles : fi > 0)
                    break;
                f = !nfiles || !strcmp(files[fi], "-") ? stdin : fopen(files[fi], "rb");
                if (!f)
                    die("%s: %s", files[fi], strerror(errno));
                fi++;
            }
            if ((c = getc(f)) == EOF) {
                if (f != stdin)
                    fclose(f);
                f = 0;
                continue;
            }
            if (skip > 0) {
                skip--;
                continue;
            }
            line[l++] = (unsigned char)c;
        }
        if (!l)
            break;
        if (!verbose && have_prev && l == lw && !memcmp(line, prev, (size_t)l)) {
            if (!star)
                puts("*");
            star = 1;
            off += l;
            continue;
        }
        star = 0;
        memcpy(prev, line, (size_t)l);
        have_prev = 1;
        memset(line + l, 0, 8);
        for (k = 0; k < nt; k++) {
            int j;
            if (addr != 'n' && k)
                printf(addr == 'x' ? "      " : "       ");
            else if (addr != 'n')
                printf(addr == 'x' ? "%06llx" : addr == 'd' ? "%07lld" : "%07llo", off);
            for (j = 0; j < l; j += t[k].size) /* (what a block's fields cannot share evenly goes to its first) */
                od_field(&t[k], line + j, t[k].width + (j % big == 0 ? t[k].pad : 0));
            putchar('\n');
        }
        off += l;
    }
    if (addr != 'n')
        printf(addr == 'x' ? "%06llx\n" : addr == 'd' ? "%07lld\n" : "%07llo\n", off);
    free(line);
    free(prev);
    free(files);
    return 0;
}
