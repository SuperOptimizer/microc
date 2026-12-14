/* cp, mv, rm, mkdir, rmdir, ln, chmod, mktemp with the options and the messages of the GNU ones. */
#include "box.h"
#include <sys/sysmacros.h>

/* a mode as chmod takes it, applied to old: 644, u+x, go-w, a=rX, g=u, +t ... (as GNU's: without a who, the umask masks what is
   given; a directory keeps its set-id bits unless they are named); -1 when it is not a mode */
int box_parse_mode(const char *s, int old, int dir);
int box_parse_mode(const char *s, int old, int dir)
{
    mode_t um = umask(0);
    int m = old & 07777;
    const char *p = s;
    umask(um);
    if (isdigit((unsigned char)*s)) {
        char *e;
        long v = strtol(s, &e, 8);
        if (*e || v > 07777 || strlen(s) > 8)
            return -1;
        return (int)v | (dir && strlen(s) < 5 ? m & 06000 : 0);
    }
    if (!*s)
        return -1;
    for (;;) {
        int affected = 0;
        for (; *p && strchr("ugoa", *p); p++)
            affected |= *p == 'u' ? 04700 : *p == 'g' ? 02070 : *p == 'o' ? 01007 : 07777;
        if (!*p || !strchr("+-=", *p))
            return -1;
        while (*p && strchr("+-=", *p)) {
            int op = *p++, value = 0, omit;
            if (*p && strchr("ugo", *p)) {
                int bits = *p == 'u' ? (m >> 6) & 7 : *p == 'g' ? (m >> 3) & 7 : m & 7;
                value = bits << 6 | bits << 3 | bits;
                p++;
            } else
                for (; *p && strchr("rwxXst", *p); p++)
                    value |= *p == 'r' ? 0444 : *p == 'w' ? 0222 : *p == 'x' ? 0111 : *p == 'X' ? (dir || (m & 0111) ? 0111 : 0) : *p == 's' ? 06000 : 01000;
            value &= affected ? affected : ~(int)um;
            omit = (dir ? 06000 : 0) & ~value;
            if (op == '+')
                m |= value;
            else if (op == '-')
                m &= ~value;
            else {
                int preserved = (affected ? ~affected : 0) | omit;
                m = (m & preserved) | value;
            }
        }
        if (!*p)
            break;
        if (*p++ != ',' || !*p)
            return -1;
    }
    return m & 07777;
}

static int fo_status;
static void fo_err(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "%s: ", prog);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fo_status = 1;
}
static void fo_fail(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "%s: ", prog);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}
static char *fo_join(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    char *p = xmalloc(n + strlen(name) + 2);
    sprintf(p, "%s%s%s", dir, n && dir[n - 1] == '/' ? "" : "/", name);
    return p;
}
static const char *fo_base(const char *path)
{
    static char buf[4096];
    size_t n = strlen(path);
    const char *s;
    while (n > 1 && path[n - 1] == '/')
        n--;
    if (n >= sizeof buf)
        n = sizeof buf - 1;
    memcpy(buf, path, n);
    buf[n] = 0;
    s = strrchr(buf, '/');
    return s && s[1] ? s + 1 : buf;
}
static int fo_isdir(const char *p)
{
    struct stat s;
    return stat(p, &s) == 0 && S_ISDIR(s.st_mode);
}
/* y or n from standard input, after the question on standard error */
static int fo_ask(const char *fmt, ...)
{
    va_list ap;
    int c, first;
    fflush(stdout);
    fprintf(stderr, "%s: ", prog);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
    first = c = getchar();
    while (c != '\n' && c != EOF)
        c = getchar();
    return first == 'y' || first == 'Y';
}
static const char *kind_word(mode_t m, off_t size)
{
    return S_ISREG(m) ? (size ? "regular file" : "regular empty file") : S_ISDIR(m) ? "directory" : S_ISLNK(m) ? "symbolic link" :
           S_ISFIFO(m) ? "fifo" : S_ISSOCK(m) ? "socket" : S_ISCHR(m) ? "character special file" : S_ISBLK(m) ? "block special file" : "file";
}

/* ---- cp */
#define C_REC 1
#define C_NODEREF 2     /* links are copied as links */
#define C_MODE 4
#define C_TIMES 8
#define C_OWNER 16
#define C_FORCE 32
#define C_NOCLOBBER 64
#define C_UPDATE 128
#define C_VERBOSE 256
#define C_LINK 512
#define C_SYMLINK 1024
#define C_ASK 2048
#define C_ONEFS 4096
#define C_DEREF_ARGS 8192 /* -H */
#define C_MOVE 16384      /* for mv across file systems: everything as it is */
#define C_BACKUP 32768
#define C_NOMODE 65536    /* --no-preserve=mode: as a new file would be */

