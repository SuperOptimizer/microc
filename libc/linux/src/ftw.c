/* ftw / nftw (ftw.h): a recursive walk over one path buffer. Entries in readdir's order; FTW_DEPTH: a directory after its
   entries; FTW_PHYS: links reported as FTW_SL, not followed; FTW_MOUNT: other file systems left out. A callback's non-zero
   value stops the walk and is returned. (fds, the number of directories open at once, is not limited here: one per level.) */
#include <dirent.h>
#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>

typedef int (*nftw_fn)(const char *, const struct stat *, int, struct FTW *);

static int walk(char *p, size_t n, int level, int base, nftw_fn fn, int flags, dev_t dev)
{
    struct stat st;
    struct FTW f;
    int type, r = 0;
    f.base = base, f.level = level;
    if ((flags & FTW_PHYS ? lstat(p, &st) : stat(p, &st)) != 0) {
        if (!(flags & FTW_PHYS) && errno == ENOENT && lstat(p, &st) == 0)
            return fn(p, &st, FTW_SLN, &f);
        return fn(p, &st, FTW_NS, &f);
    }
    if ((flags & FTW_MOUNT) && level > 0 && st.st_dev != dev)
        return 0;
    if (S_ISLNK(st.st_mode))
        return fn(p, &st, FTW_SL, &f);
    if (!S_ISDIR(st.st_mode))
        return fn(p, &st, FTW_F, &f);
    {
        DIR *d = opendir(p);
        struct dirent *e;
        if (!d)
            return fn(p, &st, FTW_DNR, &f);
        if (!(flags & FTW_DEPTH) && (r = fn(p, &st, FTW_D, &f)) != 0) {
            closedir(d);
            return r;
        }
        while ((e = readdir(d)) != 0) {
            size_t k = strlen(e->d_name);
            if ((e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))))
                continue;
            if (n + 1 + k >= PATH_MAX) {
                closedir(d);
                errno = ENAMETOOLONG;
                return -1;
            }
            p[n] = '/';
            memcpy(p + n + 1, e->d_name, k + 1);
            r = walk(p, n + 1 + k, level + 1, (int)n + 1, fn, flags, level ? dev : st.st_dev);
            p[n] = 0;
            if (r)
                break;
        }
        closedir(d);
        if (r)
            return r;
        type = flags & FTW_DEPTH ? FTW_DP : FTW_D;
        if (flags & FTW_DEPTH)
            return fn(p, &st, type, &f);
    }
    return 0;
}

int nftw(const char *path, int (*fn)(const char *, const struct stat *, int, struct FTW *), int fds, int flags)
{
    char p[PATH_MAX];
    size_t n = strlen(path);
    const char *s;
    (void)fds;
    if (n >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(p, path, n + 1);
    while (n > 1 && p[n - 1] == '/')
        p[--n] = 0;
    s = strrchr(p, '/');
    return walk(p, n, 0, s && s[1] ? (int)(s - p) + 1 : 0, fn, flags, 0);
}

static int (*ftw_fn)(const char *, const struct stat *, int);
static int ftw_cb(const char *p, const struct stat *st, int type, struct FTW *f)
{
    (void)f;
    return ftw_fn(p, st, type == FTW_DP ? FTW_D : type == FTW_SLN ? FTW_NS : type);
}

int ftw(const char *path, int (*fn)(const char *, const struct stat *, int), int fds)
{
    ftw_fn = fn;
    return nftw(path, ftw_cb, fds, 0);
}
