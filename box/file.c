/* Tools that work on files as a whole: cat rm mkdir rmdir mv cp ln touch chmod ls
   readlink realpath mktemp cmp tee dd stat. */
#include "box.h"

static int copy_fd(int in, int out)
{
    char buf[65536];
    long n;
    while ((n = read(in, buf, sizeof buf)) != 0) {
        char *p = buf;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        while (n > 0) {
            long w = write(out, p, (size_t)n);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                return -1;
            }
            p += w;
            n -= w;
        }
    }
    return 0;
}

int cat_main(int argc, char **argv)
{
    int i = 1, st = 0, fd;
    while (i < argc && argv[i][0] == '-' && argv[i][1] && strcmp(argv[i], "--"))
        i++;
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    fflush(stdout);
    if (i >= argc)
        return copy_fd(0, 1) < 0;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "-"))
            fd = 0;
        else if ((fd = open(argv[i], O_RDONLY)) < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
            continue;
        }
        if (copy_fd(fd, 1) < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
        }
        if (fd)
            close(fd);
    }
    return st;
}

static char *joinpath(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    char *s = xmalloc(n + strlen(name) + 2);
    strcpy(s, dir);
    if (n && dir[n - 1] != '/')
        s[n++] = '/';
    strcpy(s + n, name);
    return s;
}

static const char *base_of(const char *path)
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

static int isdir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int rm_path(const char *path, int rec, int force)
{
    struct stat st;
    int r = 0;
    if (lstat(path, &st) < 0) {
        if (force && (errno == ENOENT || errno == ENOTDIR))
            return 0;
        warn("%s: %s", path, strerror(errno));
        return 1;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d;
        struct dirent *de;
        char **names = 0;
        int n = 0, i;
        if (!rec) {
            warn("%s: is a directory", path);
            return 1;
        }
        d = opendir(path);
        if (d) {
            while ((de = readdir(d)) != 0) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                names = xrealloc(names, (size_t)(n + 1) * sizeof *names);
                names[n++] = joinpath(path, de->d_name);
            }
            closedir(d);
        }
        for (i = 0; i < n; i++) {
            r |= rm_path(names[i], rec, force);
            free(names[i]);
        }
        free(names);
        if (rmdir(path) < 0) {
            warn("%s: %s", path, strerror(errno));
            return 1;
        }
        return r;
    }
    if (unlink(path) < 0) {
        if (force && errno == ENOENT)
            return 0;
        warn("%s: %s", path, strerror(errno));
        return 1;
    }
    return 0;
}

int rm_main(int argc, char **argv)
{
    int i, rec = 0, force = 0, st = 0;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 'r' || *p == 'R')
                rec = 1;
            else if (*p == 'f')
                force = 1;
        }
    }
    if (i >= argc && !force)
        die("missing operand");
    for (; i < argc; i++)
        st |= rm_path(argv[i], rec, force);
    return st;
}

static int mkdir_p(char *path, int mode)
{
    char *p;
    struct stat st;
    for (p = path + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            if (mkdir(path, 0777) < 0 && errno != EEXIST && stat(path, &st) < 0) {
                *p = '/';
                return -1;
            }
            *p = '/';
        }
    if (mkdir(path, (mode_t)mode) < 0) {
        int e = errno;
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            return 0;
        errno = e;
        return -1;
    }
    return 0;
}

int mkdir_main(int argc, char **argv)
{
    int i, parents = 0, mode = 0777, st = 0;
    for (i = 1; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (strchr(argv[i], 'p'))
            parents = 1;
        if (strchr(argv[i], 'm')) {
            const char *m = strchr(argv[i], 'm') + 1;
            if (!*m && i + 1 < argc)
                m = argv[++i];
            mode = (int)strtol(m, 0, 8);
        }
    }
    if (i >= argc)
        die("missing operand");
    for (; i < argc; i++) {
        int r = parents ? mkdir_p(argv[i], mode) : mkdir(argv[i], (mode_t)mode);
        if (r < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
        }
    }
    return st;
}

int rmdir_main(int argc, char **argv)
{
    int i, st = 0;
    for (i = 1; i < argc; i++) {
        if (argv[i][0] == '-')
            continue;
        if (rmdir(argv[i]) < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
        }
    }
    return st;
}

#define CP_REC 1
#define CP_LINKS 2 /* copy symbolic links as links */
#define CP_KEEP 4  /* keep times */

