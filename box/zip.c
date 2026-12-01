/* unzip and zip: .zip archives. unzip takes members that are stored or deflated, with zip64 sizes and places, the Unix
   modes, symbolic links and times that Info-ZIP and others record, and checks every member's CRC and length. zip
   writes such an archive anew from files and directories (deflate, or stored with -0; zip64 where it is needed).
   Not here: encryption, the other methods (bzip2, LZMA, zstd in a zip), archives in several parts. */
#include "zio.h"

static zu64 rd(const zu8 *p, int n)
{
    zu64 v = 0;
    while (n-- > 0)
        v = v << 8 | p[n];
    return v;
}

static void pread_all(int fd, zu8 *p, size_t n, zu64 off)
{
    size_t got = 0;
    if (lseek(fd, (off_t)off, SEEK_SET) < 0)
        zfail("bad archive (a place outside the file)");
    while (got < n) {
        long r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            zfail("bad archive (it ends too early)");
        got += (size_t)r;
    }
}

/* a path that stays inside the directory it is unpacked in */
static const char *zip_safe(const char *name)
{
    const char *p;
    while (*name == '/')
        name++;
    for (p = name; *p; p++)
        if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || !p[2]) && (p == name || p[-1] == '/'))
            return 0;
    return name;
}

static void zip_parents(const char *path)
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

static long dos_time(unsigned d, unsigned t)
{
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = (int)(d >> 9) + 80;
    tm.tm_mon = (int)(d >> 5 & 15) - 1;
    tm.tm_mday = (int)(d & 31);
    tm.tm_hour = (int)(t >> 11);
    tm.tm_min = (int)(t >> 5 & 63);
    tm.tm_sec = (int)(t & 31) * 2;
    tm.tm_isdst = -1;
    return (long)mktime(&tm);
}

static int zip_wanted(const char *name, char **pats, int npats)
{
    int i;
    if (!npats)
        return 1;
    for (i = 0; i < npats; i++)
        if (!fnmatch(pats[i], name, 0))
            return 1;
    return 0;
}

/* unzip [-l] [-t] [-q] [-o|-n] [-d DIR] FILE.zip [MEMBER...]: unpack (list, test) the archive, or the members named
   (patterns as the shell's). Files that are there are written over (-n: left alone). */