static int copy_data(int in, int out, const char *from, const char *to)
{
    char buf[1 << 16];
    long n;
    off_t pos = 0, end, data, hole;
    struct stat s;
    /* a file with holes keeps them: only what holds data is read and written */
    if (fstat(in, &s) == 0 && S_ISREG(s.st_mode) && (off_t)s.st_blocks * 512 < s.st_size && (data = lseek(in, 0, SEEK_DATA)) >= 0) {
        end = s.st_size;
        for (pos = data; pos < end;) {
            if ((hole = lseek(in, pos, SEEK_HOLE)) < 0)
                hole = end;
            lseek(in, pos, SEEK_SET);
            lseek(out, pos, SEEK_SET);
            while (pos < hole) {
                size_t want = (size_t)(hole - pos) < sizeof buf ? (size_t)(hole - pos) : sizeof buf;
                long w, done = 0;
                if ((n = read(in, buf, want)) <= 0)
                    break;
                while (done < n) {
                    if ((w = write(out, buf + done, (size_t)(n - done))) < 0) {
                        fo_err("error writing '%s': %s", to, strerror(errno));
                        return -1;
                    }
                    done += w;
                }
                pos += n;
            }
            if (pos < hole)
                break;
            if ((data = lseek(in, pos, SEEK_DATA)) < 0)
                break;
            pos = data;
        }
        if (ftruncate(out, end) < 0)
            return -1;
        return 0;
    }
    lseek(in, 0, SEEK_SET);
    while ((n = read(in, buf, sizeof buf)) != 0) {
        long done = 0, w;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fo_err("error reading '%s': %s", from, strerror(errno));
            return -1;
        }
        while (done < n) {
            if ((w = write(out, buf + done, (size_t)(n - done))) < 0) {
                if (errno == EINTR)
                    continue;
                fo_err("error writing '%s': %s", to, strerror(errno));
                return -1;
            }
            done += w;
        }
    }
    return 0;
}
static void keep_attrs(const char *to, const struct stat *s, int flags, int is_link)
{
    if (flags & C_OWNER)
        if (lchown(to, s->st_uid, s->st_gid) < 0 && geteuid() == 0)
            fo_err("failed to preserve ownership for '%s': %s", to, strerror(errno));
    if (flags & C_TIMES) {
        struct timespec ts[2];
        ts[0] = s->st_atim, ts[1] = s->st_mtim;
        utimensat(AT_FDCWD, to, ts, AT_SYMLINK_NOFOLLOW);
    }
    if ((flags & C_MODE) && !is_link)
        chmod(to, s->st_mode & 07777);
}
typedef struct MadeDir {
    dev_t dev;
    ino_t ino;
} MadeDir;
static MadeDir *cp_made; /* the directories this run made: one of them met as a source is the copy itself */
static size_t cp_nmade;
static const char *cp_top_from, *cp_top_to;
static int cp_into_self;
typedef struct CpName {
    char *name;
    ino_t ino;
} CpName;
static int cpname_cmp(const void *a, const void *b)
{
    const CpName *x = a, *y = b;
    return x->ino < y->ino ? -1 : x->ino > y->ino;
}
static int cp_one(const char *from, const char *to, int flags, int is_arg, dev_t top_dev)
{
    struct stat s, d;
    int have_d, in, out, r = 0;
    int deref = !(flags & C_NODEREF) || (is_arg && (flags & C_DEREF_ARGS));
    if ((deref ? stat(from, &s) : lstat(from, &s)) < 0) {
        fo_err("cannot stat '%s': %s", from, strerror(errno));
        return 1;
    }
    have_d = lstat(to, &d) == 0;
    if (have_d && S_ISLNK(d.st_mode) && !S_ISLNK(s.st_mode) && !S_ISDIR(s.st_mode)) {
        struct stat t;
        if (stat(to, &t) == 0)
            d = t; /* (written through a link that leads somewhere) */
    }
    if (have_d && d.st_dev == s.st_dev && d.st_ino == s.st_ino && !(flags & (C_LINK | C_SYMLINK))) {
        fo_err("'%s' and '%s' are the same file", from, to);
        return 1;
    }
    if (S_ISDIR(s.st_mode)) {
        DIR *dir;
        struct dirent *de;
        CpName *names = 0;
        size_t n = 0, i;
        int made = 0;
        if (!(flags & C_REC)) {
            fo_err("-r not specified; omitting directory '%s'", from);
            return 1;
        }
        if (is_arg)
            cp_top_from = from, cp_top_to = to, cp_into_self = 0;
        for (i = 0; i < cp_nmade; i++)
            if (cp_made[i].dev == s.st_dev && cp_made[i].ino == s.st_ino) {
                fo_err("cannot copy a directory, '%s', into itself, '%s'", cp_top_from, cp_top_to);
                cp_into_self = 1; /* (and what is left of the tree is not gone through: it would only come here again) */
                return 1;
            }
        if (have_d && !S_ISDIR(d.st_mode) && !fo_isdir(to)) {
            fo_err("cannot overwrite non-directory '%s' with directory '%s'", to, from);
            return 1;
        }
        if (!have_d) {
            if (mkdir(to, (s.st_mode & 0777) | 0700) < 0) {
                fo_err("cannot create directory '%s': %s", to, strerror(errno));
                return 1;
            }
            made = 1;
            if (lstat(to, &d) == 0) {
                cp_made = xrealloc(cp_made, (cp_nmade + 1) * sizeof *cp_made);
                cp_made[cp_nmade].dev = d.st_dev, cp_made[cp_nmade++].ino = d.st_ino;
            }
            if (flags & C_VERBOSE)
                printf("'%s' -> '%s'\n", from, to);
        }
        if ((flags & C_ONEFS) && top_dev && s.st_dev != top_dev)
            return 0;
        if (!(dir = opendir(from))) {
            fo_err("cannot access '%s': %s", from, strerror(errno));
            return 1;
        }
        while ((de = readdir(dir)) != 0) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            names = xrealloc(names, (n + 1) * sizeof *names);
            names[n].ino = de->d_ino;
            names[n++].name = xstrdup(de->d_name);
        }
        closedir(dir);
        qsort(names, n, sizeof *names, cpname_cmp); /* (in the order they lie on the disk, as GNU cp goes) */
        for (i = 0; i < n; i++) {
            char *a = fo_join(from, names[i].name), *b = fo_join(to, names[i].name);
            if (!cp_into_self)
                r |= cp_one(a, b, flags, 0, top_dev ? top_dev : s.st_dev);
            free(a);
            free(b);
            free(names[i].name);
        }
        free(names);
        if (made || (flags & C_MODE)) {
            if (flags & (C_MODE | C_TIMES | C_OWNER))
                keep_attrs(to, &s, flags, 0);
            else if (made) {
                mode_t um = umask(0);
                umask(um);
                chmod(to, s.st_mode & 0777 & ~um);
            }
        }
        return r;
    }
    if (have_d) {
        if (S_ISDIR(d.st_mode)) {
            fo_err("cannot overwrite directory '%s' with non-directory '%s'", to, from);
            return 1;
        }
        if (flags & C_NOCLOBBER)
            return 0;
        if ((flags & C_UPDATE) && (d.st_mtim.tv_sec > s.st_mtim.tv_sec || (d.st_mtim.tv_sec == s.st_mtim.tv_sec && d.st_mtim.tv_nsec >= s.st_mtim.tv_nsec)))
            return 0;
        if ((flags & C_ASK) && !fo_ask("overwrite '%s'? ", to)) {
            fo_status = 1; /* (not copied: GNU cp says so with its status) */
            return 1;
        }
        if (flags & C_BACKUP) {
            char *old = xmalloc(strlen(to) + 2);
            sprintf(old, "%s~", to);
            if (rename(to, old) == 0)
                have_d = 0;
            free(old);
        }
    }
    if ((flags & C_SYMLINK) && from[0] != '/' && strchr(to, '/')) {
        const char *sl = strrchr(to, '/');
        if (!(sl == to + 1 && to[0] == '.')) {
            fo_err("%s: can make relative symbolic links only in current directory", to);
            return 1;
        }
    }
    if (flags & (C_LINK | C_SYMLINK)) {
        if (have_d && unlink(to) < 0) {
            fo_err("cannot remove '%s': %s", to, strerror(errno));
            return 1;
        }
        if ((flags & C_LINK ? link(from, to) : symlink(from, to)) < 0) {
            fo_err("cannot create %s '%s' to '%s': %s", flags & C_LINK ? "hard link" : "symbolic link", to, from, strerror(errno));
            return 1;
        }
        if (flags & C_VERBOSE)
            printf("'%s' -> '%s'\n", from, to);
        return 0;
    }
    if (S_ISLNK(s.st_mode)) {
        char t[4096];
        long n = readlink(from, t, sizeof t - 1);
        if (n < 0) {
            fo_err("cannot read symbolic link '%s': %s", from, strerror(errno));
            return 1;
        }
        t[n] = 0;
        if (have_d)
            unlink(to);
        if (symlink(t, to) < 0) {
            fo_err("cannot create symbolic link '%s': %s", to, strerror(errno));
            return 1;
        }
        keep_attrs(to, &s, flags & (C_OWNER | C_TIMES), 1);
    } else if (!S_ISREG(s.st_mode) && (flags & C_REC)) {
        /* a fifo, a device, a socket in a tree: made anew, not read */
        if (have_d)
            unlink(to);
        if (mknod(to, s.st_mode, s.st_rdev) < 0) {
            fo_err("cannot create special file '%s': %s", to, strerror(errno));
            return 1;
        }
        keep_attrs(to, &s, flags, 0);
    } else {
        if ((in = open(from, O_RDONLY)) < 0) {
            fo_err("cannot open '%s' for reading: %s", from, strerror(errno));
            return 1;
        }
        out = open(to, O_WRONLY | O_CREAT | O_TRUNC, flags & C_NOMODE ? 0666 : s.st_mode & 0777);
        if (out < 0 && (flags & C_FORCE) && have_d) {
            if (unlink(to) < 0) {
                fo_err("cannot remove '%s': %s", to, strerror(errno));
                close(in);
                return 1;
            }
            out = open(to, O_WRONLY | O_CREAT | O_TRUNC, flags & C_NOMODE ? 0666 : s.st_mode & 0777);
        }
        if (out < 0) {
            fo_err("cannot create regular file '%s': %s", to, strerror(errno));
            close(in);
            return 1;
        }
        r = copy_data(in, out, from, to) < 0;
        close(in);
        if (close(out) < 0 && !r) {
            fo_err("error writing '%s': %s", to, strerror(errno));
            r = 1;
        }
        keep_attrs(to, &s, flags, 0);
    }
    if ((flags & C_VERBOSE) && !r)
        printf("'%s' -> '%s'\n", from, to);
    return r;
}
static int preserve_bits(const char *list)
{
    int f = 0;
    if (!list)
        return C_MODE | C_TIMES | C_OWNER;
    if (strstr(list, "mode")) f |= C_MODE;
    if (strstr(list, "timestamps")) f |= C_TIMES;
    if (strstr(list, "ownership")) f |= C_OWNER;
    if (strstr(list, "all")) f |= C_MODE | C_TIMES | C_OWNER;
    return f;
}
int cp_main(int argc, char **argv)
{
    int i, flags = 0, nops = 0, only = 0, no_target_dir = 0, parents = 0, deref_set = 0;
    const char *target = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    fo_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (a[1] == '-') {
            if (!strcmp(a, "--recursive")) flags |= C_REC;
            else if (!strcmp(a, "--archive")) flags |= C_REC | C_NODEREF | C_MODE | C_TIMES | C_OWNER;
            else if (!strcmp(a, "--force")) flags |= C_FORCE;
            else if (!strcmp(a, "--no-clobber")) flags |= C_NOCLOBBER;
            else if (!strcmp(a, "--update") || !strncmp(a, "--update=", 9)) flags |= C_UPDATE;
            else if (!strcmp(a, "--verbose")) flags |= C_VERBOSE;
            else if (!strcmp(a, "--link")) flags |= C_LINK;
            else if (!strcmp(a, "--symbolic-link")) flags |= C_SYMLINK;
            else if (!strcmp(a, "--interactive")) flags |= C_ASK;
            else if (!strcmp(a, "--one-file-system")) flags |= C_ONEFS;
            else if (!strcmp(a, "--dereference")) flags &= ~C_NODEREF, deref_set = 1;
            else if (!strcmp(a, "--no-dereference")) flags |= C_NODEREF, deref_set = 1;
            else if (!strcmp(a, "--no-target-directory")) no_target_dir = 1;
            else if (!strcmp(a, "--parents")) parents = 1;
            else if (!strncmp(a, "--target-directory=", 19)) target = a + 19;
            else if (!strcmp(a, "--preserve")) flags |= preserve_bits(0);
            else if (!strncmp(a, "--preserve=", 11)) flags |= preserve_bits(a + 11);
            else if (!strncmp(a, "--no-preserve=", 14)) flags &= ~preserve_bits(a + 14), flags |= preserve_bits(a + 14) & C_MODE ? C_NOMODE : 0;
            else if (!strcmp(a, "--backup") || !strncmp(a, "--backup=", 9)) flags |= C_BACKUP;
            else if (!strcmp(a, "--context") || !strncmp(a, "--context=", 10)) ;
            else if (!strncmp(a, "--reflink", 9) || !strncmp(a, "--sparse", 8) || !strcmp(a, "--remove-destination") || !strcmp(a, "--strip-trailing-slashes")) ;
            else
                fo_fail("unrecognized option '%s'", a);
            continue;
        }
        for (p = a + 1; *p; p++)
            switch (*p) {
            case 'r': case 'R': flags |= C_REC; break;
            case 'a': flags |= C_REC | C_NODEREF | C_MODE | C_TIMES | C_OWNER; deref_set = 1; break;
            case 'd': case 'P': flags |= C_NODEREF; deref_set = 1; break;
            case 'L': flags &= ~(C_NODEREF | C_DEREF_ARGS); deref_set = 1; break;
            case 'H': flags |= C_DEREF_ARGS; break;
            case 'p': flags |= C_MODE | C_TIMES | C_OWNER; break;
            case 'f': flags |= C_FORCE; break;
            case 'n': flags |= C_NOCLOBBER; break;
            case 'u': flags |= C_UPDATE; break;
            case 'v': flags |= C_VERBOSE; break;
            case 'l': flags |= C_LINK; break;
            case 's': flags |= C_SYMLINK; break;
            case 'i': flags |= C_ASK; break;
            case 'x': flags |= C_ONEFS; break;
            case 'b': flags |= C_BACKUP; break;
            case 'Z': break;
            case 'T': no_target_dir = 1; break;
            case 't':
                if (!(target = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0))
                    fo_fail("option requires an argument -- 't'");
                p = "x";
                break;
            default: fo_fail("invalid option -- '%c'", *p);
            }
    }
    if ((flags & C_REC) && !deref_set)
        flags |= C_NODEREF; /* (in a tree, links are copied as links unless -L says otherwise) */
    if ((flags & C_NOCLOBBER) || (flags & C_FORCE && 0))
        flags &= ~C_ASK;
    if (!nops)
        fo_fail("missing file operand");
    if (!target) {
        if (nops == 1)
            fo_fail("missing destination file operand after '%s'", ops[0]);
        target = ops[--nops];
        if (no_target_dir) {
            if (nops > 1)
                fo_fail("extra operand '%s'", nops > 2 ? ops[2] : target);
            return cp_one(ops[0], target, flags, 1, 0) | fo_status;
        }
        if (!fo_isdir(target)) {
            if (nops > 1)
                fo_fail("target '%s': %s", target, access(target, F_OK) == 0 ? "Not a directory" : strerror(errno));
            if (parents)
                fo_fail("with --parents, the destination must be a directory");
            if (*target && target[strlen(target) - 1] == '/' && !fo_isdir(ops[0])) {
                struct stat s;
                if (stat(ops[0], &s) < 0)
                    fo_fail("cannot stat '%s': %s", ops[0], strerror(errno));
                fo_fail("cannot create regular file '%s': Not a directory", target);
            }
            return cp_one(ops[0], target, flags, 1, 0) | fo_status;
        }
    } else if (!fo_isdir(target))
        fo_fail("target directory '%s': %s", target, access(target, F_OK) == 0 ? "Not a directory" : strerror(errno));
    for (i = 0; i < nops; i++) {
        char *to;
        if (parents) {
            /* the directories of the name as written are made under the target first */
            char *rel = xstrdup(ops[i]), *sl;
            to = fo_join(target, ops[i]);
            for (sl = strchr(rel + 1, '/'); sl; sl = strchr(sl + 1, '/')) {
                char *d;
                *sl = 0;
                d = fo_join(target, rel);
                if (mkdir(d, 0777) == 0) {
                    struct stat ps;
                    mode_t um = umask(0);
                    umask(um);
                    if (stat(rel, &ps) == 0) /* (as the directory it stands for) */
                        chmod(d, ps.st_mode & 0777 & ~um);
                    if (flags & C_VERBOSE)
                        printf("%s -> %s\n", rel, d);
                }
                free(d);
                *sl = '/';
            }
            free(rel);
        } else
            to = fo_join(target, fo_base(ops[i]));
        cp_one(ops[i], to, flags, 1, 0);
        free(to);
    }
    return fo_status;
}