static int cp_path(const char *from, const char *to, int flags)
{
    struct stat st;
    int in, out, r;
    if ((flags & CP_LINKS ? lstat(from, &st) : stat(from, &st)) < 0) {
        warn("%s: %s", from, strerror(errno));
        return 1;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        long n = readlink(from, target, sizeof target - 1);
        if (n < 0)
            return 1;
        target[n] = 0;
        unlink(to);
        if (symlink(target, to) < 0) {
            warn("%s: %s", to, strerror(errno));
            return 1;
        }
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d;
        struct dirent *de;
        if (!(flags & CP_REC)) {
            warn("%s is a directory (not copied)", from);
            return 1;
        }
        if (mkdir(to, 0777) < 0 && !isdir(to)) {
            warn("%s: %s", to, strerror(errno));
            return 1;
        }
        d = opendir(from);
        r = 0;
        if (d) {
            while ((de = readdir(d)) != 0) {
                char *a, *b;
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                a = joinpath(from, de->d_name);
                b = joinpath(to, de->d_name);
                r |= cp_path(a, b, flags);
                free(a);
                free(b);
            }
            closedir(d);
        }
        chmod(to, st.st_mode & 07777);
        return r;
    }
    in = open(from, O_RDONLY);
    if (in < 0) {
        warn("%s: %s", from, strerror(errno));
        return 1;
    }
    out = open(to, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if (out < 0) {
        unlink(to);
        out = open(to, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    }
    if (out < 0) {
        warn("%s: %s", to, strerror(errno));
        close(in);
        return 1;
    }
    r = copy_fd(in, out) < 0;
    if (r)
        warn("%s: %s", to, strerror(errno));
    close(in);
    close(out);
    if (flags & CP_KEEP) {
        struct timeval tv[2];
        tv[0].tv_sec = st.st_atime;
        tv[0].tv_usec = 0;
        tv[1].tv_sec = st.st_mtime;
        tv[1].tv_usec = 0;
        utimes(to, tv);
        chmod(to, st.st_mode & 07777);
    }
    return r;
}

int cp_main(int argc, char **argv)
{
    int i, flags = 0, st = 0;
    const char *dest;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 'r' || *p == 'R')
                flags |= CP_REC | CP_LINKS; /* (links in a tree are copied as links unless -L follows) */
            else if (*p == 'L')
                flags &= ~CP_LINKS;
            else if (*p == 'a')
                flags |= CP_REC | CP_LINKS | CP_KEEP;
            else if (*p == 'd' || *p == 'P')
                flags |= CP_LINKS;
            else if (*p == 'p')
                flags |= CP_KEEP;
        }
    }
    if (argc - i < 2)
        die("missing operand");
    dest = argv[argc - 1];
    if (argc - i > 2 && !isdir(dest))
        die("%s: not a directory", dest);
    for (; i < argc - 1; i++) {
        if (isdir(dest)) {
            char *to = joinpath(dest, base_of(argv[i]));
            st |= cp_path(argv[i], to, flags);
            free(to);
        } else
            st |= cp_path(argv[i], dest, flags);
    }
    return st;
}

int mv_main(int argc, char **argv)
{
    int i, st = 0;
    const char *dest;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++)
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
    if (argc - i < 2)
        die("missing operand");
    dest = argv[argc - 1];
    if (argc - i > 2 && !isdir(dest))
        die("%s: not a directory", dest);
    for (; i < argc - 1; i++) {
        char *to = isdir(dest) ? joinpath(dest, base_of(argv[i])) : xstrdup(dest);
        if (rename(argv[i], to) < 0) {
            if (errno == EXDEV) {
                if (cp_path(argv[i], to, CP_REC | CP_LINKS | CP_KEEP) || rm_path(argv[i], 1, 1))
                    st = 1;
            } else {
                warn("%s: %s", argv[i], strerror(errno));
                st = 1;
            }
        }
        free(to);
    }
    return st;
}

int ln_main(int argc, char **argv)
{
    int i, sym = 0, force = 0, nofollow = 0, st = 0;
    const char *dest;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 's')
                sym = 1;
            else if (*p == 'f')
                force = 1;
            else if (*p == 'n' || *p == 'T' || *p == 'h')
                nofollow = 1;
        }
    }
    if (argc - i < 1)
        die("missing operand");
    dest = argc - i == 1 ? "." : argv[argc - 1];
    if (argc - i == 1)
        argc++;
    for (; i < argc - 1; i++) {
        struct stat ls;
        int todir = isdir(dest) && !(nofollow && lstat(dest, &ls) == 0 && S_ISLNK(ls.st_mode));
        char *to = todir ? joinpath(dest, base_of(argv[i])) : xstrdup(dest);
        if (force)
            unlink(to);
        if ((sym ? symlink(argv[i], to) : link(argv[i], to)) < 0) {
            warn("%s: %s", to, strerror(errno));
            st = 1;
        }
        free(to);
    }
    return st;
}

/* touch [-acmh] [-r FILE | -d WHEN | -t [[CC]YY]MMDDhhmm[.ss]] FILE...: the times of files, now or as given; a file
   that is not there is made (not with -c). -a / -m: only the time of access / of change. -h: a link itself. */