int unzip_main(int argc, char **argv)
{
    int i, list = 0, test = 0, quiet = 0, never = 0, st = 0, fd, npats = 0;
    const char *file = 0, *dir = 0;
    char **pats = xmalloc((size_t)(argc + 1) * sizeof *pats);
    zu8 *tail, e[46], *var = 0;
    size_t tn, k, varcap = 0;
    struct stat sb;
    zu64 size, nent, cdoff, cdsize, at, total = 0, shown = 0;
    long eo;
    ZIn *in;
    ZOut *out;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (a[0] != '-' || !a[1]) {
            if (!file)
                file = a;
            else
                pats[npats++] = argv[i];
            continue;
        }
        for (p = a + 1; *p; p++) {
            if (*p == 'l' || *p == 'v')
                list = 1;
            else if (*p == 't')
                test = 1;
            else if (*p == 'q')
                quiet++;
            else if (*p == 'o')
                never = 0;
            else if (*p == 'n')
                never = 1;
            else if (*p == 'd') {
                dir = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!dir)
                    die("-d needs a directory");
                break;
            } else
                die("unknown option -%c", *p);
        }
    }
    if (!file)
        die("usage: unzip [-l] [-t] [-q] [-o|-n] [-d DIR] FILE.zip [MEMBER...]");
    fd = open(file, O_RDONLY);
    if (fd < 0 || fstat(fd, &sb) < 0)
        die("%s: %s", file, strerror(errno));
    in = zi_open(open(file, O_RDONLY));
    size = (zu64)sb.st_size;
    /* the record at the end says where the directory is */
    tn = size < 65557 + 20 ? (size_t)size : 65557 + 20;
    tail = xmalloc(tn + 1);
    pread_all(fd, tail, tn, size - tn);
    for (eo = (long)tn - 22; eo >= 0; eo--)
        if (tail[eo] == 'P' && tail[eo + 1] == 'K' && tail[eo + 2] == 5 && tail[eo + 3] == 6 &&
            (size_t)eo + 22 + rd(tail + eo + 20, 2) <= tn)
            break;
    if (eo < 0)
        zfail("not a zip archive (no directory at its end)");
    if (rd(tail + eo + 4, 2) != 0 && rd(tail + eo + 4, 2) != 0xffff)
        zfail("an archive in several parts: not supported");
    nent = rd(tail + eo + 10, 2);
    cdsize = rd(tail + eo + 12, 4);
    cdoff = rd(tail + eo + 16, 4);
    if (eo >= 20 && !memcmp(tail + eo - 20, "PK\6\7", 4)) { /* zip64: the real numbers are in a record of their own */
        zu8 z[56];
        pread_all(fd, z, 56, rd(tail + eo - 20 + 8, 8));
        if (memcmp(z, "PK\6\6", 4))
            zfail("bad archive (the zip64 record)");
        nent = rd(z + 32, 8);
        cdsize = rd(z + 40, 8);
        cdoff = rd(z + 48, 8);
    }
    if (cdoff > size || cdsize > size - cdoff)
        zfail("bad archive (the directory is not inside the file)");
    if (dir) {
        if (!list && !test)
            mkdir(dir, 0777);
        if (chdir(dir) < 0 && !list && !test)
            die("%s: %s", dir, strerror(errno));
    }
    out = zo_open(-1);
    out->want_crc = 1;
    if (list)
        printf("   Length  Date       Time   Name\n---------  ---------- -----  ----\n");
    at = cdoff;
    for (; nent > 0; nent--) {
        unsigned flags, method, nlen, xlen, clen, mode, host;
        zu64 csize, usize, lho;
        zu32 crc;
        long mtime;
        char *name;
        const char *to;
        zu8 lh[30];
        int isdir, islink, ofd = -1;
        if (at + 46 > cdoff + cdsize)
            zfail("bad archive (the directory is cut short)");
        pread_all(fd, e, 46, at);
        if (memcmp(e, "PK\1\2", 4))
            zfail("bad archive (the directory)");
        host = e[5];
        flags = (unsigned)rd(e + 8, 2);
        method = (unsigned)rd(e + 10, 2);
        mtime = dos_time((unsigned)rd(e + 14, 2), (unsigned)rd(e + 12, 2));
        crc = (zu32)rd(e + 16, 4);
        csize = rd(e + 20, 4);
        usize = rd(e + 24, 4);
        nlen = (unsigned)rd(e + 28, 2);
        xlen = (unsigned)rd(e + 30, 2);
        clen = (unsigned)rd(e + 32, 2);
        mode = (unsigned)(rd(e + 38, 4) >> 16);
        lho = rd(e + 42, 4);
        if (at + 46 + nlen + xlen + clen > cdoff + cdsize)
            zfail("bad archive (the directory is cut short)");
        if ((size_t)nlen + xlen + 1 > varcap) {
            varcap = (size_t)nlen + xlen + 1;
            var = xrealloc(var, varcap);
        }
        pread_all(fd, var, (size_t)nlen + xlen, at + 46);
        at += 46 + nlen + xlen + clen;
        name = xstrndup((const char *)var, nlen);
        if (strlen(name) != nlen)
            zfail("bad archive (a name with a NUL in it)");
        /* the extra fields: zip64's numbers, and the time in seconds since 1970 */
        for (k = 0; k + 4 <= xlen;) {
            const zu8 *x = var + nlen + k;
            unsigned id = (unsigned)rd(x, 2), len = (unsigned)rd(x + 2, 2);
            size_t o = 4;
            if (k + 4 + len > xlen)
                break;
            if (id == 1) {
                if (usize == 0xffffffffu && o + 8 <= 4 + len) {
                    usize = rd(x + o, 8);
                    o += 8;
                }
                if (csize == 0xffffffffu && o + 8 <= 4 + len) {
                    csize = rd(x + o, 8);
                    o += 8;
                }
                if (lho == 0xffffffffu && o + 8 <= 4 + len)
                    lho = rd(x + o, 8);
            } else if (id == 0x5455 && len >= 5 && (x[4] & 1))
                mtime = (long)(int)rd(x + 5, 4);
            k += 4 + len;
        }
        isdir = nlen && name[nlen - 1] == '/';
        islink = host == 3 && (mode & 0170000) == 0120000;
        if (!zip_wanted(name, pats, npats)) {
            free(name);
            continue;
        }
        shown++;
        total += usize;
        if (list) {
            char when[32];
            time_t t = (time_t)mtime;
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&t));
            printf("%9lu  %s  %s\n", (unsigned long)usize, when, name);
            free(name);
            continue;
        }
        to = zip_safe(name);
        if (!to || !*to) {
            if (to == 0) {
                warn("%s: a path with .. (not unpacked)", name);
                st = 1;
            }
            free(name);
            continue;
        }
        if (flags & 1) {
            warn("%s: encrypted (not unpacked)", name);
            st = 1;
            free(name);
            continue;
        }
        if (method != 0 && method != 8) {
            warn("%s: compressed by method %u, which is not deflate (not unpacked)", name, method);
            st = 1;
            free(name);
            continue;
        }
        if (isdir) {
            if (!test) {
                zip_parents(to);
                if (mkdir(to, 0777) < 0 && errno != EEXIST) {
                    warn("%s: %s", to, strerror(errno));
                    st = 1;
                } else if (host == 3 && (mode & 0777))
                    chmod(to, (mode_t)(mode & 0777));
            }
            free(name);
            continue;
        }
        /* the member itself: its own header, then the data */
        pread_all(fd, lh, 30, lho);
        if (memcmp(lh, "PK\3\4", 4))
            zfail("bad archive (a member is not where the directory says)");
        zi_seek(in, lho + 30 + rd(lh + 26, 2) + rd(lh + 28, 2));
        zi_bound(in, csize);
        if (islink) {
            char *target;
            if (usize > 4096 || method != 0)
                zfail("bad archive (a symbolic link)");
            target = xmalloc((size_t)usize + 1);
            zi_must(in, target, (size_t)usize);
            target[usize] = 0;
            if (zcrc32(0, (const zu8 *)target, (size_t)usize) != crc)
                zfail("crc error: the archive is damaged");
            if (!test) {
                zip_parents(to);
                unlink(to);
                if (symlink(target, to) < 0) {
                    warn("%s: %s", to, strerror(errno));
                    st = 1;
                }
            }
            free(target);
            zi_unbound(in);
            if (!quiet && !test)
                printf("    linking: %s\n", name);
            free(name);
            continue;
        }
        if (!test) {
            struct stat ex;
            if (never && lstat(to, &ex) == 0) {
                zi_unbound(in);
                free(name);
                continue;
            }
            zip_parents(to);
            unlink(to);
            ofd = open(to, O_WRONLY | O_CREAT | O_TRUNC, host == 3 && (mode & 0777) ? (int)(mode & 0777) : 0666);
            if (ofd < 0) {
                warn("%s: %s", to, strerror(errno));
                st = 1;
                zi_unbound(in);
                free(name);
                continue;
            }
            zfail_unlink = to;
        }
        if (!quiet && !test)
            printf("  %s: %s\n", method ? "inflating" : "extracting", name);
        out->fd = ofd;
        out->crc = 0;
        out->total = 0;
        if (method == 8)
            box_inflate(in, out);
        else {
            zu8 buf[16384];
            size_t n;
            while ((n = zi_read(in, buf, sizeof buf)) > 0)
                zo_write(out, buf, n);
        }
        zo_flush(out);
        if (zi_byte(in) >= 0)
            zfail("bad archive (a member's data is longer than it says)");
        zi_unbound(in);
        if (out->total != usize)
            zfail("length error: the archive is damaged");
        if (out->crc != crc)
            zfail("crc error: the archive is damaged");
        zfail_unlink = 0;
        if (ofd >= 0) {
            struct timeval tv[2];
            close(ofd);
            if (host == 3 && (mode & 0777))
                chmod(to, (mode_t)(mode & 0777));
            tv[0].tv_sec = tv[1].tv_sec = mtime;
            tv[0].tv_usec = tv[1].tv_usec = 0;
            utimes(to, tv);
        }
        free(name);
    }
    if (list)
        printf("---------                    -------\n%9lu                    %lu file%s\n", (unsigned long)total, (unsigned long)shown,
               shown == 1 ? "" : "s");
    else if (test && !quiet)
        printf("No errors detected in %s (%lu member%s)\n", file, (unsigned long)shown, shown == 1 ? "" : "s");
    if (npats && !shown) {
        warn("no member matches");
        st = 1;
    }
    return st;
}