/* ---- rm */
#define R_REC 1
#define R_FORCE 2
#define R_VERBOSE 4
#define R_ASK 8
#define R_DIR 16
static int rm_one(const char *path, int flags)
{
    struct stat s;
    if (lstat(path, &s) < 0) {
        if ((flags & R_FORCE) && (errno == ENOENT || errno == ENOTDIR))
            return 0;
        fo_err("cannot remove '%s': %s", path, strerror(errno));
        return 1;
    }
    if (S_ISDIR(s.st_mode)) {
        DIR *d;
        struct dirent *de;
        char **names = 0;
        size_t n = 0, i;
        int r = 0;
        if (!(flags & R_REC)) {
            if (!(flags & R_DIR)) {
                fo_err("cannot remove '%s': Is a directory", path);
                return 1;
            }
            if ((flags & R_ASK) && !fo_ask("remove directory '%s'? ", path))
                return 0;
            if (rmdir(path) < 0) {
                fo_err("cannot remove '%s': %s", path, strerror(errno));
                return 1;
            }
            if (flags & R_VERBOSE)
                printf("removed directory '%s'\n", path);
            return 0;
        }
        if (!(d = opendir(path))) {
            /* (one that cannot be read may still be empty) */
            if (rmdir(path) == 0) {
                if (flags & R_VERBOSE)
                    printf("removed directory '%s'\n", path);
                return 0;
            }
            fo_err("cannot remove '%s': %s", path, strerror(errno == ENOTEMPTY ? EACCES : errno));
            return 1;
        }
        while ((de = readdir(d)) != 0) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            names = xrealloc(names, (n + 1) * sizeof *names);
            names[n++] = fo_join(path, de->d_name);
        }
        closedir(d);
        if (n && (flags & R_ASK) && !fo_ask("descend into directory '%s'? ", path)) {
            for (i = 0; i < n; i++)
                free(names[i]);
            free(names);
            return 0;
        }
        for (i = 0; i < n; i++) {
            r |= rm_one(names[i], flags);
            free(names[i]);
        }
        free(names);
        if ((flags & R_ASK) && !fo_ask("remove directory '%s'? ", path))
            return r;
        if (rmdir(path) < 0) {
            if (!r || errno != ENOTEMPTY)
                fo_err("cannot remove '%s': %s", path, strerror(errno));
            return 1;
        }
        if (flags & R_VERBOSE)
            printf("removed directory '%s'\n", path);
        return r;
    }
    if ((flags & R_ASK) && !fo_ask("remove %s '%s'? ", kind_word(s.st_mode, s.st_size), path))
        return 0;
    if (unlink(path) < 0) {
        if ((flags & R_FORCE) && errno == ENOENT)
            return 0;
        fo_err("cannot remove '%s': %s", path, strerror(errno));
        return 1;
    }
    if (flags & R_VERBOSE)
        printf("removed '%s'\n", path);
    return 0;
}
int rm_main(int argc, char **argv)
{
    int i, flags = 0, nops = 0, only = 0, once = 0, no_root_guard = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    fo_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (a[1] == '-') {
            if (!strcmp(a, "--recursive")) flags |= R_REC;
            else if (!strcmp(a, "--force")) flags |= R_FORCE, flags &= ~R_ASK;
            else if (!strcmp(a, "--verbose")) flags |= R_VERBOSE;
            else if (!strcmp(a, "--dir")) flags |= R_DIR;
            else if (!strcmp(a, "--interactive") || !strcmp(a, "--interactive=always")) flags |= R_ASK, flags &= ~R_FORCE;
            else if (!strcmp(a, "--interactive=once")) once = 1;
            else if (!strcmp(a, "--interactive=never")) flags &= ~R_ASK;
            else if (!strcmp(a, "--no-preserve-root")) no_root_guard = 1;
            else if (!strcmp(a, "--preserve-root") || !strncmp(a, "--preserve-root=", 16) || !strcmp(a, "--one-file-system")) ;
            else
                fo_fail("unrecognized option '%s'", a);
            continue;
        }
        for (p = a + 1; *p; p++)
            switch (*p) {
            case 'r': case 'R': flags |= R_REC; break;
            case 'f': flags |= R_FORCE, flags &= ~R_ASK, once = 0; break;
            case 'v': flags |= R_VERBOSE; break;
            case 'd': flags |= R_DIR; break;
            case 'i': flags |= R_ASK, flags &= ~R_FORCE; break;
            case 'I': once = 1; break;
            default: fo_fail("invalid option -- '%c'", *p);
            }
    }
    if (!nops) {
        if (flags & R_FORCE)
            return 0;
        fo_fail("missing operand");
    }
    if (once && (nops > 3 || (flags & R_REC)) &&
        !fo_ask(flags & R_REC ? "remove %d argument%s recursively? " : "remove %d argument%s? ", nops, nops == 1 ? "" : "s"))
        return 0;
    for (i = 0; i < nops; i++) {
        const char *b = fo_base(ops[i]);
        char *real;
        if (!strcmp(b, ".") || !strcmp(b, "..")) {
            fo_err("refusing to remove '.' or '..' directory: skipping '%s'", ops[i]);
            continue;
        }
        if ((flags & R_REC) && !no_root_guard && (real = realpath(ops[i], 0)) != 0) {
            int root = !strcmp(real, "/");
            free(real);
            if (root) {
                struct stat ls;
                if (lstat(ops[i], &ls) == 0 && !S_ISLNK(ls.st_mode)) {
                    fo_err("it is dangerous to operate recursively on '%s'%s", ops[i], strcmp(ops[i], "/") ? " (same as '/')" : "");
                    fo_err("use --no-preserve-root to override this failsafe");
                    continue;
                }
            }
        }
        rm_one(ops[i], flags);
    }
    return fo_status;
}