int touch_main(int argc, char **argv)
{
    int i, st = 0, create = 1, fd, aonly = 0, monly = 0, nofollow = 0, given = 0, only_ops = 0, nops = 0;
    struct timespec ts[2];
    char **ops = xmalloc((size_t)(argc + 1) * sizeof *ops);
    ts[0].tv_sec = ts[1].tv_sec = 0;
    ts[0].tv_nsec = ts[1].tv_nsec = UTIME_NOW;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p, *v = 0;
        int kind = 0;
        if (only_ops || a[0] != '-' || !a[1]) {
            ops[nops++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            only_ops = 1;
            continue;
        }
        if (a[1] == '-') {
            const char *eq = strchr(a, '=');
            if (!strcmp(a, "--no-create"))
                create = 0;
            else if (!strcmp(a, "--no-dereference"))
                nofollow = 1;
            else if (!strncmp(a, "--reference", 11) || !strncmp(a, "--date", 6)) {
                kind = a[2] == 'r' ? 'r' : 'd';
                v = eq ? eq + 1 : i + 1 < argc ? argv[++i] : 0;
            } else if (!strncmp(a, "--time=", 7)) {
                if (a[7] == 'a' || a[7] == 'u')
                    aonly = 1;
                else
                    monly = 1;
            } else
                die("unknown option %s", a);
        } else
            for (p = a + 1; *p && !kind; p++) {
                switch (*p) {
                case 'c': create = 0; break;
                case 'a': aonly = 1; break;
                case 'm': monly = 1; break;
                case 'h': nofollow = 1; break;
                case 'f': break;
                case 'r': case 'd': case 't':
                    kind = *p;
                    v = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                    break;
                default: die("unknown option -%c", *p);
                }
            }
        if (!kind)
            continue;
        if (!v)
            die("option -%c needs an argument", kind);
        given = 1;
        if (kind == 'r') {
            struct stat rs;
            if ((nofollow ? lstat(v, &rs) : stat(v, &rs)) < 0)
                die("%s: %s", v, strerror(errno));
            ts[0] = rs.st_atim;
            ts[1] = rs.st_mtim;
        } else if (kind == 'd') {
            time_t t;
            long ns;
            if (!box_getdate(v, time(0), &t, &ns))
                die("invalid date '%s'", v);
            ts[0].tv_sec = ts[1].tv_sec = t;
            ts[0].tv_nsec = ts[1].tv_nsec = ns;
        } else {
            /* [[CC]YY]MMDDhhmm[.ss] */
            const char *dot = strchr(v, '.');
            size_t n = dot ? (size_t)(dot - v) : strlen(v), k;
            time_t now = time(0), t;
            struct tm tm = *localtime(&now);
            int f[6], nf = 0;
            for (k = 0; k < n; k++)
                if (!isdigit((unsigned char)v[k]))
                    die("invalid date format '%s'", v);
            if ((n != 8 && n != 10 && n != 12) || (dot && (strlen(dot) != 3 || !isdigit((unsigned char)dot[1]) || !isdigit((unsigned char)dot[2]))))
                die("invalid date format '%s'", v);
            for (k = 0; k < n; k += 2)
                f[nf++] = (v[k] - '0') * 10 + (v[k + 1] - '0');
            if (n == 12)
                tm.tm_year = f[0] * 100 + f[1] - 1900;
            else if (n == 10)
                tm.tm_year = f[0] < 69 ? f[0] + 100 : f[0];
            tm.tm_mon = f[nf - 4] - 1, tm.tm_mday = f[nf - 3], tm.tm_hour = f[nf - 2], tm.tm_min = f[nf - 1];
            tm.tm_sec = dot ? atoi(dot + 1) : 0;
            tm.tm_isdst = -1;
            if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour > 23 || tm.tm_min > 59 || tm.tm_sec > 61 ||
                (t = mktime(&tm)) == (time_t)-1)
                die("invalid date format '%s'", v);
            ts[0].tv_sec = ts[1].tv_sec = t;
            ts[0].tv_nsec = ts[1].tv_nsec = 0;
        }
    }
    (void)given;
    if (aonly && !monly)
        ts[1].tv_nsec = UTIME_OMIT;
    if (monly && !aonly)
        ts[0].tv_nsec = UTIME_OMIT;
    if (!nops)
        die("usage: touch [-acmh] [-r FILE | -d WHEN | -t STAMP] FILE...");
    for (i = 0; i < nops; i++) {
        if (create && !nofollow) {
            fd = open(ops[i], O_WRONLY | O_CREAT | O_NONBLOCK | O_NOCTTY, 0666);
            if (fd >= 0) {
                if (futimens(fd, ts) < 0) {
                    warn("%s: %s", ops[i], strerror(errno));
                    st = 1;
                }
                close(fd);
                continue;
            }
            /* (a directory, a file that cannot be opened for writing: by its name) */
        }
        if (utimensat(AT_FDCWD, ops[i], ts, nofollow ? AT_SYMLINK_NOFOLLOW : 0) < 0) {
            if (errno == ENOENT && !create)
                continue;
            warn("%s: %s", ops[i], strerror(errno));
            st = 1;
        }
    }
    return st;
}

static int parse_mode(const char *s, int old, int dir)
{
    int mode = old;
    if (isdigit((unsigned char)*s))
        return (int)strtol(s, 0, 8);
    while (*s) {
        int who = 0, op, bits = 0;
        for (; *s && strchr("ugoa", *s); s++)
            who |= *s == 'u' ? 04700 : *s == 'g' ? 02070 : *s == 'o' ? 01007 : 07777;
        if (!who)
            who = 07777 & ~022;
        op = *s;
        if (!op || !strchr("+-=", op))
            return -1;
        for (s++; *s && *s != ','; s++) {
            switch (*s) {
            case 'r': bits |= 0444; break;
            case 'w': bits |= 0222; break;
            case 'x': bits |= 0111; break;
            case 'X':
                if (dir || (old & 0111))
                    bits |= 0111;
                break;
            case 's': bits |= 06000; break;
            case 't': bits |= 01000; break;
            default: return -1;
            }
        }
        bits &= who;
        if (op == '+')
            mode |= bits;
        else if (op == '-')
            mode &= ~bits;
        else
            mode = (mode & ~(who & 0777)) | bits;
        if (*s == ',')
            s++;
    }
    return mode;
}