/* ---- zip */

typedef struct Zent {
    char *name;
    zu64 usize, csize, off;
    zu32 crc, mode;
    long mtime;
    int method;
} Zent;

static Zent *zents;
static size_t nzents, capzents;
static int zip_level, zip_quiet, zip_err;
static ZOut *zip_out;

static void dos_of(long t, unsigned *d, unsigned *tm_)
{
    time_t tt = (time_t)t;
    struct tm *tm = localtime(&tt);
    if (tm->tm_year < 80) {
        *d = 1 << 5 | 1;
        *tm_ = 0;
        return;
    }
    *d = (unsigned)((tm->tm_year - 80) << 9 | (tm->tm_mon + 1) << 5 | tm->tm_mday);
    *tm_ = (unsigned)(tm->tm_hour << 11 | tm->tm_min << 5 | tm->tm_sec / 2);
}

/* a member's header as it stands before the member (central 0) or in the directory (central 1) */
static void zip_header(const Zent *z, int central)
{
    ZOut *o = zip_out;
    unsigned d, t;
    int big_sizes = z->usize >= 0xffffffffu || z->csize >= 0xffffffffu, big_off = central && z->off >= 0xffffffffu;
    size_t nlen = strlen(z->name), xlen = 9;
    dos_of(z->mtime, &d, &t);
    if (!central && big_sizes)
        xlen += 20;
    if (central && (big_sizes || big_off))
        xlen += 4 + (big_sizes ? 16 : 0) + (big_off ? 8 : 0);
    zo_write(o, central ? "PK\1\2" : "PK\3\4", 4);
    if (central)
        zo_le(o, 3 << 8 | 63, 2); /* made on Unix */
    zo_le(o, big_sizes || big_off ? 45 : 20, 2);
    zo_le(o, 1 << 11, 2); /* the names are UTF-8 */
    zo_le(o, (zu64)z->method, 2);
    zo_le(o, t, 2);
    zo_le(o, d, 2);
    zo_le(o, z->crc, 4);
    zo_le(o, big_sizes ? 0xffffffffu : z->csize, 4);
    zo_le(o, big_sizes ? 0xffffffffu : z->usize, 4);
    zo_le(o, nlen, 2);
    zo_le(o, xlen, 2);
    if (central) {
        zo_le(o, 0, 2);
        zo_le(o, 0, 2);
        zo_le(o, 0, 2);
        zo_le(o, (zu64)z->mode << 16 | (S_ISDIR(z->mode) ? 0x10 : 0), 4);
        zo_le(o, big_off ? 0xffffffffu : z->off, 4);
    }
    zo_write(o, z->name, nlen);
    zo_le(o, 0x5455, 2); /* the time, in seconds */
    zo_le(o, 5, 2);
    zo_byte(o, 1);
    zo_le(o, (zu64)z->mtime & 0xffffffffu, 4);
    if (xlen > 9) {
        zo_le(o, 1, 2);
        zo_le(o, xlen - 13, 2);
        if (big_sizes) {
            zo_le(o, z->usize, 8);
            zo_le(o, z->csize, 8);
        }
        if (big_off)
            zo_le(o, z->off, 8);
    }
}

