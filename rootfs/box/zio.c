/* zio.c: see zio.h */
#include "zio.h"

typedef char zu64_is_64_bits[sizeof(zu64) == 8 ? 1 : -1];

const char *zfail_unlink;

void zfail(const char *msg)
{
    fflush(stdout);
    if (zfail_unlink)
        fprintf(stderr, "%s: %s: %s\n", prog, zfail_unlink, msg);
    else
        fprintf(stderr, "%s: %s\n", prog, msg);
    if (zfail_unlink)
        unlink(zfail_unlink);
    exit(1);
}

/* ---- input */

ZIn *zi_open(int fd)
{
    ZIn *z = xmalloc(sizeof *z);
    z->fd = fd;
    memset(z->buf, 0, ZBACK);
    z->pos = z->n = ZBACK;
    z->base = 0;
    z->left = 0;
    z->hidden = 0;
    z->bounded = z->eof = 0;
    return z;
}

int zi_fill(ZIn *z)
{
    long r;
    size_t want = ZBUF;
    if (z->pos < z->n)
        return 1;
    if (z->eof)
        return 0;
    if (z->bounded) {
        if (z->left == 0)
            return 0;
        if (z->left < want)
            want = (size_t)z->left;
    }
    memmove(z->buf, z->buf + z->n - ZBACK, ZBACK); /* the last bytes stay in front, for zi_unget */
    z->base += z->n - ZBACK;
    z->pos = z->n = ZBACK;
    do
        r = read(z->fd, z->buf + ZBACK, want);
    while (r < 0 && errno == EINTR);
    if (r < 0)
        die("read: %s", strerror(errno));
    if (r == 0) {
        z->eof = 1;
        return 0;
    }
    z->n = ZBACK + (size_t)r;
    if (z->bounded)
        z->left -= (zu64)r;
    return 1;
}

int zi_slow(ZIn *z)
{
    if (!zi_fill(z))
        return -1;
    return z->buf[z->pos++];
}

int zi_need(ZIn *z)
{
    int c = zi_byte(z);
    if (c < 0)
        zfail("unexpected end of data");
    return c;
}

size_t zi_read(ZIn *z, void *p, size_t n)
{
    size_t got = 0;
    while (got < n && zi_fill(z)) {
        size_t k = z->n - z->pos;
        if (k > n - got)
            k = n - got;
        memcpy((zu8 *)p + got, z->buf + z->pos, k);
        z->pos += k;
        got += k;
    }
    return got;
}

void zi_must(ZIn *z, void *p, size_t n)
{
    if (zi_read(z, p, n) != n)
        zfail("unexpected end of data");
}

void zi_unget(ZIn *z, size_t n)
{
    if (n > z->pos)
        die("zi_unget: %lu", (unsigned long)n);
    z->pos -= n;
}

zu64 zi_pos(ZIn *z)
{
    return z->base + z->pos - ZBACK;
}

void zi_bound(ZIn *z, zu64 n)
{
    size_t have = z->n - z->pos;
    z->bounded = 1;
    z->hidden = 0;
    if ((zu64)have > n) {
        z->hidden = z->n;
        z->n = z->pos + (size_t)n;
        z->left = 0;
    } else
        z->left = n - have;
}

void zi_seek(ZIn *z, zu64 off)
{
    if (lseek(z->fd, (off_t)off, SEEK_SET) < 0)
        die("seek: %s", strerror(errno));
    memset(z->buf, 0, ZBACK);
    z->pos = z->n = ZBACK;
    z->base = off;
    z->hidden = 0;
    z->bounded = z->eof = 0;
}

void zi_unbound(ZIn *z)
{
    if (z->hidden)
        z->n = z->hidden;
    z->hidden = 0;
    z->bounded = 0;
}

/* ---- output */

ZOut *zo_open(int fd)
{
    ZOut *z = xmalloc(sizeof *z);
    z->fd = fd;
    z->n = 0;
    z->total = 0;
    z->crc = 0;
    z->want_crc = 0;
    z->sum = 0;
    z->ctx = 0;
    return z;
}