/* ---- mv */
int mv_main(int argc, char **argv)
{
    int i, nops = 0, only = 0, force = 0, noclobber = 0, ask = 0, update = 0, verbose = 0, no_target_dir = 0;
    const char *target = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    int single = 0;
    fo_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (a[1] == '-') {
            if (!strcmp(a, "--force")) force = 1, ask = noclobber = 0;
            else if (!strcmp(a, "--no-clobber")) noclobber = 1, ask = 0;
            else if (!strcmp(a, "--interactive")) ask = 1, noclobber = 0;
            else if (!strcmp(a, "--update") || !strncmp(a, "--update=", 9)) update = 1;
            else if (!strcmp(a, "--verbose")) verbose = 1;
            else if (!strcmp(a, "--no-target-directory")) no_target_dir = 1;
            else if (!strncmp(a, "--target-directory=", 19)) target = a + 19;
            else if (!strcmp(a, "--strip-trailing-slashes")) ;
            else
                fo_fail("unrecognized option '%s'", a);
            continue;
        }
        for (p = a + 1; *p; p++)
            switch (*p) {
            case 'f': force = 1, ask = noclobber = 0; break;
            case 'n': noclobber = 1, ask = 0; break;
            case 'i': ask = 1, noclobber = 0; break;
            case 'u': update = 1; break;
            case 'v': verbose = 1; break;
            case 'T': no_target_dir = 1; break;
            case 't':
                if (!(target = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0))
                    fo_fail("option requires an argument -- 't'");
                p = "x";
                break;
            default: fo_fail("invalid option -- '%c'", *p);
            }
    }
    (void)force;
    if (!nops)
        fo_fail("missing file operand");
    if (!target) {
        if (nops == 1)
            fo_fail("missing destination file operand after '%s'", ops[0]);
        target = ops[--nops];
        if (no_target_dir || !fo_isdir(target)) {
            if (nops > 1)
                fo_fail(no_target_dir ? "extra operand '%s'" : "target '%s': %s", no_target_dir ? (nops > 2 ? ops[2] : target) : target,
                        access(target, F_OK) == 0 ? "Not a directory" : strerror(errno));
            single = 1;
        }
    } else if (!fo_isdir(target))
        fo_fail("target directory '%s': %s", target, access(target, F_OK) == 0 ? "Not a directory" : strerror(errno));
    for (i = 0; i < nops; i++) {
        char *to = single ? xstrdup(target) : fo_join(target, fo_base(ops[i]));
        struct stat s, d;
        int have_d;
        if (lstat(ops[i], &s) < 0) {
            fo_err("cannot stat '%s': %s", ops[i], strerror(errno));
            free(to);
            continue;
        }
        have_d = lstat(to, &d) == 0;
        if (have_d && s.st_dev == d.st_dev && s.st_ino == d.st_ino) {
            fo_err("'%s' and '%s' are the same file", ops[i], to);
            free(to);
            continue;
        }
        if (have_d) {
            if (noclobber) {
                free(to);
                continue;
            }
            if (update && (d.st_mtim.tv_sec > s.st_mtim.tv_sec || (d.st_mtim.tv_sec == s.st_mtim.tv_sec && d.st_mtim.tv_nsec >= s.st_mtim.tv_nsec))) {
                free(to);
                continue;
            }
            if (ask && !fo_ask("overwrite '%s'? ", to)) {
                fo_status = 1;
                free(to);
                continue;
            }
            if (S_ISDIR(d.st_mode) && !S_ISDIR(s.st_mode)) {
                fo_err("cannot overwrite directory '%s' with non-directory '%s'", to, ops[i]);
                free(to);
                continue;
            }
            if (!S_ISDIR(d.st_mode) && S_ISDIR(s.st_mode)) {
                fo_err("cannot overwrite non-directory '%s' with directory '%s'", to, ops[i]);
                free(to);
                continue;
            }
        }
        if (rename(ops[i], to) == 0) {
            if (verbose)
                printf("renamed '%s' -> '%s'\n", ops[i], to);
        } else if (errno == EXDEV) {
            /* another file system: a copy with everything kept, then the original goes */
            if (cp_one(ops[i], to, C_REC | C_NODEREF | C_MODE | C_TIMES | C_OWNER | C_FORCE | C_MOVE, 1, 0) == 0) {
                if (verbose)
                    printf("copied '%s' -> '%s'\n", ops[i], to);
                if (rm_one(ops[i], R_REC | R_FORCE) == 0 && verbose)
                    printf("removed '%s'\n", ops[i]);
            }
        } else if (errno == EINVAL && S_ISDIR(s.st_mode))
            fo_err("cannot move '%s' to a subdirectory of itself, '%s'", ops[i], to);
        else if ((errno == ENOTEMPTY || errno == EEXIST) && have_d)
            fo_err("cannot move '%s' to '%s': Directory not empty", ops[i], to);
        else
            fo_err("cannot move '%s' to '%s': %s", ops[i], to, strerror(errno));
        free(to);
    }
    return fo_status;
}