/* install [-c] [-p] [-s] [-D] [-m MODE] [-o OWNER] [-g GROUP] FILE... DEST | -t DIR FILE... | -d DIR...: copy files into
   place with a mode (0755 unless said), or make directories with their parents. -s, -o and -g are taken and do nothing. */
int install_main(int argc, char **argv)
{
    int i, dirs = 0, mode = 0755, lead = 0, keep = 0, st = 0;
    const char *dest = 0, *tdir = 0;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 'd')
                dirs = 1;
            else if (*p == 'D')
                lead = 1;
            else if (*p == 'p')
                keep = CP_KEEP;
            else if (*p == 'm' || *p == 'o' || *p == 'g' || *p == 't') {
                const char *v = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!v)
                    die("-%c: missing argument", *p);
                if (*p == 'm')
                    mode = parse_mode(v, 0, 0);
                else if (*p == 't')
                    tdir = v;
                break;
            } else if (*p != 'c' && *p != 's' && *p != 'v')
                die("unknown option -%c", *p);
        }
    }
    if (dirs) {
        if (i >= argc)
            die("missing operand");
        for (; i < argc; i++) {
            char *d = xstrdup(argv[i]);
            if (mkdir_p(d, 0755) < 0 || chmod(d, (mode_t)mode) < 0) {
                warn("%s: %s", argv[i], strerror(errno));
                st = 1;
            }
            free(d);
        }
        return st;
    }
    if (!tdir) {
        if (argc - i < 2)
            die("missing operand");
        dest = argv[--argc];
        if (argc - i > 1 && !isdir(dest))
            die("%s: not a directory", dest);
    } else {
        if (i >= argc)
            die("missing operand");
        dest = tdir;
        if (lead) {
            char *d = xstrdup(dest);
            mkdir_p(d, 0755);
            free(d);
        }
    }
    for (; i < argc; i++) {
        char *to = isdir(dest) ? joinpath(dest, base_of(argv[i])) : xstrdup(dest);
        if (lead && !tdir) {
            char *d = xstrdup(to), *sl = strrchr(d, '/');
            if (sl && sl != d) {
                *sl = 0;
                mkdir_p(d, 0755);
            }
            free(d);
        }
        unlink(to); /* (a new file: a running program or a link that was there stays as it was) */
        if (cp_path(argv[i], to, keep) != 0 || chmod(to, (mode_t)mode) < 0) {
            if (errno)
                warn("%s: %s", to, strerror(errno));
            st = 1;
        }
        free(to);
    }
    return st;
}

static int chmod_path(const char *path, const char *spec, int rec)
{
    struct stat st;
    int mode, r = 0;
    if (stat(path, &st) < 0) {
        warn("%s: %s", path, strerror(errno));
        return 1;
    }
    mode = parse_mode(spec, (int)(st.st_mode & 07777), S_ISDIR(st.st_mode));
    if (mode < 0)
        die("bad mode %s", spec);
    if (chmod(path, (mode_t)mode) < 0) {
        warn("%s: %s", path, strerror(errno));
        r = 1;
    }
    if (rec && S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *de;
        while (d && (de = readdir(d)) != 0) {
            char *p;
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            p = joinpath(path, de->d_name);
            r |= chmod_path(p, spec, rec);
            free(p);
        }
        if (d)
            closedir(d);
    }
    return r;
}

int chmod_main(int argc, char **argv)
{
    int i = 1, rec = 0, st = 0;
    const char *spec;
    while (i < argc && (!strcmp(argv[i], "-R") || !strcmp(argv[i], "-f")))
        if (!strcmp(argv[i++], "-R"))
            rec = 1;
    if (argc - i < 2)
        die("missing operand");
    spec = argv[i++];
    for (; i < argc; i++)
        st |= chmod_path(argv[i], spec, rec);
    return st;
}

static int cmpname(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void ls_entry(const char *path, const char *name, int lflag)
{
    struct stat st;
    char mode[11], date[32];
    static const char kinds[] = "?pc?d?b?-?l?s???";
    int i;
    struct tm *tm;
    if (!lflag) {
        puts(name);
        return;
    }
    if (lstat(path, &st) < 0) {
        warn("%s: %s", path, strerror(errno));
        return;
    }
    mode[0] = kinds[(st.st_mode >> 12) & 15];
    for (i = 0; i < 9; i++)
        mode[1 + i] = (st.st_mode >> (8 - i)) & 1 ? "rwx"[i % 3] : '-';
    mode[10] = 0;
    tm = localtime(&st.st_mtime);
    strftime(date, sizeof date, "%b %e %H:%M", tm);
    printf("%s %2d %d %d %8ld %s %s", mode, (int)st.st_nlink, (int)st.st_uid, (int)st.st_gid, (long)st.st_size,
           date, name);
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        long n = readlink(path, target, sizeof target - 1);
        if (n > 0) {
            target[n] = 0;
            printf(" -> %s", target);
        }
    }
    putchar('\n');
}