void zo_flush(ZOut *z)
{
    size_t off = 0;
    if (z->want_crc)
        z->crc = zcrc32(z->crc, z->buf, z->n);
    if (z->sum)
        z->sum(z->ctx, z->buf, z->n);
    z->total += z->n;
    while (z->fd >= 0 && off < z->n) {
        long w = write(z->fd, z->buf + off, z->n - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            die("write: %s", strerror(errno));
        }
        off += (size_t)w;
    }
    z->n = 0;
}

void zo_slow(ZOut *z, int c)
{
    zo_flush(z);
    z->buf[z->n++] = (zu8)c;
}

void zo_write(ZOut *z, const void *p, size_t n)
{
    const zu8 *s = p;
    while (n) {
        size_t k = ZBUF - z->n;
        if (k > n)
            k = n;
        memcpy(z->buf + z->n, s, k);
        z->n += k;
        s += k;
        n -= k;
        if (z->n == ZBUF)
            zo_flush(z);
    }
}

void zo_le(ZOut *z, zu64 v, int bytes)
{
    while (bytes-- > 0) {
        zo_byte(z, v & 255);
        v >>= 8;
    }
}

/* ---- the window */

void zw_init(ZWin *w, size_t size, ZOut *out)
{
    w->buf = malloc(size);
    if (!w->buf)
        zfail("not enough memory for the window this data was compressed with");
    w->size = size;
    w->pos = w->flushed = 0;
    w->total = 0;
    w->out = out;
}

void zw_flush(ZWin *w)
{
    zo_write(w->out, w->buf + w->flushed, w->pos - w->flushed);
    if (w->pos == w->size)
        w->pos = 0;
    w->flushed = w->pos;
}

void zw_put(ZWin *w, const zu8 *p, size_t n)
{
    while (n) {
        size_t k = w->size - w->pos;
        if (k > n)
            k = n;
        memcpy(w->buf + w->pos, p, k);
        w->pos += k;
        w->total += k;
        p += k;
        n -= k;
        if (w->pos == w->size)
            zw_flush(w);
    }
}

void zw_copy(ZWin *w, size_t dist, size_t len)
{
    size_t src = w->pos >= dist ? w->pos - dist : w->pos + w->size - dist;
    w->total += len;
    while (len) {
        /* as far as neither end of the buffer is reached */
        size_t k = len, i;
        zu8 *d = w->buf + w->pos;
        const zu8 *s = w->buf + src;
        if (k > w->size - w->pos)
            k = w->size - w->pos;
        if (k > w->size - src)
            k = w->size - src;
        if (dist >= k)
            memcpy(d, s, k);
        else
            for (i = 0; i < k; i++)
                d[i] = s[i];
        w->pos += k;
        src += k;
        len -= k;
        if (src == w->size)
            src = 0;
        if (w->pos == w->size)
            zw_flush(w);
    }
}

void zw_free(ZWin *w)
{
    free(w->buf);
    w->buf = 0;
}

/* ---- CRC-32 */

zu32 zcrc32(zu32 crc, const zu8 *p, size_t n)
{
    static zu32 t[256];
    zu32 c = crc ^ 0xffffffffu;
    size_t i;
    if (!t[1]) {
        int k;
        for (i = 0; i < 256; i++) {
            zu32 v = (zu32)i;
            for (k = 0; k < 8; k++)
                v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1;
            t[i] = v;
        }
    }
    for (i = 0; i < n; i++)
        c = t[(c ^ p[i]) & 255] ^ (c >> 8);
    return c ^ 0xffffffffu;
}

/* ---- XXH64: zstd's checksum, and msync's */

#define P1 0x9e3779b185ebca87ul
#define P2 0xc2b2ae3d27d4eb4ful
#define P3 0x165667b19e3779f9ul
#define P4 0x85ebca77c2b2ae63ul
#define P5 0x27d4eb2f165667c5ul
#define ROL(x, r) (((x) << (r)) | ((x) >> (64 - (r))))

static zu64 le64(const zu8 *p)
{
    return (zu64)p[0] | (zu64)p[1] << 8 | (zu64)p[2] << 16 | (zu64)p[3] << 24 | (zu64)p[4] << 32 | (zu64)p[5] << 40 | (zu64)p[6] << 48 |
           (zu64)p[7] << 56;
}