/* ---- mkdir [-p] [-m MODE] [-v] DIR...        rmdir [-p] [-v] [--ignore-fail-on-non-empty] DIR... */
int mkdir_main(int argc, char **argv)
{
    int i, parents = 0, verbose = 0, nops = 0, only = 0, mode = -1;
    const char *mspec = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    mode_t um = umask(0);
    umask(um);
    fo_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strcmp(a, "--parents")) parents = 1;
        else if (!strcmp(a, "--verbose")) verbose = 1;
        else if (!strncmp(a, "--mode=", 7)) mspec = a + 7;
        else if (a[1] == '-')
            fo_fail("unrecognized option '%s'", a);
        else
            for (p = a + 1; *p; p++) {
                if (*p == 'p') parents = 1;
                else if (*p == 'v') verbose = 1;
                else if (*p == 'Z') ;
                else if (*p == 'm') {
                    if (!(mspec = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0))
                        fo_fail("option requires an argument -- 'm'");
                    break;
                } else
                    fo_fail("invalid option -- '%c'", *p);
            }
    }
    if (mspec && (mode = box_parse_mode(mspec, 0777, 1)) < 0)
        fo_fail("invalid mode '%s'", mspec);
    if (!nops)
        fo_fail("missing operand");
    for (i = 0; i < nops; i++) {
        char *path = xstrdup(ops[i]), *p;
        struct stat s;
        int failed = 0;
        if (parents)
            for (p = path + 1; *p && !failed; p++) {
                if (*p != '/' || p[-1] == '/')
                    continue;
                *p = 0;
                /* (those on the way can be gone through by their owner whatever the umask says) */
                if (mkdir(path, 0777) == 0) {
                    if (um & 0300)
                        chmod(path, (0777 & ~um) | 0300);
                    if (verbose)
                        printf("mkdir: created directory '%s'\n", path);
                } else {
                    int e = errno;
                    if (stat(path, &s) < 0) {
                        fo_err("cannot create directory '%s': %s", path, strerror(e));
                        failed = 1;
                    } else if (!S_ISDIR(s.st_mode)) {
                        fo_err("cannot create directory '%s': Not a directory", path);
                        failed = 1;
                    }
                }
                *p = '/';
            }
        if (failed) {
            free(path);
            continue;
        }
        if (mkdir(path, mode >= 0 ? (mode_t)mode & 0777 : 0777) < 0) {
            int e = errno;
            if (!(parents && stat(path, &s) == 0 && S_ISDIR(s.st_mode)))
                fo_err("cannot create directory '%s': %s", ops[i], strerror(e));
        } else {
            if (mode >= 0)
                chmod(path, (mode_t)mode); /* (the mode asked for is not cut by the umask) */
            if (verbose)
                printf("mkdir: created directory '%s'\n", ops[i]);
        }
        free(path);
    }
    return fo_status;
}
int rmdir_main(int argc, char **argv)
{
    int i, parents = 0, verbose = 0, ignore = 0, nops = 0, only = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    fo_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strcmp(a, "--parents")) parents = 1;
        else if (!strcmp(a, "--verbose")) verbose = 1;
        else if (!strcmp(a, "--ignore-fail-on-non-empty")) ignore = 1;
        else if (a[1] == '-')
            fo_fail("unrecognized option '%s'", a);
        else
            for (p = a + 1; *p; p++) {
                if (*p == 'p') parents = 1;
                else if (*p == 'v') verbose = 1;
                else
                    fo_fail("invalid option -- '%c'", *p);
            }
    }
    if (!nops)
        fo_fail("missing operand");
    for (i = 0; i < nops; i++) {
        char *path = xstrdup(ops[i]), *sl;
        for (;;) {
            size_t n = strlen(path);
            while (n > 1 && path[n - 1] == '/')
                path[--n] = 0;
            if (verbose)
                printf("rmdir: removing directory, '%s'\n", path);
            if (rmdir(path) < 0) {
                if (!(ignore && (errno == ENOTEMPTY || errno == EEXIST)))
                    fo_err("failed to remove %s'%s': %s", strcmp(path, ops[i]) && parents ? "directory " : "", path, strerror(errno));
                break;
            }
            if (!parents || !(sl = strrchr(path, '/')) || sl == path)
                break;
            *sl = 0;
        }
        free(path);
    }
    return fo_status;
}