int ls_main(int argc, char **argv)
{
    int i, lflag = 0, dflag = 0, aflag = 0, st = 0, nfiles;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 'l' || *p == 'n')
                lflag = 1;
            else if (*p == 'd')
                dflag = 1;
            else if (*p == 'a' || *p == 'A')
                aflag = *p;
        }
    }
    nfiles = argc - i;
    if (!nfiles) {
        static char *dot[] = { (char *)".", 0 };
        argv = dot;
        i = 0;
        argc = 1;
    }
    for (; i < argc; i++) {
        struct stat s;
        if (lstat(argv[i], &s) < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
            continue;
        }
        if (!dflag && (isdir(argv[i]) && !(lflag && S_ISLNK(s.st_mode)))) {
            DIR *d = opendir(argv[i]);
            struct dirent *de;
            char **names = 0;
            int n = 0, j;
            if (!d) {
                warn("%s: %s", argv[i], strerror(errno));
                st = 1;
                continue;
            }
            while ((de = readdir(d)) != 0) {
                if (de->d_name[0] == '.' && (!aflag || (aflag == 'A' && (!de->d_name[1] || !strcmp(de->d_name, "..")))))
                    continue;
                names = xrealloc(names, (size_t)(n + 1) * sizeof *names);
                names[n++] = xstrdup(de->d_name);
            }
            closedir(d);
            qsort(names, (size_t)n, sizeof *names, cmpname);
            if (nfiles > 1)
                printf("%s:\n", argv[i]);
            for (j = 0; j < n; j++) {
                char *p = joinpath(argv[i], names[j]);
                ls_entry(p, names[j], lflag);
                free(p);
                free(names[j]);
            }
            free(names);
        } else
            ls_entry(argv[i], argv[i], lflag);
    }
    return st;
}

static char *real_path(const char *path)
{
    char buf[4096], *r = realpath(path, buf);
    return r ? xstrdup(r) : 0;
}

int readlink_main(int argc, char **argv)
{
    int i = 1, canon = 0, nl = 1;
    char buf[4096];
    long n;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (strchr(argv[i], 'f') || strchr(argv[i], 'e') || strchr(argv[i], 'm'))
            canon = 1;
        if (strchr(argv[i], 'n'))
            nl = 0;
    }
    if (i >= argc)
        die("missing operand");
    if (canon || !strcmp(argv[0], "realpath")) {
        char *r = real_path(argv[i]);
        if (!r)
            return 1;
        fputs(r, stdout);
    } else {
        n = readlink(argv[i], buf, sizeof buf - 1);
        if (n < 0)
            return 1;
        buf[n] = 0;
        fputs(buf, stdout);
    }
    if (nl)
        putchar('\n');
    return 0;
}

int mktemp_main(int argc, char **argv)
{
    int i, dir = 0, dry = 0, tflag = 0, fd;
    const char *tmpl = 0, *base = 0;
    char *path;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d"))
            dir = 1;
        else if (!strcmp(argv[i], "-u"))
            dry = 1;
        else if (!strcmp(argv[i], "-t"))
            tflag = 1;
        else if (!strcmp(argv[i], "-q"))
            ;
        else if (!strcmp(argv[i], "-p") && i + 1 < argc)
            base = argv[++i];
        else if (!strncmp(argv[i], "--tmpdir", 8)) {
            tflag = 1;
            if (argv[i][8] == '=')
                base = argv[i] + 9;
        } else
            tmpl = argv[i];
    }
    if (!tmpl) {
        tmpl = "tmp.XXXXXXXXXX";
        tflag = 1;
    }
    if ((tflag || base) && !strchr(tmpl, '/')) {
        if (!base)
            base = getenv("TMPDIR");
        if (!base || !*base)
            base = "/tmp";
        path = joinpath(base, tmpl);
    } else
        path = xstrdup(tmpl);
    if (dir) {
        if (!mkdtemp(path))
            die("%s: %s", path, strerror(errno));
        if (dry)
            rmdir(path);
    } else {
        fd = mkstemp(path);
        if (fd < 0)
            die("%s: %s", path, strerror(errno));
        close(fd);
        if (dry)
            unlink(path);
    }
    puts(path);
    return 0;
}

/* all of n bytes unless the file ends; -1 for an error */
static long cmp_read(int fd, char *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        long r = read(fd, buf + got, n - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return -1;
        if (r == 0)
            break;
        got += (size_t)r;
    }
    return (long)got;
}
/* Are two files the same bytes: 1, 0, or -1 when one cannot be read. Blocks are compared; files of different sizes are
   not read. (cmp -s, diff before it loads anything, diff -q) */