static zu64 xround(zu64 acc, zu64 in)
{
    acc += in * P2;
    acc = ROL(acc, 31);
    return acc * P1;
}

void zxxh_init(ZXxh *x)
{
    x->v[0] = P1 + P2;
    x->v[1] = P2;
    x->v[2] = 0;
    x->v[3] = 0ul - P1;
    x->total = 0;
    x->n = 0;
}

void zxxh_update(void *ctx, const zu8 *p, size_t n)
{
    ZXxh *x = ctx;
    x->total += n;
    if (x->n) {
        size_t k = 32 - x->n;
        if (k > n)
            k = n;
        memcpy(x->mem + x->n, p, k);
        x->n += k;
        p += k;
        n -= k;
        if (x->n < 32)
            return;
        x->v[0] = xround(x->v[0], le64(x->mem));
        x->v[1] = xround(x->v[1], le64(x->mem + 8));
        x->v[2] = xround(x->v[2], le64(x->mem + 16));
        x->v[3] = xround(x->v[3], le64(x->mem + 24));
        x->n = 0;
    }
    while (n >= 32) {
        x->v[0] = xround(x->v[0], le64(p));
        x->v[1] = xround(x->v[1], le64(p + 8));
        x->v[2] = xround(x->v[2], le64(p + 16));
        x->v[3] = xround(x->v[3], le64(p + 24));
        p += 32;
        n -= 32;
    }
    memcpy(x->mem, p, n);
    x->n = n;
}

zu64 zxxh_final(ZXxh *x)
{
    zu64 h;
    const zu8 *p = x->mem, *e = x->mem + x->n;
    if (x->total >= 32) {
        h = ROL(x->v[0], 1) + ROL(x->v[1], 7) + ROL(x->v[2], 12) + ROL(x->v[3], 18);
        h = (h ^ xround(0, x->v[0])) * P1 + P4;
        h = (h ^ xround(0, x->v[1])) * P1 + P4;
        h = (h ^ xround(0, x->v[2])) * P1 + P4;
        h = (h ^ xround(0, x->v[3])) * P1 + P4;
    } else
        h = x->v[2] + P5;
    h += x->total;
    for (; p + 8 <= e; p += 8) {
        h ^= xround(0, le64(p));
        h = ROL(h, 27) * P1 + P4;
    }
    if (p + 4 <= e) {
        h ^= (le64(p) & 0xfffffffful) * P1;
        h = ROL(h, 23) * P2 + P3;
        p += 4;
    }
    for (; p < e; p++) {
        h ^= *p * P5;
        h = ROL(h, 11) * P1;
    }
    h ^= h >> 33;
    h *= P2;
    h ^= h >> 29;
    h *= P3;
    h ^= h >> 32;
    return h;
}

/* ---- the formats */

const ZCodec *zcodec_magic(const zu8 *p, size_t n)
{
    if (n >= 2 && p[0] == 0x1f && p[1] == 0x8b)
        return &gz_codec;
    if (n >= 3 && p[0] == 'B' && p[1] == 'Z' && p[2] == 'h')
        return &bz_codec;
    if (n >= 6 && !memcmp(p, "\3757zXZ\0", 6))
        return &xz_codec;
    if (n >= 4 && p[1] == 0xb5 && p[2] == 0x2f && p[3] == 0xfd && (p[0] == 0x28 || (p[0] & 0xf0) == 0x50))
        return &zst_codec;
    if (n >= 4 && (p[0] & 0xf0) == 0x50 && p[1] == 0x2a && p[2] == 0x4d && p[3] == 0x18)
        return &zst_codec; /* a skippable frame in front */
    return 0;
}

static int ends(const char *name, const char *suffix)
{
    size_t n = strlen(name), k = strlen(suffix);
    return n > k && !strcmp(name + n - k, suffix);
}