/* ---- ln [-s] [-f] [-n] [-r] [-v] [-T] [-t DIR] TARGET... [LINK|DIR] */
static char *ln_canon_dir(const char *path)
{
    /* the directory of path with no links in it, and its last part as it is */
    char *copy = xstrdup(path), *sl = strrchr(copy, '/'), *dir, *out;
    const char *last = sl ? sl + 1 : copy;
    if (sl) {
        *sl = 0;
        dir = realpath(*copy ? copy : "/", 0);
    } else
        dir = realpath(".", 0);
    if (!dir) {
        free(copy);
        return 0;
    }
    out = fo_join(dir, last);
    free(dir);
    free(copy);
    return out;
}
static char *ln_relative(const char *target, const char *linkpath)
{
    char *t = realpath(target, 0), *l = ln_canon_dir(linkpath), *out;
    Buf b;
    size_t i = 0, last = 0;
    const char *p;
    if (!t)
        t = ln_canon_dir(target);
    if (!t || !l)
        return xstrdup(target);
    memset(&b, 0, sizeof b);
    while (t[i] && t[i] == l[i]) {
        if (t[i] == '/')
            last = i;
        i++;
    }
    if (!t[i] && l[i] == '/')
        last = i;
    for (p = l + last + 1; *p; p++)
        if (*p == '/')
            bputs(&b, "../");
    p = t + last;
    while (*p == '/')
        p++;
    bputs(&b, p);
    if (!b.n)
        bputc(&b, '.');
    else if (b.s[b.n - 1] == '/')
        b.n--;
    out = xstrdup(bstr(&b));
    free(b.s);
    free(t);
    free(l);
    return out;
}
int ln_main(int argc, char **argv)
{
    int i, sym = 0, force = 0, nofollow = 0, relative = 0, verbose = 0, no_target_dir = 0, nops = 0, only = 0, single = 0, ask = 0, logical = 0;
    const char *target = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    fo_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (a[1] == '-') {
            if (!strcmp(a, "--symbolic")) sym = 1;
            else if (!strcmp(a, "--force")) force = 1;
            else if (!strcmp(a, "--no-dereference")) nofollow = 1;
            else if (!strcmp(a, "--relative")) relative = 1;
            else if (!strcmp(a, "--verbose")) verbose = 1;
            else if (!strcmp(a, "--interactive")) ask = 1;
            else if (!strcmp(a, "--logical")) logical = 1;
            else if (!strcmp(a, "--physical")) logical = 0;
            else if (!strcmp(a, "--no-target-directory")) no_target_dir = 1;
            else if (!strncmp(a, "--target-directory=", 19)) target = a + 19;
            else
                fo_fail("unrecognized option '%s'", a);
            continue;
        }
        for (p = a + 1; *p; p++)
            switch (*p) {
            case 's': sym = 1; break;
            case 'f': force = 1; break;
            case 'n': case 'h': nofollow = 1; break;
            case 'r': relative = 1; break;
            case 'v': verbose = 1; break;
            case 'i': ask = 1; break;
            case 'L': logical = 1; break;
            case 'P': logical = 0; break;
            case 'T': no_target_dir = 1; break;
            case 't':
                if (!(target = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0))
                    fo_fail("option requires an argument -- 't'");
                p = "x";
                break;
            default: fo_fail("invalid option -- '%c'", *p);
            }
    }
    if (!nops)
        fo_fail("missing file operand");
    if (relative && !sym)
        fo_fail("cannot do --relative without --symbolic");
    if (!target) {
        struct stat ls;
        if (nops == 1)
            target = ".";
        else {
            target = ops[--nops];
            if (no_target_dir || !fo_isdir(target) || (nofollow && lstat(target, &ls) == 0 && S_ISLNK(ls.st_mode))) {
                if (nops > 1)
                    fo_fail(no_target_dir ? "extra operand '%s'" : "target '%s': %s", no_target_dir ? ops[1] : target,
                            access(target, F_OK) == 0 ? "Not a directory" : strerror(errno));
                single = 1;
            }
        }
    } else if (!fo_isdir(target))
        fo_fail(access(target, F_OK) == 0 ? "target '%s': Not a directory" : "failed to access '%s': %s", target, strerror(errno));
    for (i = 0; i < nops; i++) {
        char *to = single ? xstrdup(target) : fo_join(target, fo_base(ops[i])), *what = relative ? ln_relative(ops[i], to) : xstrdup(ops[i]);
        struct stat d, s;
        int r;
        if (!sym) {
            if ((logical ? stat(ops[i], &s) : lstat(ops[i], &s)) < 0) {
                fo_err("failed to access '%s': %s", ops[i], strerror(errno));
                goto next;
            }
            if (S_ISDIR(s.st_mode)) {
                fo_err("%s: hard link not allowed for directory", ops[i]);
                goto next;
            }
        }
        if (lstat(to, &d) == 0) {
            struct stat src;
            if ((force || ask) && (sym ? stat(ops[i], &src) == 0 : (src = s, 1)) && d.st_dev == src.st_dev && d.st_ino == src.st_ino) {
                /* the same name in the same directory cannot be both; another name of the same file already is the link asked for */
                char *x = ln_canon_dir(ops[i]), *y = ln_canon_dir(to);
                int same = x && y && !strcmp(x, y);
                free(x);
                free(y);
                if (same) {
                    fo_err("'%s' and '%s' are the same file", ops[i], to);
                    goto next;
                }
                if (!sym)
                    goto next;
            }
            if (ask && !fo_ask("replace '%s'? ", to)) {
                fo_status = 1;
                goto next;
            }
            if (force || ask) {
                if (S_ISDIR(d.st_mode)) {
                    fo_err("%s: cannot overwrite directory", to);
                    goto next;
                }
                unlink(to);
            }
        }
        r = sym ? symlink(what, to) : linkat(AT_FDCWD, ops[i], AT_FDCWD, to, logical ? AT_SYMLINK_FOLLOW : 0);
        if (r < 0) {
            int e = errno;
            if (sym)
                fo_err("failed to create symbolic link '%s'%s: %s", to, *what ? "" : " -> ''", strerror(e));
            else if (e == EEXIST)
                fo_err("failed to create hard link '%s': %s", to, strerror(e));
            else
                fo_err("failed to create hard link '%s' => '%s': %s", to, ops[i], strerror(e));
        }
        else if (verbose)
            printf("'%s' %s '%s'\n", to, sym ? "->" : "=>", what);
    next:
        free(to);
        free(what);
    }
    return fo_status;
}