static void zip_add(const char *path, int recurse)
{
    struct stat sb;
    Zent z;
    const char *name = path;
    ZOut *o = zip_out;
    if (lstat(path, &sb) < 0) {
        warn("%s: %s", path, strerror(errno));
        zip_err = 1;
        return;
    }
    while (name[0] == '/')
        name++;
    while (name[0] == '.' && name[1] == '/')
        name += 2;
    memset(&z, 0, sizeof z);
    z.mode = (zu32)sb.st_mode;
    z.mtime = (long)sb.st_mtime;
    zo_flush(o);
    z.off = o->total;
    if (S_ISDIR(sb.st_mode)) {
        DIR *d;
        struct dirent *de;
        char **names = 0;
        size_t nn = 0, cap = 0, i, n = strlen(name);
        if (n && strcmp(name, ".")) {
            z.name = xmalloc(n + 2);
            sprintf(z.name, "%s%s", name, name[n - 1] == '/' ? "" : "/");
        }
        if (!recurse && z.name) {
            ; /* the directory alone */
        } else if (!(d = opendir(path))) {
            warn("%s: %s", path, strerror(errno));
            zip_err = 1;
        } else {
            while ((de = readdir(d)) != 0) {
                Buf b;
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                memset(&b, 0, sizeof b);
                bputs(&b, path);
                if (b.n && b.s[b.n - 1] != '/')
                    bputc(&b, '/');
                bputs(&b, de->d_name);
                if (nn == cap) {
                    cap = cap * 2 + 32;
                    names = xrealloc(names, cap * sizeof *names);
                }
                names[nn++] = bstr(&b);
            }
            closedir(d);
            if (z.name) {
                if (!zip_quiet)
                    printf("  adding: %s\n", z.name);
                zip_header(&z, 0);
                if (nzents == capzents) {
                    capzents = capzents * 2 + 64;
                    zents = xrealloc(zents, capzents * sizeof *zents);
                }
                zents[nzents++] = z;
                z.name = 0;
            }
            for (i = 0; i < nn; i++) {
                zip_add(names[i], recurse);
                free(names[i]);
            }
            free(names);
            return;
        }
        if (!z.name)
            return;
        if (!zip_quiet)
            printf("  adding: %s\n", z.name);
        zip_header(&z, 0);
    } else if (S_ISLNK(sb.st_mode)) {
        char target[4096];
        long n = readlink(path, target, sizeof target);
        if (n < 0) {
            warn("%s: %s", path, strerror(errno));
            zip_err = 1;
            return;
        }
        z.name = xstrdup(name);
        z.usize = z.csize = (zu64)n;
        z.crc = zcrc32(0, (const zu8 *)target, (size_t)n);
        if (!zip_quiet)
            printf("  adding: %s (link)\n", z.name);
        zip_header(&z, 0);
        zo_write(o, target, (size_t)n);
    } else if (S_ISREG(sb.st_mode)) {
        int fd = open(path, O_RDONLY);
        ZIn *in;
        zu64 data;
        zu8 fix[12];
        size_t k;
        if (fd < 0) {
            warn("%s: %s", path, strerror(errno));
            zip_err = 1;
            return;
        }
        z.name = xstrdup(name);
        z.method = zip_level && sb.st_size ? 8 : 0;
        /* the header goes out with the sizes the file has now (which decide whether they need zip64's room), and is
           put right when the data has been written */
        z.usize = z.csize = (zu64)sb.st_size;
        zip_header(&z, 0);
        zo_flush(o);
        data = o->total;
        in = zi_open(fd);
        if (z.method)
            box_deflate(in, o, zip_level, &z.crc, &z.usize);
        else {
            zu8 buf[16384];
            size_t n;
            z.usize = 0;
            while ((n = zi_read(in, buf, sizeof buf)) > 0) {
                z.crc = zcrc32(z.crc, buf, n);
                zo_write(o, buf, n);
                z.usize += n;
            }
        }
        zo_flush(o);
        z.csize = o->total - data;
        free(in);
        close(fd);
        if (((zu64)sb.st_size >= 0xffffffffu) != (z.usize >= 0xffffffffu || z.csize >= 0xffffffffu))
            die("%s: changed size across 4 GB while it was read", path);
        for (k = 0; k < 4; k++)
            fix[k] = (zu8)(z.crc >> (8 * k));
        if (z.usize >= 0xffffffffu || z.csize >= 0xffffffffu) {
            zu8 big[16];
            for (k = 0; k < 8; k++) {
                big[k] = (zu8)(z.usize >> (8 * k));
                big[8 + k] = (zu8)(z.csize >> (8 * k));
            }
            /* (behind the name: the time's 9 bytes, then zip64's 4 of header) */
            if (pwrite(o->fd, fix, 4, (off_t)(z.off + 14)) != 4 || pwrite(o->fd, big, 16, (off_t)(z.off + 30 + strlen(z.name) + 13)) != 16)
                die("write: %s", strerror(errno));
        } else {
            for (k = 0; k < 4; k++) {
                fix[4 + k] = (zu8)(z.csize >> (8 * k));
                fix[8 + k] = (zu8)(z.usize >> (8 * k));
            }
            if (pwrite(o->fd, fix, 12, (off_t)(z.off + 14)) != 12)
                die("write: %s", strerror(errno));
        }
        if (!zip_quiet)
            printf("  adding: %s (%s %lu%%)\n", z.name, z.method ? "deflated" : "stored",
                   z.usize ? (unsigned long)(100 - z.csize * 100 / z.usize) : 0ul);
    } else {
        warn("%s: not a file, directory or symbolic link (left out)", path);
        return;
    }
    if (nzents == capzents) {
        capzents = capzents * 2 + 64;
        zents = xrealloc(zents, capzents * sizeof *zents);
    }
    zents[nzents++] = z;
}