int box_same_files(const char *a, const char *b)
{
    int fa = open(a, O_RDONLY), fb = fa < 0 ? -1 : open(b, O_RDONLY), same = 1;
    struct stat sa, sb;
    static char *ba, *bb;
    if (fb < 0) {
        if (fa >= 0)
            close(fa);
        return -1;
    }
    if (fstat(fa, &sa) == 0 && fstat(fb, &sb) == 0) {
        if (sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino)
            goto done;
        if (S_ISREG(sa.st_mode) && S_ISREG(sb.st_mode) && sa.st_size != sb.st_size) {
            same = 0;
            goto done;
        }
    }
    if (!ba)
        ba = xmalloc(1 << 18), bb = xmalloc(1 << 18);
    for (;;) {
        long na = cmp_read(fa, ba, 1 << 18), nb = cmp_read(fb, bb, 1 << 18);
        if (na < 0 || nb < 0) {
            same = -1;
            break;
        }
        if (na != nb || memcmp(ba, bb, (size_t)na)) {
            same = 0;
            break;
        }
        if (na < (1 << 18))
            break;
    }
done:
    close(fa);
    close(fb);
    return same;
}

/* a byte as cat -v shows it (cmp -b) */
static const char *cmp_show(int ch, int which)
{
    static char b[2][8];
    char *p = b[which];
    unsigned c = (unsigned char)ch;
    if (c >= 128)
        *p++ = 'M', *p++ = '-', c -= 128;
    if (c < 32)
        *p++ = '^', c += 64;
    else if (c == 127)
        *p++ = '^', c = '?';
    *p++ = (char)c;
    *p = 0;
    return b[which];
}

/* cmp [-s] [-l] [-b] [-n LIMIT] [-i SKIP[:SKIP2]] FILE1 [FILE2 [SKIP1 [SKIP2]]]: where two files first differ (status 1), or
   with -l every byte that does; -s says nothing. Compared a block at a time. */
int cmp_main(int argc, char **argv)
{
    int i, silent = 0, list = 0, bytes = 0, nops = 0, fd[2], k, differ = 0, width = 1;
    long long limit = -1, skip[2], byte = 0, line = 1;
    const char *ops[4], *name[2];
    char *buf[2];
    struct stat st[2];
    skip[0] = skip[1] = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p, *v;
        if (a[0] != '-' || !a[1] || nops >= 4) {
            if (nops < 4)
                ops[nops++] = a;
            continue;
        }
        if (!strcmp(a, "--silent") || !strcmp(a, "--quiet"))
            silent = 1;
        else if (!strcmp(a, "--verbose"))
            list = 1;
        else if (!strncmp(a, "--bytes=", 8))
            limit = atoll(a + 8);
        else if (!strcmp(a, "--print-bytes"))
            bytes = 1;
        else if (!strncmp(a, "--ignore-initial=", 17)) {
            skip[0] = skip[1] = atoll(a + 17);
            if (strchr(a + 17, ':'))
                skip[1] = atoll(strchr(a + 17, ':') + 1);
        } else if (a[1] == '-')
            die("unknown option %s", a);
        else
            for (p = a + 1; *p; p++) {
                if (*p == 's')
                    silent = 1;
                else if (*p == 'l')
                    list = 1;
                else if (*p == 'b')
                    bytes = 1;
                else if (*p == 'n' || *p == 'i') {
                    v = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                    if (!v)
                        die("option -%c needs an argument", *p);
                    if (*p == 'n')
                        limit = atoll(v);
                    else {
                        skip[0] = skip[1] = atoll(v);
                        if (strchr(v, ':'))
                            skip[1] = atoll(strchr(v, ':') + 1);
                    }
                    break;
                } else
                    die("unknown option -%c", *p);
            }
    }
    if (nops < 1)
        die("usage: cmp [-s] [-l] [-n LIMIT] [-i SKIP] FILE1 [FILE2]");
    name[0] = ops[0];
    name[1] = nops > 1 ? ops[1] : "-";
    for (k = 2; k < nops; k++) {
        if (!isdigit((unsigned char)ops[k][0]) || ops[k][strspn(ops[k], "0123456789")])
            die("invalid --ignore-initial value '%s'", ops[k]);
        skip[k - 2] = atoll(ops[k]);
    }
    for (k = 0; k < 2; k++) {
        fd[k] = strcmp(name[k], "-") ? open(name[k], O_RDONLY) : 0;
        if (fd[k] < 0 || fstat(fd[k], &st[k]) < 0) {
            if (!silent)
                warn("%s: %s", name[k], strerror(errno));
            return 2;
        }
        if (S_ISDIR(st[k].st_mode)) {
            warn("%s: Is a directory", name[k]);
            return 2;
        }
        buf[k] = xmalloc(1 << 18);
        if (skip[k] > 0 && lseek(fd[k], (off_t)skip[k], SEEK_CUR) < 0) {
            long long left = skip[k];
            while (left > 0) {
                long r = cmp_read(fd[k], buf[k], left > (1 << 18) ? (size_t)(1 << 18) : (size_t)left);
                if (r <= 0)
                    break;
                left -= r;
            }
        }
    }
    if (silent && limit < 0 && S_ISREG(st[0].st_mode) && S_ISREG(st[1].st_mode) && st[0].st_size - skip[0] != st[1].st_size - skip[1])
        return 1; /* (not the same length: not read) */
    if (list) {
        long long big = st[0].st_size > st[1].st_size ? st[0].st_size : st[1].st_size;
        for (width = 1; big >= 10; big /= 10)
            width++;
    }
    for (;;) {
        size_t want = 1 << 18, n, j;
        long na, nb;
        if (limit >= 0 && (long long)want > limit - byte)
            want = (size_t)(limit - byte);
        if (!want)
            break;
        na = cmp_read(fd[0], buf[0], want);
        nb = cmp_read(fd[1], buf[1], want);
        if (na < 0 || nb < 0) {
            if (!silent)
                warn("%s: %s", name[na < 0 ? 0 : 1], strerror(errno));
            return 2;
        }
        n = (size_t)(na < nb ? na : nb);
        if (memcmp(buf[0], buf[1], n)) {
            for (j = 0; j < n; j++) {
                if (buf[0][j] == buf[1][j]) {
                    if (buf[0][j] == '\n')
                        line++;
                    continue;
                }
                if (silent)
                    return 1;
                if (!list) {
                    if (bytes)
                        printf("%s %s differ: byte %lld, line %lld is %3o %s %3o %s\n", name[0], name[1], byte + (long long)j + 1, line,
                               (unsigned char)buf[0][j], cmp_show(buf[0][j], 0), (unsigned char)buf[1][j], cmp_show(buf[1][j], 1));
                    else
                        printf("%s %s differ: char %lld, line %lld\n", name[0], name[1], byte + (long long)j + 1, line);
                    return 1;
                }
                if (bytes)
                    printf("%*lld %3o %-4s %3o %s\n", width, byte + (long long)j + 1, (unsigned char)buf[0][j], cmp_show(buf[0][j], 0),
                           (unsigned char)buf[1][j], cmp_show(buf[1][j], 1));
                else
                    printf("%*lld %3o %3o\n", width, byte + (long long)j + 1, (unsigned char)buf[0][j], (unsigned char)buf[1][j]);
                differ = 1;
            }
        } else if (!silent && !list) {
            const char *p = buf[0], *e = buf[0] + n;
            while (p < e && (p = memchr(p, '\n', (size_t)(e - p))) != 0)
                line++, p++;
        }
        byte += (long long)n;
        if (na != nb) {
            if (!silent) {
                fflush(stdout);
                if (byte == 0)
                    fprintf(stderr, "cmp: EOF on %s which is empty\n", name[na < nb ? 0 : 1]);
                else if (list)
                    fprintf(stderr, "cmp: EOF on %s after byte %lld\n", name[na < nb ? 0 : 1], byte);
                else
                    fprintf(stderr, "cmp: EOF on %s after byte %lld, in line %lld\n", name[na < nb ? 0 : 1], byte,
                            line - (byte > 0 && buf[na < nb ? 0 : 1][n - 1] == '\n' ? 1 : 0) + 0);
            }
            return 1;
        }
        if ((size_t)na < want)
            break;
    }
    return differ;
}