/* ---- chmod [-R] [-v] [-c] [-f] [--reference=FILE] MODE FILE... */
static void mode_letters(mode_t m, char *s)
{
    s[0] = m & 0400 ? 'r' : '-', s[1] = m & 0200 ? 'w' : '-';
    s[2] = m & S_ISUID ? (m & 0100 ? 's' : 'S') : m & 0100 ? 'x' : '-';
    s[3] = m & 040 ? 'r' : '-', s[4] = m & 020 ? 'w' : '-';
    s[5] = m & S_ISGID ? (m & 010 ? 's' : 'S') : m & 010 ? 'x' : '-';
    s[6] = m & 04 ? 'r' : '-', s[7] = m & 02 ? 'w' : '-';
    s[8] = m & S_ISVTX ? (m & 01 ? 't' : 'T') : m & 01 ? 'x' : '-';
    s[9] = 0;
}
static void chmod_one(const char *path, const char *spec, int ref_mode, int rec, int verbose, int quiet, int is_arg)
{
    struct stat s;
    int mode;
    char a[12], b[12];
    if (lstat(path, &s) < 0) {
        if (!quiet)
            fo_err("cannot access '%s': %s", path, strerror(errno));
        else
            fo_status = 1;
        return;
    }
    if (S_ISLNK(s.st_mode)) {
        /* a link met in a tree is left alone; one named is followed */
        if (!is_arg) {
            if (verbose == 2)
                printf("neither symbolic link '%s' nor referent has been changed\n", path);
            return;
        }
        if (stat(path, &s) < 0) {
            if (!quiet)
                fo_err("cannot operate on dangling symlink '%s'", path);
            else
                fo_status = 1;
            return;
        }
    }
    mode = ref_mode >= 0 ? ref_mode : box_parse_mode(spec, (int)(s.st_mode & 07777), S_ISDIR(s.st_mode));
    if (mode < 0)
        fo_fail("invalid mode: '%s'", spec);
    mode_letters(s.st_mode, a);
    mode_letters((mode_t)mode, b);
    if (chmod(path, (mode_t)mode) < 0) {
        if (!quiet)
            fo_err("changing permissions of '%s': %s", path, strerror(errno));
        else
            fo_status = 1;
        if (verbose == 2)
            printf("failed to change mode of '%s' from %04o (%s) to %04o (%s)\n", path, (unsigned)(s.st_mode & 07777), a, (unsigned)mode, b);
    } else if ((mode_t)mode != (s.st_mode & 07777)) {
        if (verbose)
            printf("mode of '%s' changed from %04o (%s) to %04o (%s)\n", path, (unsigned)(s.st_mode & 07777), a, (unsigned)mode, b);
    } else if (verbose == 2)
        printf("mode of '%s' retained as %04o (%s)\n", path, (unsigned)mode, b);
    if (rec && S_ISDIR(s.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *de;
        char **names = 0;
        size_t n = 0, i;
        if (!d) {
            if (!quiet)
                fo_err("cannot read directory '%s': %s", path, strerror(errno));
            else
                fo_status = 1;
            return;
        }
        while ((de = readdir(d)) != 0) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            names = xrealloc(names, (n + 1) * sizeof *names);
            names[n++] = fo_join(path, de->d_name);
        }
        closedir(d);
        for (i = 0; i < n; i++) {
            chmod_one(names[i], spec, ref_mode, rec, verbose, quiet, 0);
            free(names[i]);
        }
        free(names);
    }
}
int chmod_main(int argc, char **argv)
{
    int i, rec = 0, verbose = 0, quiet = 0, nops = 0, only = 0, ref_mode = -1;
    const char *spec = 0;
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    fo_status = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        /* (-x, -rw, -w,+r are modes, not options) */
        if (only || a[0] != '-' || !a[1] || (!spec && ref_mode < 0 && a[1] != '-' && strchr("rwxXstugo", a[1]) && a[1] != 'v' && a[1] != 'c' && a[1] != 'f' &&
                                             a[1] != 'R')) {
            if (!spec && ref_mode < 0)
                spec = a;
            else
                ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) { only = 1; continue; }
        if (!strcmp(a, "--recursive")) rec = 1;
        else if (!strcmp(a, "--verbose")) verbose = 2;
        else if (!strcmp(a, "--changes")) verbose = verbose ? verbose : 1;
        else if (!strcmp(a, "--quiet") || !strcmp(a, "--silent")) quiet = 1;
        else if (!strcmp(a, "--preserve-root") || !strcmp(a, "--no-preserve-root")) ;
        else if (!strncmp(a, "--reference=", 12)) {
            struct stat s;
            if (stat(a + 12, &s) < 0)
                fo_fail("failed to get attributes of '%s': %s", a + 12, strerror(errno));
            ref_mode = (int)(s.st_mode & 07777);
        } else if (a[1] == '-')
            fo_fail("unrecognized option '%s'", a);
        else
            for (p = a + 1; *p; p++) {
                if (*p == 'R') rec = 1;
                else if (*p == 'v') verbose = 2;
                else if (*p == 'c') verbose = verbose ? verbose : 1;
                else if (*p == 'f') quiet = 1;
                else
                    fo_fail("invalid option -- '%c'", *p);
            }
    }
    if (!spec && ref_mode < 0)
        fo_fail("missing operand");
    if (!nops)
        fo_fail("missing operand after '%s'", spec ? spec : "--reference");
    if (spec && box_parse_mode(spec, 0, 0) < 0)
        fo_fail("invalid mode: '%s'", spec);
    for (i = 0; i < nops; i++)
        chmod_one(ops[i], spec, ref_mode, rec, verbose, quiet, 1);
    return fo_status;
}

