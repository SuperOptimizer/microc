/* The stat cache (path -> digest while the file's stat is unchanged), the content store and the action cache.
   Everything on disk is zstd-compressed. Writes are atomic renames: safe across processes and checkouts. */
#include "mb.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>

static char *cdir;
const char *cache_dir(void) { return cdir; }

/* ---- the stat cache ---- */
typedef struct {
    char *path;
    uint64_t dev, ino, size;
    int64_t mtime, ctime;
    uint32_t mode;
    Dig d;
    int racy; /* not trusted across runs: modified too close to when it was hashed */
} Ent;
static Ent *tab;
static size_t tcap, tn;
static int dirty;

static uint64_t hstr(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
    return h;
}
static Ent *lookup(const char *path, int add) {
    if (add && (tn + 1) * 2 > tcap) {
        size_t oc = tcap;
        Ent *old = tab;
        tcap = tcap ? tcap * 2 : 4096;
        tab = calloc(tcap, sizeof *tab);
        if (!tab) die("out of memory");
        tn = 0;
        for (size_t i = 0; i < oc; i++)
            if (old[i].path) {
                Ent *e = lookup(old[i].path, 1);
                *e = old[i];
                tn++;
            }
        free(old);
    }
    if (!tcap) return NULL;
    size_t i = hstr(path) & (tcap - 1);
    while (tab[i].path) {
        if (!strcmp(tab[i].path, path)) return &tab[i];
        i = (i + 1) & (tcap - 1);
    }
    return add ? &tab[i] : NULL;
}
static Ent *ent_put(const char *path) {
    Ent *e = lookup(path, 1);
    if (!e->path) {
        e->path = xstrdup(path);
        tn++;
    }
    return e;
}