int tee_main(int argc, char **argv)
{
    int i = 1, append = 0, n = 0, j, st = 0;
    int fds[64];
    char buf[65536];
    long got;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++)
        if (strchr(argv[i], 'a'))
            append = 1;
    fds[n++] = 1;
    for (; i < argc && n < 64; i++) {
        int fd = open(argv[i], O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0666);
        if (fd < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
        } else
            fds[n++] = fd;
    }
    fflush(stdout);
    while ((got = read(0, buf, sizeof buf)) > 0)
        for (j = 0; j < n; j++) {
            long off = 0, w;
            while (off < got && (w = write(fds[j], buf + off, (size_t)(got - off))) > 0)
                off += w;
        }
    return st;
}

static long dd_num(const char *s)
{
    char *end;
    long v = strtol(s, &end, 10);
    switch (*end) {
    case 'k': case 'K': v *= 1024; break;
    case 'M': v *= 1024 * 1024; break;
    case 'G': v *= 1024L * 1024 * 1024; break;
    case 'b': v *= 512; break;
    case 'w': v *= 2; break;
    }
    return v;
}

static long read_full(int fd, char *buf, long n)
{
    long got = 0, r;
    while (got < n) {
        r = read(fd, buf + got, (size_t)(n - got));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += r;
    }
    return got;
}