/* ---- mktemp [-d] [-u] [-q] [-p DIR] [-t] [--suffix=SUF] [TEMPLATE] */
int mktemp_main(int argc, char **argv)
{
    int i, dir = 0, dry = 0, tflag = 0, quiet = 0, tries, ntmpl = 0, base_given = 0;
    const char *tmpl = 0, *base = 0, *suffix = "";
    char *path, *x, *shown = 0;
    size_t nx, k, sl;
    static const char letters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-d") || !strcmp(a, "--directory")) dir = 1;
        else if (!strcmp(a, "-u") || !strcmp(a, "--dry-run")) dry = 1;
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) quiet = 1;
        else if (!strcmp(a, "-t")) tflag = 1;
        else if (!strcmp(a, "-du") || !strcmp(a, "-ud")) dir = dry = 1;
        else if (!strcmp(a, "-dt") || !strcmp(a, "-td")) dir = tflag = 1;
        else if (!strcmp(a, "-dq") || !strcmp(a, "-qd")) dir = quiet = 1;
        else if (!strcmp(a, "-p") && i + 1 < argc) base = argv[++i], tflag = 1, base_given = 1;
        else if (!strncmp(a, "-p", 2) && a[2]) base = a + 2, tflag = 1, base_given = 1;
        else if (!strncmp(a, "--tmpdir", 8)) {
            tflag = 1, base_given = 1;
            if (a[8] == '=')
                base = a + 9;
        } else if (!strncmp(a, "--suffix=", 9)) suffix = a + 9;
        else if (!strcmp(a, "--suffix") && i + 1 < argc) suffix = argv[++i];
        else if (!strcmp(a, "--")) ;
        else if (a[0] == '-' && a[1] == '-')
            fo_fail("unrecognized option '%s'", a);
        else if (a[0] == '-' && a[1])
            fo_fail("invalid option -- '%c'", a[1]);
        else {
            tmpl = a;
            if (++ntmpl > 1)
                fo_fail("too many templates");
        }
    }
    if (!tmpl) {
        tmpl = "tmp.XXXXXXXXXX";
        tflag = 1;
    }
    if (strchr(suffix, '/'))
        fo_fail("invalid suffix '%s', contains directory separator", suffix);
    if (tflag) {
        if (!base || !*base)
            base = getenv("TMPDIR");
        if (!base || !*base)
            base = "/tmp";
        if (strchr(tmpl, '/') && !base_given)
            fo_fail("invalid template, '%s', contains directory separator", tmpl);
        if (tmpl[0] == '/')
            fo_fail("invalid template, '%s'; with --tmpdir, it may not be absolute", tmpl);
        path = fo_join(base, tmpl);
        shown = xstrdup(path);
    } else
        path = xstrdup(tmpl);
    /* the last run of X in the template is what changes; a suffix may follow it in the template itself */
    sl = strlen(suffix);
    x = strrchr(path, 'X');
    if (*suffix && x && x[1])
        fo_fail("with --suffix, template '%s' must end in X", tmpl);
    nx = 0;
    if (x)
        while (x - nx >= path && x[-(long)nx] == 'X')
            nx++;
    if (nx < 3)
        fo_fail("too few X's in template '%s'", tmpl);
    path = xrealloc(path, strlen(path) + sl + 1);
    x = strrchr(path, 'X');
    strcat(path, suffix);
    x -= nx - 1;
    {
        unsigned long long seed;
        struct timespec ts;
        int fd = open("/dev/urandom", O_RDONLY);
        clock_gettime(CLOCK_REALTIME, &ts);
        seed = (unsigned long long)ts.tv_nsec * 6364136223846793005ULL ^ (unsigned long long)getpid() << 32 ^ (unsigned long long)ts.tv_sec;
        if (fd >= 0) {
            unsigned long long r;
            if (read(fd, &r, sizeof r) == (long)sizeof r)
                seed ^= r;
            close(fd);
        }
        for (tries = 0; tries < 1000; tries++) {
            int r;
            for (k = 0; k < nx; k++) {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                x[k] = letters[(seed >> 33) % 62];
            }
            if (dry) {
                struct stat s;
                if (lstat(path, &s) < 0)
                    break;
                continue;
            }
            r = dir ? mkdir(path, 0700) : open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
            if (r >= 0) {
                if (!dir)
                    close(r);
                break;
            }
            if (errno != EEXIST) {
                if (quiet)
                    return 1;
                fo_fail("failed to create %s via template '%s': %s", dir ? "directory" : "file", shown ? shown : tmpl, strerror(errno));
            }
        }
        if (tries == 1000)
            fo_fail("failed to create %s via template '%s': File exists", dir ? "directory" : "file", tmpl);
    }
    puts(path);
    return 0;
}