const ZCodec *zcodec_suffix(const char *name)
{
    if (ends(name, ".gz") || ends(name, ".tgz") || ends(name, ".taz"))
        return &gz_codec;
    if (ends(name, ".bz2") || ends(name, ".tbz2") || ends(name, ".tbz") || ends(name, ".tz2"))
        return &bz_codec;
    if (ends(name, ".xz") || ends(name, ".txz"))
        return &xz_codec;
    if (ends(name, ".zst") || ends(name, ".tzst"))
        return &zst_codec;
    return 0;
}

int zcodec_run(const ZCodec *c, int in, int out, int decompress, int level)
{
    ZIn *zi = zi_open(in);
    ZOut *zo = zo_open(out);
    if (decompress)
        c->dec(zi, zo);
    else
        c->enc(zi, zo, level);
    zo_flush(zo);
    free(zi);
    free(zo);
    return 0;
}

/* The name a file gets when it is decompressed: without the suffix, .tgz and the like as .tar; 0 if it has none of them */
static char *plain_name(const ZCodec *c, const char *name)
{
    static const char *const tars[] = { ".tgz", ".taz", ".tbz2", ".tbz", ".tz2", ".txz", ".tzst", 0 };
    size_t n = strlen(name);
    char *o = xmalloc(n + 5);
    int i;
    strcpy(o, name);
    if (ends(name, c->suffix)) {
        o[n - strlen(c->suffix)] = 0;
        return o;
    }
    for (i = 0; tars[i]; i++)
        if (ends(name, tars[i]) && zcodec_suffix(name) == c) {
            strcpy(o + n - strlen(tars[i]), ".tar");
            return o;
        }
    free(o);
    return 0;
}

/* gzip, zstd, xz, bzip2 and their other names: [-d] [-c] [-k] [-f] [-t] [-q] [-LEVEL] [-o FILE] [--rm] [FILE...]
   Without files, or for "-": standard input to standard output. A file is replaced by its other form (zstd keeps it
   unless --rm; -k keeps it); one that fails leaves nothing behind and the rest are still done. */
/* -l: what a compressed file holds, read from its headers and not by unpacking it. gzip: sizes from the trailer, as gzip -l prints
   them; zstd: its frames walked block by block, as zstd -l prints them. */