int dd_main(int argc, char **argv)
{
    long ibs = 512, obs = 512, count = -1, skip = 0, seek = 0, full = 0, part = 0, total = 0, n;
    int in = 0, out = 1, i, notrunc = 0, quiet = 0;
    const char *ifn = 0, *ofn = 0;
    char *buf;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strncmp(a, "if=", 3))
            ifn = a + 3;
        else if (!strncmp(a, "of=", 3))
            ofn = a + 3;
        else if (!strncmp(a, "bs=", 3))
            ibs = obs = dd_num(a + 3);
        else if (!strncmp(a, "ibs=", 4))
            ibs = dd_num(a + 4);
        else if (!strncmp(a, "obs=", 4))
            obs = dd_num(a + 4);
        else if (!strncmp(a, "count=", 6))
            count = dd_num(a + 6);
        else if (!strncmp(a, "skip=", 5))
            skip = dd_num(a + 5);
        else if (!strncmp(a, "seek=", 5))
            seek = dd_num(a + 5);
        else if (!strncmp(a, "conv=", 5))
            notrunc = strstr(a, "notrunc") != 0;
        else if (!strncmp(a, "status=", 7))
            quiet = 1;
        else
            die("bad operand %s", a);
    }
    if (ibs <= 0 || obs <= 0)
        die("bad block size");
    fflush(stdout);
    if (ifn && (in = open(ifn, O_RDONLY)) < 0)
        die("%s: %s", ifn, strerror(errno));
    if (ofn && (out = open(ofn, O_WRONLY | O_CREAT | (notrunc || seek ? 0 : O_TRUNC), 0666)) < 0)
        die("%s: %s", ofn, strerror(errno));
    buf = xmalloc((size_t)ibs);
    if (skip && lseek(in, skip * ibs, SEEK_SET) < 0)
        for (; skip > 0; skip--)
            if (read_full(in, buf, ibs) <= 0)
                break;
    if (seek && lseek(out, seek * obs, SEEK_SET) < 0)
        die("cannot seek");
    while (count < 0 || full + part < count) {
        long off = 0, w;
        n = read_full(in, buf, ibs);
        if (n <= 0)
            break;
        if (n == ibs)
            full++;
        else
            part++;
        while (off < n && (w = write(out, buf + off, (size_t)(n - off))) > 0)
            off += w;
        if (off < n)
            die("write error: %s", strerror(errno));
        total += n;
    }
    if (!quiet)
        fprintf(stderr, "%ld+%ld records in\n%ld+%ld records out\n%ld bytes copied\n", full, part, full, part, total);
    return 0;
}

int stat_main(int argc, char **argv)
{
    int i = 1, st = 0;
    const char *fmt = "%n %s";
    if (argc > 2 && (!strcmp(argv[1], "-c") || !strcmp(argv[1], "-f"))) {
        fmt = argv[2];
        i = 3;
    } else if (argc > 1 && !strncmp(argv[1], "--format=", 9)) {
        fmt = argv[1] + 9;
        i = 2;
    }
    for (; i < argc; i++) {
        struct stat s;
        const char *p;
        if (stat(argv[i], &s) < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
            continue;
        }
        for (p = fmt; *p; p++) {
            if (*p != '%' || !p[1]) {
                putchar(*p);
                continue;
            }
            switch (*++p) {
            case 'n': fputs(argv[i], stdout); break;
            case 's': case 'z': printf("%ld", (long)s.st_size); break;
            case 'a': printf("%o", (unsigned)(s.st_mode & 07777)); break;
            case 'u': printf("%d", (int)s.st_uid); break;
            case 'g': printf("%d", (int)s.st_gid); break;
            case 'Y': case 'm': printf("%ld", (long)s.st_mtime); break;
            case 'X': printf("%ld", (long)s.st_atime); break;
            case 'h': printf("%d", (int)s.st_nlink); break;
            case 'i': printf("%lu", (unsigned long)s.st_ino); break;
            default: putchar(*p);
            }
        }
        putchar('\n');
    }
    return st;
}

/* truncate [-c] -s [+-]SIZE[K|M|G] FILE...: set (or grow / shrink by) a file's size; -c: create no file */
int truncate_main(int argc, char **argv)
{
    int i, st = 0, nocreate = 0, rel = 0;
    long long size = -1;
    for (i = 1; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-c") || !strcmp(argv[i], "--no-create"))
            nocreate = 1;
        else if (!strncmp(argv[i], "-s", 2)) {
            const char *v = argv[i][2] ? argv[i] + 2 : i + 1 < argc ? argv[++i] : "";
            char *end;
            rel = *v == '+' ? 1 : *v == '-' ? -1 : 0;
            size = strtoll(rel ? v + 1 : v, &end, 10);
            if (*end == 'K' || *end == 'k') size *= 1024;
            else if (*end == 'M') size *= 1024 * 1024;
            else if (*end == 'G') size *= 1024LL * 1024 * 1024;
            else if (*end) die("truncate: -s %s: not a size", v);
        } else if (!strcmp(argv[i], "--"))
            { i++; break; }
        else
            die("truncate: %s: not an option", argv[i]);
    }
    if (size < 0 || i >= argc)
        die("usage: truncate [-c] -s SIZE FILE...");
    for (; i < argc; i++) {
        int fd = open(argv[i], O_WRONLY | (nocreate ? 0 : O_CREAT), 0666);
        struct stat sb;
        long long n = size;
        if (fd < 0) {
            if (!(nocreate && errno == ENOENT)) { fprintf(stderr, "truncate: %s: %s\n", argv[i], strerror(errno)); st = 1; }
            continue;
        }
        if (rel && fstat(fd, &sb) == 0)
            n = rel > 0 ? (long long)sb.st_size + size : (long long)sb.st_size - size;
        if (n < 0) n = 0;
        if (ftruncate(fd, (off_t)n) != 0) { fprintf(stderr, "truncate: %s: %s\n", argv[i], strerror(errno)); st = 1; }
        close(fd);
    }
    return st;
}