/* zip [-r] [-q] [-0..-9] FILE.zip PATH...: write the archive anew (one that is there is replaced, not added to) */
int zip_main(int argc, char **argv)
{
    int i, recurse = 0, fd, npaths = 0;
    const char *file = 0;
    char **paths = xmalloc((size_t)(argc + 1) * sizeof *paths);
    zu64 cdoff, cdsize;
    size_t k;
    ZOut *o;
    zip_level = 6;
    zip_quiet = zip_err = 0;
    nzents = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (a[0] != '-' || !a[1]) {
            if (!file)
                file = a;
            else
                paths[npaths++] = argv[i];
            continue;
        }
        for (p = a + 1; *p; p++) {
            if (*p == 'r')
                recurse = 1;
            else if (*p == 'q')
                zip_quiet = 1;
            else if (isdigit((unsigned char)*p))
                zip_level = *p - '0';
            else if (*p != 'y' && *p != 'X' && *p != 'D')
                die("unknown option -%c", *p);
        }
    }
    if (!file || !npaths)
        die("usage: zip [-r] [-q] [-0..-9] FILE.zip PATH...");
    fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        die("%s: %s", file, strerror(errno));
    o = zip_out = zo_open(fd);
    for (i = 0; i < npaths; i++)
        zip_add(paths[i], recurse);
    zo_flush(o);
    cdoff = o->total;
    for (k = 0; k < nzents; k++)
        zip_header(&zents[k], 1);
    zo_flush(o);
    cdsize = o->total - cdoff;
    if (nzents >= 0xffff || cdoff >= 0xffffffffu || cdsize >= 0xffffffffu) {
        zo_write(o, "PK\6\6", 4);
        zo_le(o, 44, 8);
        zo_le(o, 3 << 8 | 63, 2);
        zo_le(o, 45, 2);
        zo_le(o, 0, 4);
        zo_le(o, 0, 4);
        zo_le(o, nzents, 8);
        zo_le(o, nzents, 8);
        zo_le(o, cdsize, 8);
        zo_le(o, cdoff, 8);
        zo_write(o, "PK\6\7", 4);
        zo_le(o, 0, 4);
        zo_le(o, cdoff + cdsize, 8);
        zo_le(o, 1, 4);
    }
    zo_write(o, "PK\5\6", 4);
    zo_le(o, 0, 2);
    zo_le(o, 0, 2);
    zo_le(o, nzents >= 0xffff ? 0xffff : nzents, 2);
    zo_le(o, nzents >= 0xffff ? 0xffff : nzents, 2);
    zo_le(o, cdsize >= 0xffffffffu ? 0xffffffffu : cdsize, 4);
    zo_le(o, cdoff >= 0xffffffffu ? 0xffffffffu : cdoff, 4);
    zo_le(o, 0, 2);
    zo_flush(o);
    if (close(fd) < 0)
        die("%s: %s", file, strerror(errno));
    for (k = 0; k < nzents; k++)
        free(zents[k].name);
    free(paths);
    return zip_err;
}