static int zdecomp(const Buf *in, Buf *out) {
    unsigned long long n = ZSTD_getFrameContentSize(in->p, in->n);
    if (n == ZSTD_CONTENTSIZE_ERROR || n == ZSTD_CONTENTSIZE_UNKNOWN) return -1;
    out->n = 0;
    if (out->cap < n + 1) {
        out->cap = n + 1;
        out->p = xrealloc(out->p, out->cap);
    }
    size_t r = ZSTD_decompress(out->p, n + 1, in->p, in->n);
    if (ZSTD_isError(r) || r != n) return -1;
    out->n = r;
    out->p[r] = 0;
    return 0;
}
static int zcomp(const void *p, size_t n, Buf *out, int level) {
    size_t cap = ZSTD_compressBound(n);
    out->n = 0;
    if (out->cap < cap + 1) {
        out->cap = cap + 1;
        out->p = xrealloc(out->p, out->cap);
    }
    /* with zstd's frame checksum: a restore is verified by decompressing, not by rehashing */
    static ZSTD_CCtx *cx;
    if (!cx) cx = ZSTD_createCCtx();
    ZSTD_CCtx_reset(cx, ZSTD_reset_session_and_parameters);
    ZSTD_CCtx_setParameter(cx, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(cx, ZSTD_c_checksumFlag, 1);
    size_t r = ZSTD_compress2(cx, out->p, cap, p, n);
    if (ZSTD_isError(r)) return -1;
    out->n = r;
    return 0;
}

static void put64(Buf *b, uint64_t v) { bput(b, &v, 8); }
static uint64_t get64(const char **p) {
    uint64_t v;
    memcpy(&v, *p, 8);
    *p += 8;
    return v;
}

static char *statpath(void) { return fmt("%s/stat.zst", cdir); }

void store_open(const char *dir) {
    cdir = xstrdup(dir);
    if (mkdirs(cdir)) die("cannot create the cache %s", cdir);
    Buf z = {0}, b = {0};
    char *sp = statpath();
    if (readfile(sp, &z) == 0 && z.n && zdecomp(&z, &b) == 0 && b.n >= 4 && !memcmp(b.p, "MBS2", 4)) {
        const char *p = b.p + 4, *end = b.p + b.n;
        while (p + 2 <= end) {
            uint16_t l;
            memcpy(&l, p, 2);
            p += 2;
            if (p + l + 8 * 5 + 4 + 32 > end) break;
            char *path = xstrndup(p, l);
            p += l;
            Ent *e = ent_put(path);
            free(path);
            e->dev = get64(&p);
            e->ino = get64(&p);
            e->size = get64(&p);
            e->mtime = (int64_t)get64(&p);
            e->ctime = (int64_t)get64(&p);
            memcpy(&e->mode, p, 4);
            p += 4;
            memcpy(e->d.b, p, 32);
            p += 32;
        }
    }
    free(sp);
    free(z.p);
    free(b.p);
    dirty = 0;
}
void store_close(void) {
    if (!dirty) return;
    Buf b = {0}, z = {0};
    bput(&b, "MBS2", 4);
    for (size_t i = 0; i < tcap; i++) {
        Ent *e = &tab[i];
        if (!e->path || e->racy) continue;
        uint16_t l = (uint16_t)strlen(e->path);
        bput(&b, &l, 2);
        bput(&b, e->path, l);
        put64(&b, e->dev);
        put64(&b, e->ino);
        put64(&b, e->size);
        put64(&b, (uint64_t)e->mtime);
        put64(&b, (uint64_t)e->ctime);
        bput(&b, &e->mode, 4);
        bput(&b, e->d.b, 32);
    }
    if (zcomp(b.p, b.n, &z, 1) == 0) {
        char *sp = statpath();
        writefile_atomic(sp, z.p, z.n, 0644);
        free(sp);
    }
    free(b.p);
    free(z.p);
}

static int64_t ts(struct timespec t) { return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static int same(const Ent *e, const struct stat *st) {
    return e->dev == (uint64_t)st->st_dev && e->ino == (uint64_t)st->st_ino && e->size == (uint64_t)st->st_size &&
           e->mtime == ts(st->st_mtim) && e->ctime == ts(st->st_ctim) && e->mode == (uint32_t)st->st_mode;
}
static void fill(Ent *e, const struct stat *st, Dig d, int trusted) {
    e->dev = (uint64_t)st->st_dev;
    e->ino = (uint64_t)st->st_ino;
    e->size = (uint64_t)st->st_size;
    e->mtime = ts(st->st_mtim);
    e->ctime = ts(st->st_ctim);
    e->mode = (uint32_t)st->st_mode;
    e->d = d;
    /* the racy-git rule: a file changed within 100 ms of being hashed may change again within the same timestamp tick */
    e->racy = !trusted && now_ns() - (e->mtime > e->ctime ? e->mtime : e->ctime) < 100000000;
    dirty = 1;
}

static int hash_fd(int fd, Dig *d) {
    Sha s;
    sha_init(&s);
    static char buf[1 << 18];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (!r) break;
        sha_update(&s, buf, (size_t)r);
    }
    *d = sha_final(&s);
    return 0;
}

/* the stat cache is keyed by absolute path: one cache serves every checkout */
static char cwdbuf[4096];
static size_t cwdlen;
static const char *abskey(const char *path, char *buf, size_t n) {
    if (path[0] == '/') return path;
    if (!cwdlen) {
        if (!getcwd(cwdbuf, sizeof cwdbuf)) return path;
        cwdlen = strlen(cwdbuf);
    }
    snprintf(buf, n, "%s/%s", cwdbuf, path);
    return buf;
}
void store_chdir(void) { cwdlen = 0; }
static int scmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
/* the sorted names of a directory (no . and ..) */
static int listdir(const char *dir, Strs *out) {
    DIR *dp = opendir(dir);
    if (!dp) return -1;
    struct dirent *e;
    while ((e = readdir(dp)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) spush(out, e->d_name);
    closedir(dp);
    qsort(out->v, (size_t)out->n, sizeof *out->v, scmp);
    return 0;
}
/* every action's out_dirs: a tree nested in another's belongs to its own action, skipped by the outer one's store,
   removal and digest */
Strs tree_skip;
static int skipped(const char *p, const char *top) { return strcmp(p, top) && sfind(&tree_skip, p) >= 0; }
static void tree_walk(Sha *s, const char *root, const char *rel) {
    char *dir = rel[0] ? path_join(root, rel) : xstrdup(root);
    Strs names = {0};
    listdir(dir, &names);
    for (int i = 0; i < names.n; i++) {
        char *r = rel[0] ? path_join(rel, names.v[i]) : xstrdup(names.v[i]);
        char *a = path_join(root, r);
        struct stat st;
        if (!skipped(a, root) && lstat(a, &st) == 0) {
            sha_str(s, r);
            if (S_ISDIR(st.st_mode)) {
                sha_str(s, "d");
                tree_walk(s, root, r);
            } else if (S_ISLNK(st.st_mode)) {
                char l[4096];
                ssize_t n = readlink(a, l, sizeof l - 1);
                l[n < 0 ? 0 : n] = 0;
                sha_str(s, "l");
                sha_str(s, l);
            } else {
                Dig fd;
                int mode = 0;
                if (file_digest(a, &fd, &mode) == 0) {
                    sha_str(s, mode & 0111 ? "x" : "f");
                    sha_update(s, fd.b, 32);
                }
            }
        }
        free(a);
        free(r);
        free(names.v[i]);
    }
    free(names.v);
    free(dir);
}
int tree_digest(const char *dir, Dig *d) {
    Sha s;
    sha_init(&s);
    sha_str(&s, "tree");
    tree_walk(&s, dir, "");
    *d = sha_final(&s);
    return 0;
}
static int rmtree_in(const char *p, const char *top) {
    struct stat st;
    if (skipped(p, top)) return 0;
    if (lstat(p, &st)) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(p);
    Strs names = {0};
    listdir(p, &names);
    for (int i = 0; i < names.n; i++) {
        char *c = path_join(p, names.v[i]);
        rmtree_in(c, top);
        free(c);
        free(names.v[i]);
    }
    free(names.v);
    return rmdir(p) && errno != ENOTEMPTY ? -1 : 0;
}
int rmtree(const char *p) { return rmtree_in(p, p); }
/* a tree's record lines, every file stored in the content store: "e DIR", "f HEX MODE FILE", "l FILE\tTARGET" (full paths) */
static int tree_store_in(const char *dir, const char *top, Buf *out) {
    Strs names = {0};
    if (skipped(dir, top)) return 0;
    if (listdir(dir, &names)) return errno == ENOENT && !strcmp(dir, top) ? 0 : -1; /* (an out_dir not made: absent) */
    bprintf(out, "e %s\n", dir);
    int r = 0;
    for (int i = 0; i < names.n; i++) {
        char *c = path_join(dir, names.v[i]);
        struct stat st;
        if (lstat(c, &st) == 0) {
            if (S_ISDIR(st.st_mode)) r |= tree_store_in(c, top, out);
            else if (S_ISLNK(st.st_mode)) {
                char l[4096];
                ssize_t n = readlink(c, l, sizeof l - 1);
                l[n < 0 ? 0 : n] = 0;
                bprintf(out, "l %s\t%s\n", c, l);
            } else {
                Buf b = {0};
                Dig d;
                char h[65];
                if (readfile(c, &b) == 0 && cas_put_buf(b.p, b.n, &d) == 0) {
                    dig_hex(d, h);
                    bprintf(out, "f %s %o %s\n", h, (unsigned)(st.st_mode & 07777), c);
                } else r = -1;
                free(b.p);
            }
        }
        free(c);
        free(names.v[i]);
    }
    free(names.v);
    return r;
}
int tree_store(const char *dir, Buf *out) { return tree_store_in(dir, dir, out); }
int file_digest(const char *path, Dig *d, int *mode) {
    struct stat st;
    if (stat(path, &st)) return -1;
    if (mode) *mode = (int)(st.st_mode & 07777);
    char kb[8192];
    const char *key = abskey(path, kb, sizeof kb);
    Ent *e = lookup(key, 0);
    if (e && same(e, &st)) {
        *d = e->d;
        return 0;
    }
    if (S_ISDIR(st.st_mode)) return tree_digest(path, d); /* a directory as an input: its whole tree */
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int r = hash_fd(fd, d);
    close(fd);
    if (r) return -1;
    fill(ent_put(key), &st, *d, 0);
    return 0;
}
void statcache_put(const char *path, Dig d) {
    struct stat st;
    if (stat(path, &st)) return;
    char kb[8192];
    fill(ent_put(abskey(path, kb, sizeof kb)), &st, d, 1);
}
int file_fresh(const char *path, Dig want) {
    Dig d;
    if (file_digest(path, &d, NULL)) return 0;
    return dig_eq(d, want);
}

/* ---- the content store ---- */
static char *blobpath(const char *ns, Dig d, const char *ext) {
    char h[65];
    dig_hex(d, h);
    return fmt("%s/%s/%.2s/%s%s", cdir, ns, h, h + 2, ext);
}
int cas_has(Dig d) {
    char *p = blobpath("cas", d, ".zst");
    int r = access(p, F_OK) == 0;
    free(p);
    return r;
}
int cas_put_buf(const void *p, size_t n, Dig *d) {
    *d = sha_buf(p, n);
    if (cas_has(*d)) return 0;
    Buf z = {0};
    int r = -1;
    if (zcomp(p, n, &z, n > (1 << 20) ? 1 : 3) == 0) {
        char *bp = blobpath("cas", *d, ".zst");
        r = writefile_atomic(bp, z.p, z.n, 0444);
        free(bp);
    }
    free(z.p);
    return r;
}
int cas_put_file(const char *path, Dig *d) {
    Buf b = {0};
    if (readfile(path, &b)) return -1;
    int r = cas_put_buf(b.p, b.n, d);
    free(b.p);
    return r;
}
int cas_get_buf(Dig d, Buf *out) {
    Buf z = {0};
    char *bp = blobpath("cas", d, ".zst");
    int r = readfile(bp, &z);
    free(bp);
    if (!r) r = zdecomp(&z, out);
    free(z.p);
    if (r) warn("a damaged blob in the cache: ignored");
    return r;
}
int cas_get_file(Dig d, const char *path, int mode) {
    Buf b = {0};
    int r = cas_get_buf(d, &b);
    if (!r) r = writefile_atomic(path, b.p, b.n, mode);
    free(b.p);
    if (!r) statcache_put(path, d);
    return r;
}

/* ---- the action cache: small records ---- */
int ac_get(const char *ns, Dig key, Buf *out) {
    Buf z = {0};
    char *ext = fmt(".%s", ns);
    char *bp = blobpath("ac", key, ext);
    int r = readfile(bp, &z);
    free(bp);
    free(ext);
    if (!r) r = zdecomp(&z, out);
    free(z.p);
    return r;
}
int ac_put(const char *ns, Dig key, const void *p, size_t n) {
    Buf z = {0};
    int r = zcomp(p, n, &z, 3);
    if (!r) {
        char *ext = fmt(".%s", ns);
        char *bp = blobpath("ac", key, ext);
        r = writefile_atomic(bp, z.p, z.n, 0644);
        free(bp);
        free(ext);
    }
    free(z.p);
    return r;
}

/* ---- keeping the cache's size: least recently used first ---- */
/* a record or blob in use is touched when it is older than a day: its mtime is its last use */
void cache_touch(const char *ns, Dig d, const char *ext) {
    char *p = blobpath(ns, d, ext);
    struct stat st;
    if (stat(p, &st) == 0 && time(NULL) - st.st_mtime > 86400) utimensat(AT_FDCWD, p, NULL, 0);
    free(p);
}
void cache_touch_blob(Dig d) { cache_touch("cas", d, ".zst"); }
void cache_touch_ac(const char *ns, Dig d) {
    char *e = fmt(".%s", ns);
    cache_touch("ac", d, e);
    free(e);
}
typedef struct { char *path; int64_t mtime; int64_t size; } F;
static int fcmp(const void *a, const void *b) {
    const F *x = a, *y = b;
    return x->mtime < y->mtime ? -1 : x->mtime > y->mtime;
}
static void collect(const char *dir, F **fs, size_t *n, size_t *cap, int64_t *total) {
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *e;
    while ((e = readdir(dp))) {
        if (e->d_name[0] == '.') continue;
        char *p = path_join(dir, e->d_name);
        struct stat st;
        if (lstat(p, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                collect(p, fs, n, cap, total);
                free(p);
                continue;
            }
            if (*n == *cap) {
                *cap = *cap ? *cap * 2 : 4096;
                *fs = xrealloc(*fs, *cap * sizeof **fs);
            }
            (*fs)[(*n)++] = (F){p, (int64_t)st.st_mtime, (int64_t)st.st_size};
            *total += st.st_size;
            continue;
        }
        free(p);
    }
    closedir(dp);
}
/* trim to 80 % of max bytes, oldest first; the stat cache forgets files that are gone. Returns the bytes kept. */
int64_t cache_gc(int64_t max, int verbose) {
    F *fs = NULL;
    size_t n = 0, cap = 0;
    int64_t total = 0, freed = 0;
    char *cas = fmt("%s/cas", cdir), *ac = fmt("%s/ac", cdir);
    collect(cas, &fs, &n, &cap, &total);
    collect(ac, &fs, &n, &cap, &total);
    qsort(fs, n, sizeof *fs, fcmp);
    size_t removed = 0;
    for (size_t i = 0; i < n; i++) {
        if (total - freed > max / 10 * 8) {
            if (unlink(fs[i].path) == 0) {
                freed += fs[i].size;
                removed++;
            }
        }
        free(fs[i].path);
    }
    free(fs);
    free(cas);
    free(ac);
    size_t gone = 0;
    for (size_t i = 0; i < tcap; i++)
        if (tab[i].path && access(tab[i].path, F_OK)) {
            tab[i].racy = 1; /* (not saved) */
            gone++;
            dirty = 1;
        }
    if (verbose)
        fprintf(stderr, "microbuild: the cache: %.1f MB in %zu files, %zu removed (%.1f MB); %zu stale stat entries dropped\n",
                (double)total / 1e6, n, removed, (double)freed / 1e6, gone);
    return total - freed;
}
/* at most once an hour (a stamp file's mtime), when over max */
void cache_autogc(int64_t max) {
    char *stamp = fmt("%s/gc.stamp", cdir);
    struct stat st;
    if (stat(stamp, &st) == 0 && time(NULL) - st.st_mtime < 3600) {
        free(stamp);
        return;
    }
    writefile_atomic(stamp, "", 0, 0644);
    free(stamp);
    cache_gc(max, 0);
}