static void zl_human(unsigned long long v, char *num, size_t n, const char **suffix)
{
    double d = (double)v;
    int prec;
    *suffix = " B";
    if (v >= 1ULL << 30)
        d /= (double)(1ULL << 30), *suffix = " GiB";
    else if (v >= 1ULL << 20)
        d /= (double)(1ULL << 20), *suffix = " MiB";
    else if (v >= 1ULL << 10)
        d /= (double)(1ULL << 10), *suffix = " KiB";
    prec = d >= 100 || (double)(unsigned long long)d == d ? 0 : d >= 10 ? 1 : d > 1 ? 2 : 3;
    snprintf(num, n, "%.*f", prec, d);
}
static int zl_frames, zl_skips, zl_check, zl_files, zl_unknown;
static int zcodec_list(const ZCodec *c, const char *name, int fd, off_t fsize, int first, int verbose, unsigned long long *tc, unsigned long long *tu)
{
    unsigned char h[64];
    if (!strcmp(c->name, "gzip")) {
        unsigned char tr[8];
        unsigned long long usize, hdr = 10, crc;
        long n = pread(fd, h, 10, 0);
        char *plain, tm[32];
        size_t nl = strlen(name);
        double ratio;
        if (n != 10 || h[0] != 0x1f || h[1] != 0x8b || fsize < 18 || pread(fd, tr, 8, fsize - 8) != 8) {
            warn("%s: not in gzip format", name);
            return 1;
        }
        if (h[3] & 4) {
            unsigned char x[2];
            if (pread(fd, x, 2, (off_t)hdr) == 2)
                hdr += 2 + (x[0] | (unsigned)x[1] << 8);
        }
        for (n = 3; n <= 4; n++) /* the name, the comment */
            if (h[3] & (1 << n)) {
                unsigned char ch;
                while (pread(fd, &ch, 1, (off_t)hdr++) == 1 && ch) {}
            }
        if (h[3] & 2)
            hdr += 2;
        crc = tr[0] | (unsigned long long)tr[1] << 8 | (unsigned long long)tr[2] << 16 | (unsigned long long)tr[3] << 24;
        usize = tr[4] | (unsigned long long)tr[5] << 8 | (unsigned long long)tr[6] << 16 | (unsigned long long)tr[7] << 24;
        plain = xstrdup(name);
        if (nl > 3 && !strcmp(name + nl - 3, ".gz"))
            plain[nl - 3] = 0;
        else if (nl > 4 && !strcmp(name + nl - 4, ".tgz"))
            strcpy(plain + nl - 4, ".tar");
        ratio = usize ? 100.0 * (1.0 - (double)((unsigned long long)fsize - hdr - 8) / (double)usize) : 0.0;
        if (first)
            printf("%s%19s %19s  ratio uncompressed_name\n", verbose ? "method  crc     date  time  " : "", "compressed", "uncompressed");
        if (verbose) {
            time_t t = (time_t)(h[4] | (unsigned long)h[5] << 8 | (unsigned long)h[6] << 16 | (unsigned long)h[7] << 24);
            struct stat sb;
            if (!t && fstat(fd, &sb) == 0)
                t = sb.st_mtime;
            strftime(tm, sizeof tm, "%b %e %H:%M", localtime(&t));
            printf("defla %08llx %s ", crc, tm);
        }
        printf("%19llu %19llu %5.1f%% %s\n", (unsigned long long)fsize, usize, ratio, plain);
        *tc += (unsigned long long)fsize, *tu += usize;
        free(plain);
        return 0;
    }
    if (!strcmp(c->name, "zstd")) {
        off_t at = 0;
        int frames = 0, skips = 0, check = 0, known = 1;
        unsigned long long usize = 0;
        char cn[32], un[32];
        const char *cs, *us;
        while (at < fsize) {
            unsigned magic, fhd, fcs_flag, single, dict, fcs_len, k;
            unsigned long long fcs = 0;
            if (pread(fd, h, 18, at) < 5)
                goto bad;
            magic = h[0] | (unsigned)h[1] << 8 | (unsigned)h[2] << 16 | (unsigned)h[3] << 24;
            if ((magic & 0xfffffff0u) == 0x184d2a50u) {
                at += 8 + (off_t)(h[4] | (unsigned)h[5] << 8 | (unsigned)h[6] << 16 | (unsigned)h[7] << 24);
                skips++;
                continue;
            }
            if (magic != 0xfd2fb528u)
                goto bad;
            fhd = h[4];
            fcs_flag = fhd >> 6, single = fhd >> 5 & 1, dict = fhd & 3;
            fcs_len = fcs_flag == 0 ? single : fcs_flag == 1 ? 2 : fcs_flag == 2 ? 4 : 8;
            k = 5 + !single + (dict == 3 ? 4 : dict);
            if (fcs_len) {
                unsigned b;
                for (b = 0; b < fcs_len; b++)
                    fcs |= (unsigned long long)h[k + b] << (8 * b);
                if (fcs_len == 2)
                    fcs += 256;
                usize += fcs;
            } else
                known = 0;
            if (fhd & 4)
                check = 1;
            at += k + fcs_len;
            for (;;) {
                unsigned bh;
                if (pread(fd, h, 3, at) != 3)
                    goto bad;
                bh = h[0] | (unsigned)h[1] << 8 | (unsigned)h[2] << 16;
                at += 3 + ((bh >> 1 & 3) == 1 ? 1 : (off_t)(bh >> 3));
                if (bh & 1)
                    break;
            }
            if (fhd & 4)
                at += 4;
            frames++;
        }
        if (at != fsize)
            goto bad;
        zl_human((unsigned long long)fsize, cn, sizeof cn, &cs);
        zl_human(usize, un, sizeof un, &us);
        if (first)
            printf("Frames  Skips  Compressed  Uncompressed  Ratio  Check  Filename\n");
        if (known)
            printf("%6d  %5d  %6s%4s  %8s%4s  %5.3f  %5s  %s\n", frames, skips, cn, cs, un, us, fsize ? (double)usize / (double)fsize : 0.0, check ? "XXH64" : "None", name);
        else
            printf("%6d  %5d  %6s%4s  %12s  %5s  %5s  %s\n", frames, skips, cn, cs, "", "", check ? "XXH64" : "None", name);
        *tc += (unsigned long long)fsize, *tu += usize;
        zl_frames += frames, zl_skips += skips, zl_check |= check, zl_files++, zl_unknown |= !known;
        return 0;
    bad:
        if (first)
            printf("Frames  Skips  Compressed  Uncompressed  Ratio  Check  Filename\n");
        printf("File \"%s\" not compressed by zstd \n", name);
        return 1;
    }
    warn("-l is for gzip and zstd files");
    return 1;
}

