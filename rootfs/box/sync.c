/* msync and scp: files between machines through the ssh client's standard input and output.

   msync [-a] [-r] [-l] [-p] [-t] [-v] [-n] [--delete] [-e SSH] SRC... DEST copies trees the way rsync is used: a source
   that ends in / gives its contents, another gives itself; [USER@]HOST:PATH on either side; a file whose size and
   time are those of the source is left alone; --delete removes from the directories copied what the source has not.
   It starts itself on the far side (`ssh HOST msync --server`) and the two talk a protocol of their own, which
   is not rsync's: the list of the source (kind, mode, time, size, name), back the numbers of the files that are
   wanted, then those files whole, each with an XXH64 of what was sent of it; a file arrives beside its place and is moved
   there when it is whole. Runs of zeros travel as their length and become holes.
     A transfer that was cut off is taken up where it stopped: what arrived stays beside the file's place as
   .msync.NAME.part, the next run tells the sender how much of it there is and its checksum, and when the sender's file
   begins with those bytes only the rest travels (--no-partial: nothing is kept, a file starts again from its beginning).
     -z            a file travels as a Zstandard stream (ours, zstd.c), unless it is small or compressed by its name
     --exclude=PATTERN --include=PATTERN --exclude-from=FILE   rsync's rule: the first that matches decides; a pattern
                   with a / in it is matched against the path from the top of the transfer, another against the name;
                   one that ends in / is for directories; what is excluded is not deleted by --delete either
     --progress    a line for each file on standard error: how much, how fast, how long still (-P: with --partial)

   scp [-r] [-p] [-q] [-P PORT] [-i KEY] [-o OPT] [-S SSH] SRC... DEST speaks the old scp (rcp) protocol with the
   `scp -t` / `scp -f` it starts on the far side, and is that far side itself for another machine's scp. */
#include "zio.h"
#include <sys/socket.h>

/* ---- a connection: bytes both ways, in pieces */

typedef struct Chan {
    int in, out;
    zu8 ibuf[65536], obuf[65536];
    size_t ipos, in_n, on;
} Chan;

static void ch_flush(Chan *c)
{
    size_t off = 0;
    while (off < c->on) {
        long w = write(c->out, c->obuf + off, c->on - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            die("the connection: %s", strerror(errno));
        }
        off += (size_t)w;
    }
    c->on = 0;
}

static void ch_put(Chan *c, const void *p, size_t n)
{
    const zu8 *s = p;
    while (n) {
        size_t k = sizeof c->obuf - c->on;
        if (k > n)
            k = n;
        memcpy(c->obuf + c->on, s, k);
        c->on += k;
        s += k;
        n -= k;
        if (c->on == sizeof c->obuf)
            ch_flush(c);
    }
}

/* more bytes; 0 at the end. What is waiting to go out goes first, so the other side is never waited for in vain */
static int ch_fill(Chan *c)
{
    long r;
    ch_flush(c);
    do
        r = read(c->in, c->ibuf, sizeof c->ibuf);
    while (r < 0 && errno == EINTR);
    if (r <= 0)
        return 0;
    c->ipos = 0;
    c->in_n = (size_t)r;
    return 1;
}

static int ch_byte(Chan *c) /* -1 at the end */
{
    if (c->ipos == c->in_n && !ch_fill(c))
        return -1;
    return c->ibuf[c->ipos++];
}

static void ch_get(Chan *c, void *p, size_t n)
{
    zu8 *d = p;
    while (n) {
        size_t k;
        if (c->ipos == c->in_n && !ch_fill(c))
            die("the connection was closed by the other side");
        k = c->in_n - c->ipos;
        if (k > n)
            k = n;
        memcpy(d, c->ibuf + c->ipos, k);
        c->ipos += k;
        d += k;
        n -= k;
    }
}

static void put_n(Chan *c, zu64 v, int bytes)
{
    zu8 b[8];
    int i;
    for (i = 0; i < bytes; i++)
        b[i] = (zu8)(v >> (8 * i));
    ch_put(c, b, (size_t)bytes);
}

static zu64 get_n(Chan *c, int bytes)
{
    zu8 b[8];
    zu64 v = 0;
    int i;
    ch_get(c, b, (size_t)bytes);
    for (i = bytes - 1; i >= 0; i--)
        v = v << 8 | b[i];
    return v;
}

static void put_s(Chan *c, const char *s)
{
    size_t n = strlen(s);
    put_n(c, n, 4);
    ch_put(c, s, n);
}

static char *get_s(Chan *c)
{
    zu64 n = get_n(c, 4);
    char *s;
    if (n > 65536)
        die("the other side sent a name of %lu bytes", (unsigned long)n);
    s = xmalloc((size_t)n + 1);
    ch_get(c, s, (size_t)n);
    s[n] = 0;
    if (strlen(s) != n)
        die("the other side sent a name with a NUL in it");
    return s;
}

static Chan *ch_open(int in, int out)
{
    Chan *c = xmalloc(sizeof *c);
    c->in = in;
    c->out = out;
    c->ipos = c->in_n = c->on = 0;
    return c;
}

/* ---- the far side: a program started through ssh */

static char *sh_quote(const char *s)
{
    Buf b;
    memset(&b, 0, sizeof b);
    bputc(&b, '\'');
    for (; *s; s++) {
        if (*s == '\'')
            bputs(&b, "'\\''");
        else
            bputc(&b, *s);
    }
    bputc(&b, '\'');
    return bstr(&b);
}

/* "HOST:PATH" (no slash before the colon): the host is cut off and returned, *path is the rest; 0 for a local path */
static char *remote_of(const char *arg, const char **path)
{
    const char *c = strchr(arg, ':'), *s = strchr(arg, '/');
    *path = arg;
    if (!c || c == arg || (s && s < c))
        return 0;
    *path = c + 1;
    return xstrndup(arg, (size_t)(c - arg));
}

/* ssh (the words of `ssh`, then `more`) HOST COMMAND, its standard input and output as a connection */
static Chan *remote_start(const char *ssh, char **more, int nmore, const char *host, const char *command, pid_t *pid)
{
    int to[2], from[2], n = 0, i;
    char **av = xmalloc((size_t)(nmore + 40) * sizeof *av), *words = xstrdup(ssh), *w;
    for (w = strtok(words, " \t"); w && n < 30; w = strtok(0, " \t"))
        av[n++] = w;
    if (!n)
        die("no ssh command");
    for (i = 0; i < nmore; i++)
        av[n++] = more[i];
    av[n++] = (char *)host;
    av[n++] = (char *)command;
    av[n] = 0;
    if (pipe(to) < 0 || pipe(from) < 0)
        die("pipe: %s", strerror(errno));
    fflush(stdout);
    *pid = fork();
    if (*pid < 0)
        die("fork: %s", strerror(errno));
    if (*pid == 0) {
        dup2(to[0], 0);
        dup2(from[1], 1);
        close(to[0]);
        close(to[1]);
        close(from[0]);
        close(from[1]);
        box_exec(av, environ);
        _exit(127);
    }
    close(to[0]);
    close(from[1]);
    free(av);
    return ch_open(from[0], to[1]);
}