int zcodec_main(const ZCodec *c, int argc, char **argv, int decompress, int tostdout)
{
    int i, keep = c->keep, rm = 0, force = 0, test = 0, level = c->level, st = 0, nfiles = 0, quiet = 0, list = 0, verbose = 0, nlisted = 0;
    unsigned long long tc = 0, tu = 0;
    const char *oname_given = 0;
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files);
    zl_frames = zl_skips = zl_check = zl_files = zl_unknown = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (a[0] != '-' || !a[1]) {
            files[nfiles++] = argv[i];
            continue;
        }
        if (a[1] == '-') {
            if (!a[2]) {
                for (i++; i < argc; i++)
                    files[nfiles++] = argv[i];
                break;
            }
            if (!strcmp(a, "--decompress") || !strcmp(a, "--uncompress"))
                decompress = 1;
            else if (!strcmp(a, "--compress"))
                decompress = 0;
            else if (!strcmp(a, "--stdout") || !strcmp(a, "--to-stdout"))
                tostdout = 1;
            else if (!strcmp(a, "--list"))
                list = 1;
            else if (!strcmp(a, "--keep"))
                keep = 1;
            else if (!strcmp(a, "--rm"))
                keep = 0, rm = 1;
            else if (!strcmp(a, "--force"))
                force = 1;
            else if (!strcmp(a, "--test"))
                test = decompress = 1;
            else if (!strcmp(a, "--fast"))
                level = 1;
            else if (!strcmp(a, "--best"))
                level = c->maxlevel < 9 ? c->maxlevel : 9;
            else if (!strcmp(a, "--quiet") || !strcmp(a, "--verbose") || !strcmp(a, "--ultra") || !strncmp(a, "--long", 6) ||
                     !strncmp(a, "--threads", 9) || !strcmp(a, "--extreme") || !strcmp(a, "--no-progress") ||
                     !strcmp(a, "--no-name") || !strncmp(a, "--check=", 8) || !strcmp(a, "--rsyncable"))
                quiet |= a[2] == 'q';
            else
                die("unknown option %s", a);
            continue;
        }
        for (p = a + 1; *p; p++) {
            if (*p == 'd')
                decompress = 1;
            else if (*p == 'z')
                decompress = 0;
            else if (*p == 'c')
                tostdout = 1;
            else if (*p == 'k')
                keep = 1;
            else if (*p == 'l')
                list = 1;
            else if (*p == 'f')
                force = 1;
            else if (*p == 't')
                test = decompress = 1;
            else if (*p == 'q')
                quiet = 1;
            else if (*p == 'v' || *p == 'e' || *p == 'n' || *p == 'N')
                verbose |= *p == 'v';
            else if (*p == 'T') { /* -T4, -T 4: threads; there is one */
                if (p[1])
                    break;
                i++;
                break;
            } else if (*p == 'o') {
                oname_given = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!oname_given)
                    die("-o needs a file");
                break;
            } else if (isdigit((unsigned char)*p)) {
                level = 0;
                while (isdigit((unsigned char)*p))
                    level = level * 10 + (*p++ - '0');
                p--;
                if (level > c->maxlevel)
                    level = c->maxlevel;
            } else
                die("unknown option -%c", *p);
        }
    }
    fflush(stdout);
    if (!nfiles)
        files[nfiles++] = "-";
    for (i = 0; i < nfiles; i++) {
        const char *name = files[i];
        char *oname = 0;
        int in = 0, out = 1, wst;
        struct stat sb;
        pid_t pid;
        if (strcmp(name, "-")) {
            in = open(name, O_RDONLY);
            if (in < 0 || fstat(in, &sb) < 0) {
                warn("%s: %s", name, strerror(errno));
                st = 1;
                continue;
            }
            if (list && !S_ISDIR(sb.st_mode)) {
                st |= zcodec_list(c, name, in, sb.st_size, nlisted++ == 0, verbose, &tc, &tu);
                close(in);
                if (i == nfiles - 1 && zl_files > 1 && !strcmp(c->name, "zstd")) {
                    char cn[32], un[32];
                    const char *cs, *us;
                    zl_human(tc, cn, sizeof cn, &cs);
                    zl_human(tu, un, sizeof un, &us);
                    printf("----------------------------------------------------------------- \n");
                    if (zl_unknown)
                        printf("%6d  %5d  %6s%4s  %12s  %5s  %5s  %d files\n", zl_frames, zl_skips, cn, cs, "", "", zl_check ? "XXH64" : "None", zl_files);
                    else
                        printf("%6d  %5d  %6s%4s  %8s%4s  %5.3f  %5s  %d files\n", zl_frames, zl_skips, cn, cs, un, us, tc ? (double)tu / (double)tc : 0.0,
                               zl_check ? "XXH64" : "None", zl_files);
                }
                if (i == nfiles - 1 && nlisted > 1 && !strcmp(c->name, "gzip"))
                    printf("%s%19llu %19llu %5.1f%% (totals)\n", verbose ? "                            " : "", tc, tu,
                           tu ? 100.0 * (1.0 - (double)tc / (double)tu) : 0.0);
                continue;
            }
            if (S_ISDIR(sb.st_mode)) {
                warn("%s: is a directory", name);
                st = 1;
                close(in);
                continue;
            }
        }
        if (test)
            out = -1;
        else if (oname_given && strcmp(oname_given, "-"))
            oname = xstrdup(oname_given);
        else if (in != 0 && !tostdout && !oname_given) {
            if (decompress) {
                oname = plain_name(c, name);
                if (!oname) {
                    if (!quiet)
                        warn("%s: unknown suffix (left as it is)", name);
                    st = 1;
                    close(in);
                    continue;
                }
            } else {
                if (ends(name, c->suffix) && !force) {
                    if (!quiet)
                        warn("%s: already has the suffix %s (left as it is)", name, c->suffix);
                    close(in);
                    continue;
                }
                oname = xmalloc(strlen(name) + strlen(c->suffix) + 1);
                sprintf(oname, "%s%s", name, c->suffix);
            }
        }
        if (oname) {
            out = open(oname, O_WRONLY | O_CREAT | (force ? O_TRUNC : O_EXCL), in ? (int)(sb.st_mode & 0777) : 0666);
            if (out < 0) {
                warn("%s: %s%s", oname, strerror(errno), errno == EEXIST ? " (-f to write over it)" : "");
                st = 1;
                if (in)
                    close(in);
                free(oname);
                continue;
            }
        }
        if (out == 1 && !decompress && !force && isatty(1))
            die("compressed data is not written to a terminal (-f to do it)");
        /* the work is a process of its own: bad data ends it, and this one clears up and goes on to the next file */
        pid = fork();
        if (pid < 0)
            die("fork: %s", strerror(errno));
        if (pid == 0) {
            zcodec_run(c, in, out, decompress, level);
            exit(0);
        }
        while (waitpid(pid, &wst, 0) < 0 && errno == EINTR)
            ;
        if (in)
            close(in);
        if (oname)
            close(out);
        if (!WIFEXITED(wst) || WEXITSTATUS(wst)) {
            st = 1;
            if (in)
                warn("%s: failed", name);
            if (oname)
                unlink(oname);
        } else if (oname && in) {
            struct timeval tv[2];
            tv[0].tv_sec = sb.st_atime;
            tv[0].tv_usec = 0;
            tv[1].tv_sec = sb.st_mtime;
            tv[1].tv_usec = 0;
            utimes(oname, tv);
            if (!keep && (!oname_given || rm)) /* (-o FILE keeps the source, unless --rm asks) */
                unlink(name);
        }
        free(oname);
    }
    free(files);
    return st;
}