static int remote_wait(pid_t pid)
{
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return 1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static char *join2(const char *dir, const char *name)
{
    size_t n = strlen(dir);
    char *p = xmalloc(n + strlen(name) + 2);
    if (!strcmp(name, "."))
        strcpy(p, dir);
    else
        sprintf(p, "%s%s%s", dir, n && dir[n - 1] != '/' ? "/" : "", name);
    return p;
}

static int rm_tree(const char *path)
{
    struct stat sb;
    if (lstat(path, &sb) < 0)
        return errno == ENOENT ? 0 : -1;
    if (S_ISDIR(sb.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *de;
        int r = 0;
        if (!d)
            return -1;
        while ((de = readdir(d)) != 0) {
            char *p;
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            p = join2(path, de->d_name);
            r |= rm_tree(p);
            free(p);
        }
        closedir(d);
        return r | rmdir(path);
    }
    return unlink(path);
}

static void set_times(const char *path, long mtime)
{
    struct timeval tv[2];
    tv[0].tv_sec = tv[1].tv_sec = mtime;
    tv[0].tv_usec = tv[1].tv_usec = 0;
    utimes(path, tv);
}

/* ================================================================ msync ================================== */

#define MS_MAGIC "msync 2\n"
#define F_REC 1     /* -r: into directories */
#define F_LINKS 2   /* -l: symbolic links as links */
#define F_PERMS 4   /* -p */
#define F_TIMES 8   /* -t */
#define F_OWNER 16  /* -o -g (when the receiver is root) */
#define F_DELETE 32
#define F_DRY 64
#define F_VERBOSE 128
#define F_PARTIAL 256  /* what arrived of a file stays, and is gone on from */
#define F_PROGRESS 512
#define F_COMPRESS 1024

typedef struct Ent {
    char *path, *src, *link; /* path: as both sides name it; src: where the sender has it */
    zu32 mode, uid, gid;
    long mtime;
    zu64 size;
} Ent;

static Ent *ents;
static size_t nents, capents;
static int ms_flags, ms_errors, ms_local; /* ms_local: this side is the one the user started: it may talk */
static zu64 ms_sent_files, ms_sent_bytes;

static void ms_warn(const char *fmt, const char *a, const char *b)
{
    fflush(stdout);
    fprintf(stderr, "msync: ");
    fprintf(stderr, fmt, a, b);
    fprintf(stderr, "\n");
    ms_errors++;
}

/* ---- --exclude / --include */
typedef struct Rule {
    int include;
    char *pat;
} Rule;
static Rule *rules;
static int nrules;

static void rule_add(int include, const char *pat)
{
    rules = xrealloc(rules, (size_t)(nrules + 1) * sizeof *rules);
    rules[nrules].include = include;
    rules[nrules++].pat = xstrdup(pat);
}
/* is the path (from the top of the transfer) left out */
static int excluded(const char *rel, int isdir)
{
    int i;
    const char *base = strrchr(rel, '/') ? strrchr(rel, '/') + 1 : rel;
    for (i = 0; i < nrules; i++) {
        char *pat = rules[i].pat;
        size_t n = strlen(pat);
        int m, dironly = n > 1 && pat[n - 1] == '/';
        if (dironly) {
            if (!isdir)
                continue;
            pat[n - 1] = 0;
        }
        if (pat[0] == '/')
            m = fnmatch(pat + 1, rel, FNM_PATHNAME) == 0;
        else if (strchr(pat, '/')) {
            /* anywhere in the tree: at the top, or after any directory */
            const char *r = rel;
            for (m = 0; !m && r; r = strchr(r, '/') ? strchr(r, '/') + 1 : 0)
                m = fnmatch(pat, r, strstr(pat, "**") ? 0 : FNM_PATHNAME) == 0;
        } else
            m = fnmatch(pat, base, 0) == 0;
        if (dironly)
            pat[n - 1] = '/';
        if (m)
            return !rules[i].include;
    }
    return 0;
}

/* ---- --progress: a line on standard error for the file that travels */
typedef struct Prog {
    const char *name;
    zu64 size, start;
    double t0, last;
    int on;
} Prog;
static double now_s(void)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}
static void human(char *b, size_t n, double v)
{
    static const char *const u[] = {"B", "KB", "MB", "GB", "TB"};
    int i = 0;
    for (; v >= 1024 && i < 4; i++)
        v /= 1024;
    snprintf(b, n, i ? "%.1f %s" : "%.0f %s", v, u[i]);
}
static void prog_show(Prog *p, zu64 done, int final)
{
    static int tty = -1;
    double t, rate;
    char a[32], sz[32], r[32], eta[40];
    if (!p->on)
        return;
    if (tty < 0)
        tty = isatty(2);
    t = now_s();
    if (!final && (!tty || t - p->last < 0.5))
        return;
    p->last = t;
    rate = t - p->t0 > 0.001 && done > p->start ? (double)(done - p->start) / (t - p->t0) : 0;
    eta[0] = 0;
    if (!final && rate > 0 && p->size > done) {
        long sec = (long)((double)(p->size - done) / rate);
        snprintf(eta, sizeof eta, "  %ld:%02ld:%02ld left", sec / 3600, sec / 60 % 60, sec % 60);
    } else if (final && p->start)
        snprintf(eta, sizeof eta, "  (gone on from %lu)", (unsigned long)p->start);
    human(a, sizeof a, (double)done);
    human(sz, sizeof sz, (double)p->size);
    human(r, sizeof r, rate);
    fflush(stdout);
    fprintf(stderr, "%s%s  %s / %s  %d%%  %s/s%s%s", tty ? "\r" : "", p->name, a, sz, p->size ? (int)((double)done * 100 / (double)p->size) : 100, r, eta,
            tty ? "\033[K" : "");
    if (final)
        fputc('\n', stderr);
}
static void prog_start(Prog *p, const char *name, zu64 size, zu64 start)
{
    p->name = name, p->size = size, p->start = start;
    p->t0 = p->last = now_s();
    p->on = ms_local && (ms_flags & F_PROGRESS);
}

/* where what has arrived of the file `t` is kept (0: its name is too long for that) */
static char *part_path(const char *t)
{
    const char *base = strrchr(t, '/') ? strrchr(t, '/') + 1 : t;
    char *o;
    if (strlen(base) > 240)
        return 0;
    o = xmalloc(strlen(t) + 16);
    memcpy(o, t, (size_t)(base - t));
    sprintf(o + (base - t), ".msync.%s.part", base);
    return o;
}
/* a file compressed already, by its name: -z leaves it as it is */
static int packed_name(const char *path)
{
    static const char *const sfx[] = {".gz", ".tgz", ".zst", ".xz", ".bz2", ".zip", ".7z", ".rar", ".jpg", ".jpeg", ".png", ".gif", ".webp", ".mp3",
                                      ".mp4", ".mkv", ".mov", ".avi", ".ogg", ".flac", ".lz4", ".br", ".whl", ".jar", ".deb", ".rpm", 0};
    size_t n = strlen(path), k;
    int i;
    for (i = 0; sfx[i]; i++)
        if ((k = strlen(sfx[i])) < n && !strcasecmp(path + n - k, sfx[i]))
            return 1;
    return 0;
}
static int write_all(int fd, const zu8 *p, size_t n)
{
    size_t off = 0;
    while (off < n) {
        long w = write(fd, p + off, n - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        off += (size_t)w;
    }
    return 0;
}

/* with --no-partial: the file being written goes when this process is stopped by an error of the connection */
static char *ms_unfinished;
static void ms_cleanup(void)
{
    if (ms_unfinished)
        unlink(ms_unfinished);
}

static Ent *ent_new(void)
{
    if (nents == capents) {
        capents = capents * 2 + 256;
        ents = xrealloc(ents, capents * sizeof *ents);
    }
    memset(&ents[nents], 0, sizeof *ents);
    return &ents[nents++];
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* the sender's list: `local` under the name `rel` */
static void list_add(const char *local, const char *rel, int top)
{
    struct stat sb;
    Ent *e;
    if (lstat(local, &sb) < 0) {
        ms_warn("%s: %s", local, strerror(errno));
        return;
    }
    if (nrules && strcmp(rel, ".") && excluded(rel, S_ISDIR(sb.st_mode)))
        return;
    if (S_ISLNK(sb.st_mode) && !(ms_flags & F_LINKS)) {
        if (top && stat(local, &sb) == 0)
            ; /* a link named on the command line is what it leads to */
        else {
            ms_warn("%s: a symbolic link (left out: -l or -a copies links)%s", local, "");
            ms_errors--;
            return;
        }
    }
    if (S_ISDIR(sb.st_mode)) {
        DIR *d;
        struct dirent *de;
        char **names = 0;
        size_t nn = 0, cap = 0, i;
        if (!(ms_flags & F_REC)) {
            ms_warn("%s: a directory (left out: -r or -a copies directories)%s", local, "");
            ms_errors--;
            return;
        }
        e = ent_new();
        e->path = xstrdup(rel);
        e->src = xstrdup(local);
        e->mode = (zu32)sb.st_mode;
        e->uid = (zu32)sb.st_uid;
        e->gid = (zu32)sb.st_gid;
        e->mtime = (long)sb.st_mtime;
        d = opendir(local);
        if (!d) {
            ms_warn("%s: %s", local, strerror(errno));
            return;
        }
        while ((de = readdir(d)) != 0) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            if (nn == cap) {
                cap = cap * 2 + 32;
                names = xrealloc(names, cap * sizeof *names);
            }
            names[nn++] = xstrdup(de->d_name);
        }
        closedir(d);
        qsort(names, nn, sizeof *names, cmp_str);
        for (i = 0; i < nn; i++) {
            char *l = join2(local, names[i]), *r = join2(strcmp(rel, ".") ? rel : "", names[i]);
            list_add(l, r, 0);
            free(l);
            free(r);
            free(names[i]);
        }
        free(names);
        return;
    }
    if (!S_ISREG(sb.st_mode) && !S_ISLNK(sb.st_mode)) {
        ms_warn("%s: not a file, directory or symbolic link (left out)%s", local, "");
        ms_errors--;
        return;
    }
    e = ent_new();
    e->path = xstrdup(rel);
    e->src = xstrdup(local);
    e->mode = (zu32)sb.st_mode;
    e->uid = (zu32)sb.st_uid;
    e->gid = (zu32)sb.st_gid;
    e->mtime = (long)sb.st_mtime;
    e->size = S_ISREG(sb.st_mode) ? (zu64)sb.st_size : 0;
    if (S_ISLNK(sb.st_mode)) {
        char t[4096];
        long n = readlink(local, t, sizeof t - 1);
        if (n < 0) {
            ms_warn("%s: %s", local, strerror(errno));
            nents--;
            return;
        }
        t[n] = 0;
        e->link = xstrdup(t);
    }
}

/* a run of zeros in a file's checksum: its length, not the zeros (which were not read, and are not written) */
static void sum_zeros(ZXxh *x, zu64 n)
{
    zu8 b[9];
    int i;
    b[0] = 0;
    for (i = 0; i < 8; i++)
        b[1 + i] = (zu8)(n >> (8 * i));
    zxxh_update(x, b, 9);
}

/* The sender: the list, then the files the receiver asks for. */
static void ms_sender(Chan *c, char **srcs, int nsrcs)
{
    size_t i;
    zu8 *buf = xmalloc(65536);
    for (i = 0; i < (size_t)nsrcs; i++) {
        const char *s = srcs[i];
        size_t n = strlen(s);
        if (!n)
            s = ".", n = 1;
        if (s[n - 1] == '/' || !strcmp(s, ".")) /* its contents */
            list_add(s, ".", 1);
        else {
            const char *b = strrchr(s, '/');
            list_add(s, b ? b + 1 : s, 1);
        }
    }
    for (i = 0; i < nents; i++) {
        Ent *e = &ents[i];
        put_n(c, S_ISDIR(e->mode) ? 'd' : S_ISLNK(e->mode) ? 'l' : 'f', 1);
        put_n(c, e->mode, 4);
        put_n(c, e->uid, 4);
        put_n(c, e->gid, 4);
        put_n(c, (zu64)e->mtime, 8);
        put_n(c, e->size, 8);
        put_s(c, e->path);
        if (e->link)
            put_s(c, e->link);
    }
    put_n(c, 0, 1);
    ch_flush(c);
    /* what is wanted: numbers from 1, 0 at the end; they are all here before the first file goes */
    {
        zu32 *need = 0;
        zu64 *nhave = 0, *nsum = 0;
        size_t nneed = 0, cap = 0, k;
        for (;;) {
            zu64 v = get_n(c, 4);
            if (!v)
                break;
            if (v > nents)
                die("the other side asked for a file that is not in the list");
            if (nneed == cap) {
                cap = cap * 2 + 256;
                need = xrealloc(need, cap * sizeof *need);
                nhave = xrealloc(nhave, cap * sizeof *nhave);
                nsum = xrealloc(nsum, cap * sizeof *nsum);
            }
            nhave[nneed] = get_n(c, 8); /* what is there of it from a run that was cut off, and its checksum */
            nsum[nneed] = get_n(c, 8);
            need[nneed++] = (zu32)v;
        }
        for (k = 0; k < nneed; k++) {
            Ent *e = &ents[need[k] - 1];
            int fd;
            ZXxh x;
            zu64 total = 0, zeros = 0, off = 0;
            Prog pg;
            if (ms_local && (ms_flags & (F_VERBOSE | F_DRY)) && !(ms_flags & F_PROGRESS))
                printf("%s\n", e->path);
            if (ms_flags & F_DRY)
                continue;
            fd = S_ISREG(e->mode) ? open(e->src, O_RDONLY) : -1;
            put_n(c, need[k], 4);
            if (fd < 0) {
                ms_warn("%s: %s", e->src, strerror(errno));
                put_n(c, 3, 1);
                continue;
            }
            /* what the receiver has of it: when the file begins with those very bytes, only the rest goes */
            if (nhave[k] && nhave[k] <= e->size) {
                ZXxh h;
                zu64 left = nhave[k];
                zxxh_init(&h);
                while (left) {
                    long r = read(fd, buf, left > 65536 ? 65536 : (size_t)left);
                    if (r < 0 && errno == EINTR)
                        continue;
                    if (r <= 0)
                        break;
                    zxxh_update(&h, buf, (size_t)r);
                    left -= (zu64)r;
                }
                if (!left && zxxh_final(&h) == nsum[k])
                    off = nhave[k];
            }
            lseek(fd, (off_t)off, SEEK_SET);
            put_n(c, 4, 1);
            put_n(c, off, 8);
            total = off;
            prog_start(&pg, e->path, e->size, off);
            zxxh_init(&x);
            if ((ms_flags & F_COMPRESS) && e->size - off >= 4096 && !packed_name(e->path)) {
                /* a Zstandard stream of the rest of the file, made by a process of its own */
                int pp[2], cst = 0;
                pid_t child;
                if (pipe(pp) < 0)
                    die("pipe: %s", strerror(errno));
                fflush(stdout);
                if ((child = fork()) < 0)
                    die("fork: %s", strerror(errno));
                if (child == 0) {
                    close(pp[0]);
                    zcodec_run(&zst_codec, fd, pp[1], 0, 3);
                    _exit(0);
                }
                close(pp[1]);
                put_n(c, 5, 1);
                for (;;) {
                    long r = read(pp[0], buf, 65536);
                    if (r < 0 && errno == EINTR)
                        continue;
                    if (r <= 0)
                        break;
                    zxxh_update(&x, buf, (size_t)r);
                    put_n(c, 1, 1);
                    put_n(c, (zu64)r, 4);
                    ch_put(c, buf, (size_t)r);
                    if (pg.on)
                        prog_show(&pg, (zu64)lseek(fd, 0, SEEK_CUR), 0);
                }
                close(pp[0]);
                while (waitpid(child, &cst, 0) < 0 && errno == EINTR) {}
                if (cst)
                    ms_warn("%s: could not be compressed%s", e->src, "");
                total = (zu64)lseek(fd, 0, SEEK_CUR);
            } else
                for (;;) {
                    long r;
#ifdef SEEK_DATA
                    {
                        /* where the file has no data nothing is read: the hole is a run of zeros */
                        off_t data = lseek(fd, (off_t)total, SEEK_DATA);
                        if (data < 0 && errno == ENXIO && (zu64)lseek(fd, 0, SEEK_END) > total)
                            data = lseek(fd, 0, SEEK_END);
                        if (data > (off_t)total) {
                            zeros += (zu64)data - total;
                            total = (zu64)data;
                        }
                        lseek(fd, (off_t)total, SEEK_SET);
                    }
#endif
                    r = read(fd, buf, 65536);
                    if (r < 0 && errno == EINTR)
                        continue;
                    if (r < 0)
                        ms_warn("%s: %s", e->src, strerror(errno));
                    if (r <= 0)
                        break;
                    total += (zu64)r;
                    if (r == 65536 && !buf[0] && !memcmp(buf, buf + 1, 65535)) {
                        zeros += 65536;
                        continue;
                    }
                    if (zeros) {
                        sum_zeros(&x, zeros);
                        put_n(c, 2, 1);
                        put_n(c, zeros, 8);
                        zeros = 0;
                    }
                    zxxh_update(&x, buf, (size_t)r);
                    put_n(c, 1, 1);
                    put_n(c, (zu64)r, 4);
                    ch_put(c, buf, (size_t)r);
                    prog_show(&pg, total, 0);
                }
            close(fd);
            if (zeros) {
                sum_zeros(&x, zeros);
                put_n(c, 2, 1);
                put_n(c, zeros, 8);
            }
            put_n(c, 0, 1);
            put_n(c, zxxh_final(&x), 8);
            put_n(c, total, 8);
            if (pg.on) {
                ch_flush(c);
                prog_show(&pg, total, 1);
            }
            ms_sent_files++;
            ms_sent_bytes += total - off;
        }
        free(nhave);
        free(nsum);
        free(need);
    }
    put_n(c, 0, 4);
    put_n(c, (zu64)ms_errors, 4);
    ch_flush(c);
    ms_errors += (int)get_n(c, 4); /* how it went on the other side */
    free(buf);
}

static int ent_cmp(const void *a, const void *b) { return strcmp((*(Ent *const *)a)->path, (*(Ent *const *)b)->path); }

static int in_list(Ent **sorted, const char *path)
{
    size_t lo = 0, hi = nents;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = strcmp(sorted[mid]->path, path);
        if (!c)
            return 1;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

static int path_ok(const char *p)
{
    const char *s;
    if (!*p || *p == '/')
        return 0;
    for (s = p; *s; s++)
        if (s[0] == '.' && s[1] == '.' && (s[2] == '/' || !s[2]) && (s == p || s[-1] == '/'))
            return 0;
    return 1;
}

/* The receiver: the list, what is wanted of it, then the files, into `dest`. */
static void ms_receiver(Chan *c, const char *dest)
{
    size_t i, dlen = strlen(*dest ? dest : (dest = "."));
    int single, dry = ms_flags & F_DRY, talk = ms_local && (ms_flags & (F_VERBOSE | F_DRY));
    struct stat sb;
    char **target;
    zu64 *have_len;
    zu8 *buf = xmalloc(65536);
    for (;;) {
        int kind = (int)get_n(c, 1);
        Ent *e;
        if (!kind)
            break;
        if (kind != 'f' && kind != 'd' && kind != 'l')
            die("the other side does not speak this protocol");
        e = ent_new();
        e->mode = (zu32)get_n(c, 4);
        e->uid = (zu32)get_n(c, 4);
        e->gid = (zu32)get_n(c, 4);
        e->mtime = (long)get_n(c, 8);
        e->size = get_n(c, 8);
        e->path = get_s(c);
        if (kind == 'l')
            e->link = get_s(c);
        if (!path_ok(e->path))
            die("the other side sent the name %s, which leads out of the directory: refused", e->path);
        if ((kind == 'd') != (S_ISDIR(e->mode) != 0) || (kind == 'l') != (S_ISLNK(e->mode) != 0))
            die("the other side does not speak this protocol");
    }
    /* one file to a name that is not a directory: that name is the file's; otherwise names go into the directory */
    single = nents == 1 && !S_ISDIR(ents[0].mode) && !(dlen && dest[dlen - 1] == '/') && !(stat(dest, &sb) == 0 && S_ISDIR(sb.st_mode));
    if (!single && !dry && nents && mkdir(dest, 0777) < 0 && errno != EEXIST)
        die("%s: %s", dest, strerror(errno));
    target = xmalloc((nents + 1) * sizeof *target);
    have_len = xmalloc((nents + 1) * sizeof *have_len);
    for (i = 0; i < nents; i++)
        target[i] = single ? xstrdup(dest) : join2(dest, ents[i].path);
    /* --delete: what the directories of the list hold and the list has not */
    if (ms_flags & F_DELETE) {
        Ent **sorted = xmalloc((nents + 1) * sizeof *sorted);
        for (i = 0; i < nents; i++)
            sorted[i] = &ents[i];
        qsort(sorted, nents, sizeof *sorted, ent_cmp);
        for (i = 0; i < nents; i++) {
            DIR *d;
            struct dirent *de;
            if (!S_ISDIR(ents[i].mode) || lstat(target[i], &sb) < 0 || !S_ISDIR(sb.st_mode) || !(d = opendir(target[i])))
                continue;
            while ((de = readdir(d)) != 0) {
                char *rel, *full;
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                rel = join2(strcmp(ents[i].path, ".") ? ents[i].path : "", de->d_name);
                {
                    /* what is kept of a file of the list that is still to come is not in the way */
                    size_t dn = strlen(de->d_name), rn = strlen(rel);
                    struct stat ds;
                    if ((ms_flags & F_PARTIAL) && dn > 12 && !strncmp(de->d_name, ".msync.", 7) && !strcmp(de->d_name + dn - 5, ".part")) {
                        char *inner = xstrndup(rel, rn - 5);
                        int kept;
                        memmove(inner + (rn - dn), inner + (rn - dn) + 7, dn - 12 + 1);
                        kept = in_list(sorted, inner);
                        free(inner);
                        if (kept) {
                            free(rel);
                            continue;
                        }
                    }
                    full = join2(target[i], de->d_name);
                    if (nrules && lstat(full, &ds) == 0 && excluded(rel, S_ISDIR(ds.st_mode))) {
                        free(full);
                        free(rel);
                        continue;
                    }
                    free(full);
                }
                if (!in_list(sorted, rel)) {
                    full = join2(target[i], de->d_name);
                    if (ms_flags & (F_VERBOSE | F_DRY)) {
                        fflush(stdout);
                        fprintf(ms_local ? stdout : stderr, "deleting %s\n", rel);
                    }
                    if (!dry && rm_tree(full) < 0)
                        ms_warn("%s: cannot be deleted: %s", full, strerror(errno));
                    free(full);
                }
                free(rel);
            }
            closedir(d);
        }
        free(sorted);
    }
    /* directories and links are made now; of the files, those that are not there with this size and time are asked for */
    for (i = 0; i < nents; i++) {
        Ent *e = &ents[i];
        const char *t = target[i];
        int have = lstat(t, &sb) == 0;
        if (S_ISDIR(e->mode)) {
            if (have && !S_ISDIR(sb.st_mode)) {
                if (!dry && unlink(t) < 0)
                    ms_warn("%s: in the way of a directory: %s", t, strerror(errno));
                have = 0;
            }
            if (!have) {
                if (talk)
                    printf("%s/\n", e->path);
                if (!dry && mkdir(t, 0700) < 0 && errno != EEXIST)
                    ms_warn("%s: %s", t, strerror(errno));
            }
        } else if (S_ISLNK(e->mode)) {
            char cur[4096];
            long n = have && S_ISLNK(sb.st_mode) ? readlink(t, cur, sizeof cur - 1) : -1;
            if (n >= 0 && (size_t)n == strlen(e->link) && !memcmp(cur, e->link, (size_t)n))
                continue;
            if (talk)
                printf("%s -> %s\n", e->path, e->link);
            if (dry)
                continue;
            if (have && (S_ISDIR(sb.st_mode) ? (ms_flags & F_DELETE ? rm_tree(t) : rmdir(t)) : unlink(t)) < 0) {
                ms_warn("%s: in the way of a link: %s", t, strerror(errno));
                continue;
            }
            if (symlink(e->link, t) < 0)
                ms_warn("%s: %s", t, strerror(errno));
            else if ((ms_flags & F_OWNER) && geteuid() == 0 && lchown(t, e->uid, e->gid) < 0)
                ;
        } else {
            if (have && S_ISREG(sb.st_mode) && (zu64)sb.st_size == e->size && (long)sb.st_mtime == e->mtime) {
                if ((ms_flags & F_PERMS) && (sb.st_mode & 07777) != (e->mode & 07777) && !dry)
                    chmod(t, (mode_t)(e->mode & 07777));
                continue;
            }
            if (dry && talk) /* (nothing will come: this is where it is said) */
                printf("%s\n", e->path);
            put_n(c, i + 1, 4);
            {
                /* what a run that was cut off left of it: how much, and its checksum */
                zu64 hn = 0, hsum = 0;
                char *part = (ms_flags & F_PARTIAL) && !dry ? part_path(t) : 0;
                int pfd = part ? open(part, O_RDONLY) : -1;
                if (pfd >= 0) {
                    ZXxh h;
                    long r;
                    zxxh_init(&h);
                    while ((r = read(pfd, buf, 65536)) > 0 || (r < 0 && errno == EINTR))
                        if (r > 0) {
                            zxxh_update(&h, buf, (size_t)r);
                            hn += (zu64)r;
                        }
                    close(pfd);
                    hsum = zxxh_final(&h);
                }
                free(part);
                have_len[i] = hn;
                put_n(c, hn, 8);
                put_n(c, hsum, 8);
            }
        }
    }
    put_n(c, 0, 4);
    ch_flush(c);
    /* the files */
    for (;;) {
        zu64 idx = get_n(c, 4), total = 0, want_sum, want_total, off;
        Ent *e;
        const char *t;
        char *tmp, *slash;
        int fd, kind, failed = 0, hole = 0, pw = -1;
        pid_t child = -1;
        ZXxh x;
        Prog pg;
        if (!idx)
            break;
        if (idx > nents || !S_ISREG(ents[idx - 1].mode))
            die("the other side sent a file that was not asked for");
        e = &ents[idx - 1];
        t = target[idx - 1];
        kind = (int)get_n(c, 1);
        if (kind == 3) { /* the sender could not read it */
            ms_errors++;
            continue;
        }
        if (kind != 4)
            die("the other side does not speak this protocol");
        off = get_n(c, 8); /* from where it goes on: nowhere but the end of what is here, or the beginning */
        if (off && off != have_len[idx - 1])
            die("the other side does not speak this protocol");
        if (talk && !(ms_flags & F_PROGRESS))
            printf("%s\n", e->path);
        /* beside its place, under a name of its own, until it is whole */
        tmp = (ms_flags & F_PARTIAL) ? part_path(t) : 0;
        if (tmp) {
            fd = open(tmp, O_WRONLY | O_CREAT, 0600);
            if (fd >= 0 && (ftruncate(fd, (off_t)off) < 0 || lseek(fd, (off_t)off, SEEK_SET) < 0)) {
                close(fd);
                fd = -1;
            }
        } else {
            if (off)
                die("the other side does not speak this protocol");
            tmp = xmalloc(strlen(t) + 16);
            strcpy(tmp, t);
            slash = strrchr(tmp, '/');
            sprintf(slash ? slash + 1 : tmp, ".msync.XXXXXX");
            fd = mkstemp(tmp);
            if (fd >= 0) {
                static int hooked;
                if (!hooked)
                    atexit(ms_cleanup), hooked = 1;
                ms_unfinished = tmp;
            }
        }
        if (fd < 0) {
            ms_warn("%s: %s", tmp, strerror(errno));
            failed = 1;
        }
        total = off;
        prog_start(&pg, e->path, e->size, off);
        zxxh_init(&x);
        kind = (int)get_n(c, 1);
        if (kind == 5) {
            /* a Zstandard stream: a process of its own turns it into the file */
            int pp[2];
            if (!failed) {
                if (pipe(pp) < 0)
                    die("pipe: %s", strerror(errno));
                fflush(stdout);
                if ((child = fork()) < 0)
                    die("fork: %s", strerror(errno));
                if (child == 0) {
                    close(pp[1]);
                    zcodec_run(&zst_codec, pp[0], fd, 1, 0);
                    _exit(0);
                }
                close(pp[0]);
                pw = pp[1];
            }
            hole = -1; /* (-1: packed) */
            kind = (int)get_n(c, 1);
        }
        for (;; kind = (int)get_n(c, 1)) {
            if (kind == 0)
                break;
            if (kind == 1) {
                size_t n = (size_t)get_n(c, 4);
                if (n > 65536)
                    die("the other side does not speak this protocol");
                ch_get(c, buf, n);
                zxxh_update(&x, buf, n);
                if (hole >= 0) {
                    total += n;
                    hole = 0;
                }
                if (!failed && write_all(hole < 0 ? pw : fd, buf, n) < 0) {
                    ms_warn("%s: %s", tmp, hole < 0 ? "the stream is not Zstandard's" : strerror(errno));
                    failed = 1;
                }
                if (pg.on)
                    prog_show(&pg, hole < 0 && fd >= 0 ? (zu64)lseek(fd, 0, SEEK_CUR) : total, 0);
            } else if (kind == 2 && hole >= 0) {
                zu64 n = get_n(c, 8);
                sum_zeros(&x, n);
                total += n;
                hole = 1;
                if (!failed && lseek(fd, (off_t)n, SEEK_CUR) < 0) {
                    ms_warn("%s: %s", tmp, strerror(errno));
                    failed = 1;
                }
            } else
                die("the other side does not speak this protocol");
        }
        if (pw >= 0)
            close(pw);
        if (child > 0) {
            int cst = 0;
            struct stat ps;
            while (waitpid(child, &cst, 0) < 0 && errno == EINTR) {}
            if (cst && !failed) {
                ms_warn("%s: arrived damaged (it does not decompress): not kept%s", t, "");
                failed = 1;
            }
            if (fstat(fd, &ps) == 0)
                total = (zu64)ps.st_size;
        }
        want_sum = get_n(c, 8);
        want_total = get_n(c, 8);
        if (!failed && (want_total != total || want_sum != zxxh_final(&x))) {
            ms_warn("%s: arrived damaged (the checksum does not match): not kept%s", t, "");
            failed = 1;
        }
        if (!failed && hole > 0 && ftruncate(fd, (off_t)total) < 0) {
            ms_warn("%s: %s", tmp, strerror(errno));
            failed = 1;
        }
        if (fd >= 0) {
            if (!failed) {
                fchmod(fd, (mode_t)((ms_flags & F_PERMS ? e->mode : e->mode & 0777 & ~022) & 07777));
                if ((ms_flags & F_OWNER) && geteuid() == 0 && fchown(fd, e->uid, e->gid) < 0)
                    ;
            }
            close(fd);
        }
        if (!failed) {
            if (ms_flags & F_TIMES)
                set_times(tmp, e->mtime);
            if (lstat(t, &sb) == 0 && S_ISDIR(sb.st_mode) && ((ms_flags & F_DELETE) ? rm_tree(t) : rmdir(t)) < 0) {
                ms_warn("%s: a directory is in the way: %s", t, strerror(errno));
                failed = 1;
            } else if (rename(tmp, t) < 0) {
                ms_warn("%s: %s", t, strerror(errno));
                failed = 1;
            }
        }
        if (failed && fd >= 0)
            unlink(tmp);
        ms_unfinished = 0;
        if (!failed) {
            prog_show(&pg, total, 1);
            ms_sent_files++;
            ms_sent_bytes += total - off;
        }
        free(tmp);
    }
    ms_errors += (int)get_n(c, 4); /* how it went on the other side */
    /* the directories' own modes and times, the deepest first, now that nothing more is put into them */
    for (i = nents; !dry && i-- > 0;) {
        Ent *e = &ents[i];
        if (!S_ISDIR(e->mode))
            continue;
        if ((ms_flags & F_OWNER) && geteuid() == 0 && chown(target[i], e->uid, e->gid) < 0)
            ;
        chmod(target[i], (mode_t)((ms_flags & F_PERMS ? e->mode : e->mode & 0777 & ~022) & 07777));
        if (ms_flags & F_TIMES)
            set_times(target[i], e->mtime);
    }
    put_n(c, (zu64)ms_errors, 4);
    ch_flush(c);
    free(buf);
}

/* what the side that was started is told: the protocol's name, what to be, how, and the paths */
static void ms_hello(Chan *c, int sender, char **paths, int npaths)
{
    int i;
    ch_put(c, MS_MAGIC, 8);
    put_n(c, (zu64)sender, 1);
    put_n(c, (zu64)ms_flags, 4); /* (-v too: a receiver over there names what it deletes, on its stderr) */
    put_n(c, (zu64)npaths, 4);
    for (i = 0; i < npaths; i++)
        put_s(c, paths[i]);
    put_n(c, (zu64)nrules, 4);
    for (i = 0; i < nrules; i++) {
        put_n(c, (zu64)rules[i].include, 1);
        put_s(c, rules[i].pat);
    }
    ch_flush(c);
}

static int ms_server(void)
{
    Chan *c = ch_open(0, 1);
    char magic[8], **paths;
    int sender, n, i, npaths;
    signal(SIGPIPE, SIG_IGN);
    ch_get(c, magic, 8);
    if (!memcmp(magic, MS_MAGIC, 6) && memcmp(magic, MS_MAGIC, 8))
        die("the msync that started this one is of another version (protocol %c, here %c): the same msync is needed on both sides", magic[6],
            MS_MAGIC[6]);
    if (memcmp(magic, MS_MAGIC, 8))
        die("--server is what msync starts on the far side: it does not speak this protocol to anything else");
    sender = (int)get_n(c, 1);
    ms_flags = (int)get_n(c, 4);
    n = (int)get_n(c, 4);
    if (n < 1 || n > 100000)
        die("the other side does not speak this protocol");
    paths = xmalloc((size_t)n * sizeof *paths);
    for (i = 0; i < n; i++)
        paths[i] = get_s(c);
    npaths = n;
    n = (int)get_n(c, 4);
    if (n < 0 || n > 100000)
        die("the other side does not speak this protocol");
    for (i = 0; i < n; i++) {
        int inc = (int)get_n(c, 1);
        char *pat = get_s(c);
        rule_add(inc, pat);
    }
    ch_put(c, MS_MAGIC, 8); /* the answer, so that the other side knows who it talks to before anything else */
    ch_flush(c);
    if (sender)
        ms_sender(c, paths, npaths);
    else
        ms_receiver(c, paths[0]);
    return ms_errors ? 1 : 0;
}

static void ms_greeting(Chan *c, const char *who)
{
    char magic[8];
    size_t got = 0;
    ch_flush(c);
    while (got < 8) {
        int b = ch_byte(c);
        if (b < 0)
            die("%s did not start msync (is it installed there, on the PATH of a command run through ssh? --msync-path=PROGRAM names it)", who);
        magic[got++] = (char)b;
    }
    if (!memcmp(magic, MS_MAGIC, 6) && memcmp(magic, MS_MAGIC, 8))
        die("the msync on %s is of another version (protocol %c, here %c): the same msync is needed on both sides", who, magic[6], MS_MAGIC[6]);
    if (memcmp(magic, MS_MAGIC, 8))
        die("%s answered with something that is not msync's protocol (a shell start-up file that prints?)", who);
}

int msync_main(int argc, char **argv)
{
    const char *ssh = getenv("MSYNC_RSH"), *prog_far = "msync", *dpath;
    char **paths = xmalloc((size_t)(argc + 1) * sizeof *paths), *dhost, *shost = 0, **srcs;
    int npaths = 0, i, nsrcs, st = 0;
    pid_t pid = -1;
    Chan *c;
    ms_flags = F_PARTIAL;
    ms_errors = 0;
    ms_local = 1;
    nents = 0;
    ms_sent_files = ms_sent_bytes = 0;
    if (!ssh)
        ssh = "ssh";
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (a[0] != '-' || !a[1]) {
            paths[npaths++] = argv[i];
            continue;
        }
        if (a[1] == '-') {
            if (!strcmp(a, "--server")) {
                ms_local = 0;
                return ms_server();
            } else if (!strcmp(a, "--delete"))
                ms_flags |= F_DELETE;
            else if (!strcmp(a, "--dry-run"))
                ms_flags |= F_DRY;
            else if (!strcmp(a, "--archive"))
                ms_flags |= F_REC | F_LINKS | F_PERMS | F_TIMES | F_OWNER;
            else if (!strcmp(a, "--recursive"))
                ms_flags |= F_REC;
            else if (!strcmp(a, "--links"))
                ms_flags |= F_LINKS;
            else if (!strcmp(a, "--perms"))
                ms_flags |= F_PERMS;
            else if (!strcmp(a, "--times"))
                ms_flags |= F_TIMES;
            else if (!strcmp(a, "--verbose"))
                ms_flags |= F_VERBOSE;
            else if (!strcmp(a, "--compress"))
                ms_flags |= F_COMPRESS;
            else if (!strcmp(a, "--partial"))
                ms_flags |= F_PARTIAL;
            else if (!strcmp(a, "--no-partial"))
                ms_flags &= ~F_PARTIAL;
            else if (!strcmp(a, "--progress"))
                ms_flags |= F_PROGRESS;
            else if (!strcmp(a, "--quiet"))
                ;
            else if (!strncmp(a, "--exclude=", 10))
                rule_add(0, a + 10);
            else if (!strncmp(a, "--include=", 10))
                rule_add(1, a + 10);
            else if ((!strcmp(a, "--exclude") || !strcmp(a, "--include")) && i + 1 < argc)
                rule_add(a[2] == 'i', argv[++i]);
            else if (!strncmp(a, "--exclude-from=", 15)) {
                char *text = readfile(a + 15, 0), *l, *nx;
                if (!text)
                    die("%s: %s", a + 15, strerror(errno));
                for (l = text; l && *l; l = nx) {
                    if ((nx = strchr(l, '\n')) != 0)
                        *nx++ = 0;
                    if (*l && *l != '#' && *l != ';')
                        rule_add(l[0] == '+' && l[1] == ' ', (l[0] == '+' || l[0] == '-') && l[1] == ' ' ? l + 2 : l);
                }
            }
            else if (!strncmp(a, "--rsh=", 6))
                ssh = a + 6;
            else if (!strncmp(a, "--msync-path=", 13))
                prog_far = a + 13;
            else if (!a[2]) {
                for (i++; i < argc; i++)
                    paths[npaths++] = argv[i];
            } else
                die("unknown option %s", a);
            continue;
        }
        for (p = a + 1; *p; p++) {
            if (*p == 'a')
                ms_flags |= F_REC | F_LINKS | F_PERMS | F_TIMES | F_OWNER;
            else if (*p == 'r')
                ms_flags |= F_REC;
            else if (*p == 'l')
                ms_flags |= F_LINKS;
            else if (*p == 'p')
                ms_flags |= F_PERMS;
            else if (*p == 't')
                ms_flags |= F_TIMES;
            else if (*p == 'o' || *p == 'g')
                ms_flags |= F_OWNER;
            else if (*p == 'v')
                ms_flags |= F_VERBOSE;
            else if (*p == 'n')
                ms_flags |= F_DRY;
            else if (*p == 'z')
                ms_flags |= F_COMPRESS;
            else if (*p == 'P')
                ms_flags |= F_PARTIAL | F_PROGRESS;
            else if (*p == 'q' || *p == 'h' || *p == 'D')
                ;
            else if (*p == 'e') {
                ssh = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!ssh)
                    die("-e needs the ssh command");
                break;
            } else
                die("unknown option -%c", *p);
        }
    }
    if (npaths < 2)
        die("usage: msync [-a] [-r] [-l] [-p] [-t] [-v] [-n] [-z] [-P] [--delete] [--exclude=PATTERN] [--progress] [--no-partial] [-e SSH] SRC... DEST  "
            "(SRC or DEST may be HOST:PATH)");
    dhost = remote_of(paths[npaths - 1], &dpath);
    nsrcs = npaths - 1;
    srcs = xmalloc((size_t)nsrcs * sizeof *srcs);
    for (i = 0; i < nsrcs; i++) {
        const char *sp;
        char *h = remote_of(paths[i], &sp);
        if (h && dhost)
            die("the source and the destination are both on other machines: one of them must be here");
        if (i && ((h != 0) != (shost != 0) || (h && strcmp(h, shost))))
            die("the sources must all be here, or all on one other machine");
        if (h)
            shost = h;
        srcs[i] = (char *)sp;
    }
    signal(SIGPIPE, SIG_IGN);
    if (shost || dhost) {
        /* the far side is the sender (the sources are there) or the receiver */
        char *cmd = xmalloc(strlen(prog_far) + 16);
        sprintf(cmd, "%s --server", prog_far);
        c = remote_start(ssh, 0, 0, shost ? shost : dhost, cmd, &pid);
        if (shost)
            ms_hello(c, 1, srcs, nsrcs);
        else
            ms_hello(c, 0, (char **)&dpath, 1);
        ms_greeting(c, shost ? shost : dhost);
        if (shost)
            ms_receiver(c, dpath);
        else
            ms_sender(c, srcs, nsrcs);
        close(c->out);
        st = remote_wait(pid);
        if (st && !ms_errors)
            ms_errors++;
    } else {
        /* both here: the sender is a process of its own, and the two talk as they would between machines */
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
            die("socketpair: %s", strerror(errno));
        fflush(stdout);
        pid = fork();
        if (pid < 0)
            die("fork: %s", strerror(errno));
        if (pid == 0) {
            close(sv[0]);
            ms_local = 0;
            ms_sender(ch_open(sv[1], sv[1]), srcs, nsrcs);
            _exit(ms_errors ? 1 : 0);
        }
        close(sv[1]);
        ms_receiver(ch_open(sv[0], sv[0]), dpath);
        close(sv[0]);
        remote_wait(pid);
    }
    if (ms_flags & F_VERBOSE) {
        fflush(stdout);
        printf("%s%lu file%s, %lu bytes\n", ms_flags & F_DRY ? "(not done: -n) " : "", (unsigned long)ms_sent_files,
               ms_sent_files == 1 ? "" : "s", (unsigned long)ms_sent_bytes);
    }
    return ms_errors ? 1 : 0;
}

/* ================================================================ scp ==================================== */

static int scp_rec, scp_times, scp_quiet, scp_errs, scp_heard; /* scp_heard: the other side has said something */
static Chan *scp_c;

/* the other side's word on what was just sent: 0 fine, -1 a complaint (printed), and no return from a fatal one */
static int scp_response(int first)
{
    int b = ch_byte(scp_c), ch;
    Buf line;
    if (b == 0)
        return 0;
    if (b < 0) {
        if (first) {
            warn("the other side closed the connection before the copy began: it has no scp program to talk to (a server that "
                 "offers only sftp cannot be used: this scp speaks the scp protocol alone)");
            exit(1);
        }
        die("the connection was closed by the other side");
    }
    memset(&line, 0, sizeof line);
    if (b != 1 && b != 2)
        bputc(&line, b);
    while ((ch = ch_byte(scp_c)) >= 0 && ch != '\n')
        bputc(&line, ch);
    fflush(stdout);
    fprintf(stderr, "scp: %s\n", bstr(&line));
    scp_errs++;
    if (b == 1)
        return -1;
    if (b != 2)
        fprintf(stderr, "scp: that is not the scp protocol: the other side has no scp program (or its shell prints at start-up)\n");
    exit(1);
    return -1;
}

static void scp_line(const char *fmt, unsigned long a, unsigned long b, const char *name)
{
    char *buf = xmalloc(strlen(name) + 80);
    sprintf(buf, fmt, a, b, name);
    ch_put(scp_c, buf, strlen(buf));
    ch_flush(scp_c);
    free(buf);
}

/* a complaint to the other side, which shows it (this side is the one that was started) */
static void scp_complain(const char *what, const char *why)
{
    char *buf = xmalloc(strlen(what) + strlen(why) + 16);
    sprintf(buf, "\001scp: %s: %s\n", what, why);
    ch_put(scp_c, buf, strlen(buf));
    ch_flush(scp_c);
    free(buf);
    scp_errs++;
}

static void scp_source(const char *path, int server)
{
    struct stat sb;
    const char *base = strrchr(path, '/');
    int fd;
    zu64 left;
    char buf[16384];
    size_t n = strlen(path);
    char *trimmed = 0;
    while (n > 1 && path[n - 1] == '/') /* "dir/": the directory itself */
        n--;
    if (path[n]) {
        trimmed = xstrndup(path, n);
        path = trimmed;
        base = strrchr(path, '/');
    }
    base = base ? base + 1 : path;
    if (stat(path, &sb) < 0) {
        if (server)
            scp_complain(path, strerror(errno));
        else {
            warn("%s: %s", path, strerror(errno));
            scp_errs++;
        }
        free(trimmed);
        return;
    }
    if (scp_times) {
        scp_line("T%lu 0 %lu 0\n%s", (unsigned long)sb.st_mtime, (unsigned long)sb.st_atime, "");
        if (scp_response(0) < 0) {
            free(trimmed);
            return;
        }
    }
    if (S_ISDIR(sb.st_mode)) {
        DIR *d;
        struct dirent *de;
        if (!scp_rec) {
            if (server)
                scp_complain(path, "not a regular file");
            else {
                warn("%s: a directory (-r copies directories)", path);
                scp_errs++;
            }
            free(trimmed);
            return;
        }
        scp_line("D%04lo %lu %s\n", (unsigned long)(sb.st_mode & 07777), 0, !strcmp(base, ".") || !strcmp(base, "..") || !*base ? "dir" : base);
        if (scp_response(0) == 0 && (d = opendir(path)) != 0) {
            while ((de = readdir(d)) != 0) {
                char *p;
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                p = join2(path, de->d_name);
                scp_source(p, server);
                free(p);
            }
            closedir(d);
            ch_put(scp_c, "E\n", 2);
            ch_flush(scp_c);
            scp_response(0);
        }
        free(trimmed);
        return;
    }
    if (!S_ISREG(sb.st_mode) || (fd = open(path, O_RDONLY)) < 0) {
        if (server)
            scp_complain(path, S_ISREG(sb.st_mode) ? strerror(errno) : "not a regular file");
        else {
            warn("%s: %s", path, S_ISREG(sb.st_mode) ? strerror(errno) : "not a regular file");
            scp_errs++;
        }
        free(trimmed);
        return;
    }
    scp_line("C%04lo %lu %s\n", (unsigned long)(sb.st_mode & 07777), (unsigned long)sb.st_size, base);
    if (scp_response(0) < 0) {
        close(fd);
        free(trimmed);
        return;
    }
    for (left = (zu64)sb.st_size; left;) {
        long r = read(fd, buf, left < sizeof buf ? (size_t)left : sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) { /* the file shrank: what was promised goes all the same, as zeros */
            memset(buf, 0, sizeof buf);
            r = (long)(left < sizeof buf ? left : sizeof buf);
        }
        ch_put(scp_c, buf, (size_t)r);
        left -= (zu64)r;
    }
    close(fd);
    ch_put(scp_c, "", 1);
    ch_flush(scp_c);
    scp_response(0);
    if (!server && !scp_quiet)
        printf("%s\n", path);
    free(trimmed);
}

/* what comes, into `targ`: a directory that holds the names sent, or (must_dir 0) the name of the one file itself */
static void scp_sink(const char *targ, int must_dir, int server)
{
    struct stat sb;
    int isdir = stat(targ, &sb) == 0 && S_ISDIR(sb.st_mode), have_times = 0;
    long mtime = 0;
    char buf[16384];
    if (must_dir && !isdir) {
        scp_complain(targ, "not a directory");
        if (!server)
            warn("%s: not a directory", targ);
        return;
    }
    ch_put(scp_c, "", 1);
    ch_flush(scp_c);
    for (;;) {
        int b = ch_byte(scp_c), ch;
        Buf line;
        char *l, *name, *to;
        unsigned long mode;
        zu64 size, left;
        if (b < 0)
            return;
        scp_heard = 1;
        memset(&line, 0, sizeof line);
        while ((ch = ch_byte(scp_c)) >= 0 && ch != '\n')
            bputc(&line, ch);
        l = bstr(&line);
        if (b == 1 || b == 2) {
            fflush(stdout);
            fprintf(stderr, "%s\n", l);
            scp_errs++;
            if (b == 2)
                exit(1);
            free(l);
            continue;
        }
        if (b == 'E') {
            ch_put(scp_c, "", 1);
            ch_flush(scp_c);
            free(l);
            return;
        }
        if (b == 'T') {
            mtime = strtol(l, 0, 10);
            have_times = 1;
            ch_put(scp_c, "", 1);
            ch_flush(scp_c);
            free(l);
            continue;
        }
        if (b != 'C' && b != 'D') {
            fflush(stdout);
            fprintf(stderr, "scp: %c%s\nscp: that is not the scp protocol: the other side has no scp program (or its shell prints at start-up)\n", b, l);
            exit(1);
        }
        mode = strtoul(l, &name, 8);
        size = strtoul(name, &name, 10);
        if (*name != ' ' || !name[1] || strchr(name + 1, '/') || !strcmp(name + 1, ".") || !strcmp(name + 1, "..")) {
            scp_complain(l, "a name that cannot be taken");
            exit(1);
        }
        name++;
        to = isdir ? join2(targ, name) : xstrdup(targ);
        if (b == 'D') {
            if (!scp_rec) {
                scp_complain(name, "a directory was sent, and -r was not given");
                exit(1);
            }
            if (mkdir(to, (mode_t)(mode | 0700)) < 0 && errno != EEXIST) {
                scp_complain(to, strerror(errno));
                exit(1);
            }
            scp_sink(to, 1, server);
            if (stat(to, &sb) == 0)
                chmod(to, (mode_t)mode);
            if (have_times)
                set_times(to, mtime);
            have_times = 0;
            free(to);
            free(l);
            continue;
        }
        {
            int fd = open(to, O_WRONLY | O_CREAT | O_TRUNC, (mode_t)(mode | 0600)), failed = 0;
            const char *why = "";
            if (fd < 0) {
                scp_complain(to, strerror(errno));
                if (!server)
                    warn("%s: %s", to, strerror(errno));
                free(to);
                free(l);
                continue; /* (the sender does not send a file that was complained about) */
            }
            ch_put(scp_c, "", 1);
            ch_flush(scp_c);
            for (left = size; left;) {
                size_t n = left < sizeof buf ? (size_t)left : sizeof buf, off = 0;
                ch_get(scp_c, buf, n);
                while (!failed && off < n) {
                    long w = write(fd, buf + off, n - off);
                    if (w < 0 && errno == EINTR)
                        continue;
                    if (w <= 0) {
                        failed = 1;
                        why = strerror(errno);
                        break;
                    }
                    off += (size_t)w;
                }
                left -= n;
            }
            fchmod(fd, (mode_t)mode);
            if (close(fd) < 0 && !failed) {
                failed = 1;
                why = strerror(errno);
            }
            if (have_times)
                set_times(to, mtime);
            have_times = 0;
            b = ch_byte(scp_c); /* the sender's word on the file: 0, or a complaint */
            if (b != 0) {
                Buf m;
                memset(&m, 0, sizeof m);
                while (b > 0 && (ch = ch_byte(scp_c)) >= 0 && ch != '\n')
                    bputc(&m, ch);
                fflush(stdout);
                fprintf(stderr, "scp: %s\n", b < 0 ? "the connection was closed by the other side" : bstr(&m));
                scp_errs++;
                if (b != 1)
                    exit(1);
            }
            if (failed) {
                scp_complain(to, why);
                if (!server)
                    warn("%s: %s", to, why);
            } else {
                ch_put(scp_c, "", 1);
                ch_flush(scp_c);
                if (!server && !scp_quiet)
                    printf("%s\n", to);
            }
        }
        free(to);
        free(l);
    }
}

int scp_main(int argc, char **argv)
{
    const char *ssh = "ssh", *tpath;
    char **paths = xmalloc((size_t)(argc + 1) * sizeof *paths), **more = xmalloc((size_t)(2 * argc + 2) * sizeof *more), *thost;
    int npaths = 0, nmore = 0, i, to = 0, from = 0, dirflag = 0;
    pid_t pid;
    scp_rec = scp_times = scp_quiet = scp_errs = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (a[0] != '-' || !a[1]) {
            paths[npaths++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            for (i++; i < argc; i++)
                paths[npaths++] = argv[i];
            break;
        }
        for (p = a + 1; *p; p++) {
            if (*p == 'r')
                scp_rec = 1;
            else if (*p == 'p')
                scp_times = 1;
            else if (*p == 'q')
                scp_quiet = 1;
            else if (*p == 't')
                to = 1;
            else if (*p == 'f')
                from = 1;
            else if (*p == 'd')
                dirflag = 1;
            else if (*p == 'v' || *p == 'O' || *p == 'C' || *p == 'B' || *p == '4' || *p == '6')
                ;
            else if (*p == 'P' || *p == 'i' || *p == 'o' || *p == 'S' || *p == 'F' || *p == 'c' || *p == 'l' || *p == 'J') {
                const char *v = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!v)
                    die("-%c needs an argument", *p);
                if (*p == 'S')
                    ssh = v;
                else if (*p != 'l') {
                    more[nmore++] = (char *)(*p == 'P' ? "-p" : *p == 'i' ? "-i" : *p == 'o' ? "-o" : *p == 'F' ? "-F" : *p == 'c' ? "-c" : "-J");
                    more[nmore++] = (char *)v;
                }
                break;
            } else
                die("unknown option -%c", *p);
        }
    }
    signal(SIGPIPE, SIG_IGN);
    if (to || from) {
        /* started by another machine's scp: this side takes (-t) or gives (-f) */
        scp_c = ch_open(0, 1);
        scp_quiet = 1;
        if (!npaths)
            die("-t and -f are what scp starts on the far side");
        if (to)
            scp_sink(paths[npaths - 1], dirflag, 1);
        else {
            if (scp_response(0) < 0)
                return 1;
            for (i = 0; i < npaths; i++)
                scp_source(paths[i], 1);
        }
        ch_flush(scp_c);
        return scp_errs ? 1 : 0;
    }
    if (npaths < 2)
        die("usage: scp [-r] [-p] [-q] [-P PORT] [-i KEY] [-o OPTION] [-S SSH] SRC... DEST  (SRC or DEST may be [USER@]HOST:PATH)");
    thost = remote_of(paths[npaths - 1], &tpath);
    if (thost) {
        char *q = sh_quote(*tpath ? tpath : "."), *cmd = xmalloc(strlen(q) + 40);
        for (i = 0; i < npaths - 1; i++) {
            const char *sp;
            if (remote_of(paths[i], &sp))
                die("%s: from one other machine to another is not done: copy it here first", paths[i]);
        }
        sprintf(cmd, "scp%s%s%s -t %s", scp_rec ? " -r" : "", scp_times ? " -p" : "", npaths > 2 ? " -d" : "", q);
        scp_c = remote_start(ssh, more, nmore, thost, cmd, &pid);
        if (scp_response(1) == 0)
            for (i = 0; i < npaths - 1; i++)
                scp_source(paths[i], 0);
        ch_flush(scp_c);
        close(scp_c->out);
        if (remote_wait(pid))
            scp_errs++;
        return scp_errs ? 1 : 0;
    }
    {
        struct stat sb;
        int tdir = stat(tpath, &sb) == 0 && S_ISDIR(sb.st_mode), anyremote = 0;
        for (i = 0; i < npaths - 1; i++) {
            const char *sp;
            char *h = remote_of(paths[i], &sp), *q, *cmd;
            if (!h)
                continue;
            anyremote = 1;
            q = sh_quote(sp);
            cmd = xmalloc(strlen(q) + 40);
            sprintf(cmd, "scp%s%s -f %s", scp_rec ? " -r" : "", scp_times ? " -p" : "", q);
            scp_c = remote_start(ssh, more, nmore, h, cmd, &pid);
            if (npaths > 2 && !tdir) {
                warn("%s: not a directory", tpath);
                return 1;
            }
            scp_heard = 0;
            scp_sink(tpath, npaths > 2, 0);
            close(scp_c->out);
            if (remote_wait(pid)) {
                scp_errs++;
                if (!scp_heard)
                    warn("%s: the other side closed the connection before the copy began: it has no scp program to talk to (a "
                         "server that offers only sftp cannot be used: this scp speaks the scp protocol alone)", h);
            }
        }
        if (!anyremote) {
            /* nothing is on another machine: this is cp */
            applet_fn cp = find_applet("cp");
            char **av = xmalloc((size_t)(npaths + 3) * sizeof *av);
            int n = 0;
            av[n++] = (char *)"cp";
            if (scp_rec)
                av[n++] = (char *)(scp_times ? "-rp" : "-r");
            else if (scp_times)
                av[n++] = (char *)"-p";
            for (i = 0; i < npaths; i++)
                av[n++] = paths[i];
            av[n] = 0;
            return cp(n, av);
        }
    }
    return scp_errs ? 1 : 0;
}
