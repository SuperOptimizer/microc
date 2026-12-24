/* winproc.c - processes. A program is started by CreateProcess with the descriptors this process has: the first three
   as Windows' standard handles, all of them in the block Microsoft's C run time uses for the same purpose
   (STARTUPINFO.lpReserved2), so that programs of either kind find them. Only the handles named are inherited.
   execve starts the program, waits for it and ends as it does, for a process cannot become another; a vfork child
   (__clone_raw with CLONE_VM | CLONE_VFORK; posix_spawn) runs in the parent with descriptors of its own, and its
   execve gives the new process to the parent directly. fork starts this program again; the child fetches the parent's
   memory, which lies at the same addresses, and goes on where the parent called fork. */
#include "win.h"

struct sinfo { /* STARTUPINFOEXW */
    U4 cb, p0;
    void *res, *desk, *title;
    U4 pos[7], flags;
    unsigned short show, nblob;
    U4 p1;
    const unsigned char *blob;
    long std[3];
    void *attr;
};
_Static_assert(sizeof(struct sinfo) == 112);
struct pinfo { long process, thread; U4 pid, tid; };

/* ---- children ---- */
struct child { long pid, h; int code, done, watch; long wh; struct child *next; };
static struct child *children;
static volatile int clock_;
static long fake_pid = 0x40000000;
void __win_cb_child(void);
void __win_child(void) { __w_kill(K0(GetCurrentProcessId), SIGCHLD); }

static void watch(struct child *c)
{
    if (c->watch || c->done) return;
    c->watch = 1;
    K(RegisterWaitForSingleObject, L(&c->wh), c->h, L(__win_cb_child), 0, 0xffffffffL, 8 /* once */);
}
static int chld_wanted;
void __w_chld_watch(void)
{
    __lock(&clock_);
    chld_wanted = 1;
    for (struct child *c = children; c; c = c->next) watch(c);
    __unlock(&clock_);
}
static long child_add(long pid, long h, int done, int code)
{
    struct child *c = __w_alloc(sizeof *c);
    if (!c) return -ENOMEM;
    __lock(&clock_);
    if (!pid) pid = fake_pid++;
    c->pid = pid; c->h = h; c->done = done; c->code = code;
    c->next = children; children = c;
    if (chld_wanted) watch(c);
    __unlock(&clock_);
    return pid;
}
long __w_pid_handle(long pid)
{
    long h = 0;
    __lock(&clock_);
    for (struct child *c = children; c; c = c->next) if (c->pid == pid && !c->done) h = c->h;
    __unlock(&clock_);
    return h;
}
/* When a process began and ended (0: it has not): of a child, of one of the last that were waited for, else of whatever
   has that number now. Windows gives numbers out again soon, and a process keeps its parent's when that is long gone: only
   the times tell a child from a stranger. */
static struct { long pid; U8 born, died; } gone[64];
static unsigned ngone;
static int times(long h, U8 *born, U8 *died)
{
    U8 t[4] = {0};
    if (!(int)K(GetProcessTimes, h, L(&t[0]), L(&t[1]), L(&t[2]), L(&t[3]))) return 0;
    *born = t[0]; *died = K(WaitForSingleObject, h, 0) == 0 ? t[1] : 0;
    return 1;
}
int __w_lived(long pid, U8 *born, U8 *died)
{
    int r = 0;
    __lock(&clock_);
    for (struct child *c = children; c && !r; c = c->next) if (c->pid == pid && c->h) r = times(c->h, born, died);
    for (unsigned i = ngone; i-- && ngone - i <= 64 && !r; ) if (gone[i % 64].pid == pid) *born = gone[i % 64].born, *died = gone[i % 64].died, r = 1;
    __unlock(&clock_);
    if (r) return 1;
    const long h = K(OpenProcess, 0x101000 /* to ask, to wait */, 0, pid);
    if (!h) return 0;
    r = times(h, born, died);
    K(CloseHandle, h);
    return r;
}
/* an exit code as wait has it: below 256 the program's own; ours for a signal; Windows' for its exceptions */
static int status_of(U4 code)
{
    if (code < 256) return (int)code << 8;
    if ((code & 0xFFFFFF80u) == 0xC0DE0080u) return (int)(code & 127);
    switch (code) {
    case 0xC0000005: case 0xC00000FD: case 0xC0000096: case 0xC0000374: return SIGSEGV;
    case 0xC000013A: return SIGINT;
    case 0xC000001D: return SIGILL;
    case 0xC0000094: case 0xC0000095: return SIGFPE;
    case 0xC0000409: return SIGABRT;
    case 0x80000003: return SIGTRAP;
    }
    return (int)((code & 255) ? (code & 255) : 1) << 8;
}
static void usage(long h, long *ru)
{
    U8 t[4] = {0};
    struct { U4 cb, faults; U8 peak, now, rest[8]; } m = {.cb = 72};
    memset(ru, 0, 144);
    K(GetProcessTimes, h, L(&t[0]), L(&t[1]), L(&t[2]), L(&t[3]));
    ru[0] = L(t[3] / 10000000); ru[1] = L(t[3] % 10000000 / 10);
    ru[2] = L(t[2] / 10000000); ru[3] = L(t[2] % 10000000 / 10);
    if ((int)K(K32GetProcessMemoryInfo, h, L(&m), 72)) ru[4] = L(m.peak >> 10);
}
void __w_usage(long *ru) { usage(-1, ru); }

long __w_waitpid(long pid, int *st, long opt, long *ru)
{
    for (;;) {
        long h[63], n = 0;
        int more = 0, any = 0;
        struct child *c, **p;
        __lock(&clock_);
        for (p = &children; (c = *p) != 0; p = &c->next) {
            if (pid > 0 && c->pid != pid) continue;
            any = 1;
            if (c->done || K(WaitForSingleObject, c->h, 0) == 0) break;
            if (n < 63) h[n++] = c->h; else more = 1;
        }
        if (c) {
            U4 code = (U4)c->code;
            const long r = c->pid;
            if (!c->done) K(GetExitCodeProcess, c->h, L(&code));
            if (ru) { if (c->h) usage(c->h, ru); else memset(ru, 0, 144); }
            if (st) *st = status_of(code);
            if (!(opt & 0x1000000)) { /* WNOWAIT */
                *p = c->next;
                if (c->wh) K(UnregisterWait, c->wh);
                if (c->h && times(c->h, &gone[ngone % 64].born, &gone[ngone % 64].died)) gone[ngone++ % 64].pid = r;
                if (c->h) K(CloseHandle, c->h);
                __w_free(c);
            }
            __unlock(&clock_);
            return r;
        }
        __unlock(&clock_);
        if (!any) return -ECHILD;
        if (opt & 1) return 0;
        /* (a child another thread makes meanwhile counts too: looked at again now and then) */
        const long r = __w_wait(h, n, more ? 10 : 1000);
        if (r == -EINTR) return r;
    }
}

/* ---- the end ---- */
void __w_exit(int code)
{
    struct wth *t = ME();
    if (t && t->vf) {
        t->vf->pid = child_add(0, 0, 1, code & 255);
        longjmp(t->vf->jb, 1);
    }
    /* (a socket its process ends without closing is reset: the other end would lose what it has not read) */
    for (int i = 0; i < __w_fds.top; i++) if (__w_fds.o[i] && __w_fds.o[i]->kind == F_SOCK) { __w_sock_close(__w_fds.o[i]->h); __w_fds.o[i] = 0; }
    for (;;) K(ExitProcess, code & 255);
}

/* ---- starting a program ---- */
struct hlist { long h[3 * NFD + 64]; long n; };
static void hl_add(long h, void *l_)
{
    struct hlist *l = l_;
    if (!h || h == BAD || l->n >= ARRAY(l->h)) return;
    for (long i = 0; i < l->n; i++) if (l->h[i] == h) return; /* (one named twice is an error) */
    l->h[l->n++] = h;
}
static long create(const W *app, W *cmd, W *env, const W *cwd, struct sinfo *si, struct hlist *hl, U4 fl, struct pinfo *pi)
{
    _Alignas(16) char attr[256];
    long sz = sizeof attr;
    si->cb = sizeof *si;
    si->flags = 0x100; /* the standard handles */
    if (!(int)K(InitializeProcThreadAttributeList, L(attr), 1, 0, L(&sz))) return __w_err();
    if (hl->n && !(int)K(UpdateProcThreadAttribute, L(attr), 0, 0x20002, L(hl->h), hl->n * 8, 0, 0)) return __w_err();
    si->attr = attr;
    long r = 0;
    for (int i = 0; i < 6; i++) {
        /* (a program written a moment ago may be in a virus scanner's hands) */
        if ((int)K(CreateProcessW, L(app), L(cmd), 0, 0, hl->n > 0, 0x80400 | fl, L(env), L(cwd), L(si), L(pi))) { r = 0; break; }
        const U4 e = __w_last();
        r = e == 193 || e == 216 ? -ENOEXEC : e == 740 ? -EACCES : __w_errno(e);
        if (e != 32) break;
        K(Sleep, 10 << i);
    }
    K(DeleteProcThreadAttributeList, L(attr));
    return r;
}

/* one argument as Microsoft's C run time will read it back */
static W *quote(W *o, const W *end, const W *a)
{
    int plain = *a != 0;
    for (const W *p = a; *p; p++) if (*p == ' ' || *p == '\t' || *p == '"' || *p == '\n' || *p == '\v') plain = 0;
    if (plain) { while (*a && o < end) *o++ = *a++; return o; }
    if (o < end) *o++ = '"';
    for (;;) {
        long bs = 0;
        while (*a == '\\') a++, bs++;
        if (!*a) bs *= 2; /* before the closing quote */
        else if (*a == '"') bs = bs * 2 + 1;
        while (bs-- > 0 && o < end) *o++ = '\\';
        if (!*a) break;
        if (o < end) *o++ = *a++; else break;
    }
    if (o < end) *o++ = '"';
    return o;
}
static long widen(const char *s, W *o, long cap) /* the length without the 0 */
{
    const long n = K(MultiByteToWideChar, 65001, 0, L(s), -1, L(o), cap);
    return n ? n - 1 : -1;
}
/* PATH as Windows has it: its programs, and this library in the child, read it that way */
static W *path_out(const char *v, W *o)
{
    if (strchr(v, ';') || (((v[0] | 32) >= 'a' && (v[0] | 32) <= 'z') && v[1] == ':' && (v[2] == '\\' || v[2] == '/'))) return o + widen(v, o, 32767);
    int first = 1;
    while (*v) {
        char one[PATHW];
        W w[PATHW];
        size_t n = strcspn(v, ":");
        if (n && n < sizeof one) {
            memcpy(one, v, n); one[n] = 0;
            if (!first) *o++ = ';';
            first = 0;
            if (one[0] == '/' && !__w_path(-100, one, w)) { memcpy(o, w, __w_len(w) * 2); o += __w_len(w); }
            else o += widen(one, o, PATHW);
        }
        v += n; if (*v) v++;
    }
    return o;
}
static int has(char **envp, const char *name) { const size_t n = strlen(name); for (; *envp; envp++) if (!strncmp(*envp, name, n)) return 1; return 0; }
static W *env_block(char **envp)
{
    size_t n = 4096;
    extern char **environ;
    static const char *const need[3] = {"SYSTEMROOT=", "SystemRoot=", "SYSTEMDRIVE="};
    for (char **e = envp; e && *e; e++) n += strlen(*e) * 4 + 2;
    W *b = __w_alloc(n * 2 + 65536 * 2), *o = b;
    if (!b) return 0;
    for (char **e = envp; e && *e; e++) {
        if (!strchr(*e, '=')) continue;
        if (!strncmp(*e, "PATH=", 5)) { o += widen("PATH=", o, 8); o = path_out(*e + 5, o); }
        else o += widen(*e, o, L(strlen(*e) + 1));
        *o++ = 0;
    }
    if (!envp || !(has(envp, need[0]) || has(envp, need[1]))) /* (without it no DLL that needs another starts) */
        for (char **e = environ; *e; e++) if (!strncmp(*e, need[0], 11) || !strncmp(*e, need[1], 11)) { o += widen(*e, o, 512); *o++ = 0; break; }
    if (o == b) *o++ = 0;
    *o = 0;
    return b;
}

/* what stands behind the descriptors in lpReserved2, for a program of ours */
struct trailer { char magic[8]; U4 nfd; U4 nargs; long args; /* a section with the arguments, or 0 */ };
static const char magic_fds[8] = "MCCWIN01", magic_fork[8] = "MCCFORK1";
/* (none: the descriptors a Microsoft C run time, which ws2_32 brings in, reads there when it starts) */
struct forkblob { long none; char magic[8]; long parent, ready; };

static int exists(const W *w) { return (U4)K(GetFileAttributesW, L(w)) != ~0u; }
static long find_program(const char *path, W *w)
{
    const long e = __w_name(-100, path, w, 1);
    if (e) return e;
    U4 at = (U4)K(GetFileAttributesW, L(w));
    if (at != ~0u && !(at & 16)) return 0;
    const size_t n = __w_len(w);
    if (n + 5 < PATHW) {
        memcpy(w + n, (const W[]){'.', 'e', 'x', 'e', 0}, 10);
        if (exists(w)) return 0;
        w[n] = 0;
    }
    return at != ~0u ? -EACCES : -ENOENT;
}
/* the same by its last name on PATH: /bin/sh and /usr/bin/env are where Windows' user put them */
static long find_on_path(const char *name, char **envp, W *w)
{
    const char *path = 0;
    char b[PATHW];
    const size_t n = strlen(name);
    if (!__w_utf8((K(GetModuleFileNameW, 0, L(w), PATHW), w), b, sizeof b - 300)) b[0] = 0; /* beside this program first */
    char *sl = strrchr(b, '/');
    if (sl && n < 200) { strcpy(sl + 1, name); if (!find_program(b, w)) return 0; }
    for (char **e = envp; e && *e; e++) if (!strncmp(*e, "PATH=", 5)) path = *e + 5;
    while (path && *path) {
        const size_t l = strcspn(path, ":");
        if (l && l + n + 6 < sizeof b) {
            memcpy(b, path, l); b[l] = '/'; memcpy(b + l + 1, name, n + 1);
            if (!find_program(b, w)) return 0;
        }
        path += l; if (*path) path++;
    }
    return -ENOENT;
}

/* What stands in the block beside the descriptors: entries behind the last of them that are not marked as open, which other
   programs pass over. Eight bytes each, and in the word that is ours for each descriptor what they are and of which one */
enum { X_LINE = 0xE1, X_ID, X_TOK, X_TAB, X_MEM, X_DEV };
#define NSLOT 5000 /* (the block is at most 64 KB) */
struct slots { long n; U4 x[NSLOT]; long v[NSLOT]; };
static void slot(struct slots *s, long top, U4 what, long fd, long v)
{
    if (top + s->n >= NSLOT) return;
    s->x[s->n] = what << 24 | (U4)fd; s->v[s->n++] = v;
}
/* for a program not ours a file that Windows has not is copied into one that goes when it is closed */
__attribute__((noinline)) static long mem_file(const struct memf *m)
{
    W w[PATHW], f[PATHW];
    U4 did;
    const long zero = 0, n = m->len - m->pos;
    K(GetTempPathW, PATHW, L(w));
    if (!(int)K(GetTempFileNameW, L(w), L(((const W[]){'m', 'e', 'm', 0})), 0, L(f))) return 0;
    const long h = K(CreateFileW, L(f), 0xC0010000L, 7, L(__w_inherit), 2, 0x04000100, 0);
    if (h == BAD) return 0;
    if (n > 0) K(WriteFile, h, L(m->b + m->pos), n, L(&did), 0);
    K(SetFilePointerEx, h, zero, 0, 0);
    return h;
}

/* line: the command line as it is to be (cmd.exe's); else it is made of argv */
static long spawn_as(const W *app, char **argv, const W *line, char **envp, int is_ours, struct pinfo *pi, const W *cwd)
{
    struct fdtab *t = __w_me.vf ? __w_me.vf->fds : &__w_fds;
    struct hlist *hl = __w_alloc(sizeof *hl);
    struct sinfo si = {0};
    long top = 0, r, args = 0, copy[8], ncopy = 0;
    size_t need = 64 + (line ? __w_len(line) : 0);
    struct slots *sl = __w_alloc(sizeof *sl);
    for (char **a = argv; *a; a++) need += strlen(*a) * 2 + 4;
    W *cmd = __w_alloc((need + 8) * 2), *o = cmd, *env = env_block(envp);
    unsigned char *blob = __w_alloc(65536);
    if (!hl || !cmd || !env || !blob || !sl) return -ENOMEM;
    if (line) { memcpy(o, line, __w_len(line) * 2); o += __w_len(line); }
    else for (char **a = argv; *a; a++) {
        const long n = L(strlen(*a)) + 1;
        W *w = __w_alloc((size_t)n * 2);
        if (!w) return -ENOMEM;
        widen(*a, w, n);
        if (a != argv) *o++ = ' ';
        o = quote(o, cmd + need, w);
        __w_free(w);
    }
    *o = 0;
    if (o - cmd > 32000) {
        /* longer than Windows lets a command line be: a program of ours gets its arguments in shared memory */
        if (!is_ours) { r = -E2BIG; goto out; }
        size_t n = 0;
        for (char **a = argv; *a; a++) n += strlen(*a) + 1;
        args = K(CreateFileMappingW, -1, L(__w_inherit), 4, 0, L(n), 0);
        char *m = args ? (char *)K(MapViewOfFile, args, 2, 0, 0, 0) : 0;
        if (!m) { r = -ENOMEM; goto out; }
        char *q = m;
        for (char **a = argv; *a; a++) { const size_t k = strlen(*a) + 1; memcpy(q, *a, k); q += k; }
        K(UnmapViewOfFile, L(m));
        hl_add(args, hl);
        cmd[8000] = 0;
    }
    for (int i = 0; i < t->top && i < NSLOT - 1; i++) if (t->o[i] && !t->cloexec[i] && t->o[i]->h && t->o[i]->kind != F_DIR && t->o[i]->kind != F_MEM) top = i + 1;
    if (top < 3) top = 3;
    if (is_ours) slot(sl, top, X_LINE, 0, L(__w_line_sum(cmd)));
    for (int i = 0; i < t->top; i++) {
        struct ofd *f = t->o[i];
        if (!f || t->cloexec[i]) continue;
        if (is_ours && (f->kind == F_MEM || f->kind == F_DEV)) {
            const long v = f->kind == F_DEV ? f->pos | (long)f->flags << 8 : __w_section_of(f->mem);
            if (top + sl->n >= NSLOT) { r = -EMFILE; goto out; }
            slot(sl, top, f->kind == F_DEV ? X_DEV : X_MEM, i, v);
            if (f->kind == F_MEM) hl_add(v, hl);
        } else if (f->kind == F_FILE && top + sl->n + 3 <= NSLOT && __w_lock_id(f)) { /* (a lock that the child takes is the open file's, and stays) */
            hl_add(f->tok, hl); hl_add(f->tab, hl);
            if (is_ours) slot(sl, top, X_ID, i, L(f->id)), slot(sl, top, X_TOK, i, f->tok), slot(sl, top, X_TAB, i, f->tab);
        }
    }
    const long all = top + sl->n;
    *(int *)blob = (int)all;
    unsigned char *fl = blob + 4, *hs = fl + all;
    U4 *extra = (U4 *)(hs + 8 * all);
    memcpy(hs + 8 * top, sl->v, (size_t)sl->n * 8);
    memcpy(extra + top, sl->x, (size_t)sl->n * 4);
    for (long i = 0; i < top; i++) {
        const struct ofd *f = t->o[i];
        long h = BAD;
        if (f && !t->cloexec[i] && f->h && f->h != BAD && f->kind != F_DIR && f->kind != F_MEM) {
            h = f->h;
            hl_add(h, hl);
            fl[i] = (unsigned char)(1 | (f->kind == F_PIPE ? 8 : f->kind == F_CHAR ? 0x40 : 0) | (f->flags & 02000 ? 0x20 : 0));
            const U4 x = (U4)f->flags | (U4)f->kind << 24 | (U4)f->fam << 28;
            memcpy(extra + i, &x, 4);
        }
        memcpy(hs + 8 * i, &h, 8);
        if (i < 3) {
            if (h == BAD && !is_ours && f && !t->cloexec[i] && f->kind == F_MEM && (h = mem_file(f->mem)) != 0) copy[ncopy++] = h, hl_add(h, hl);
            si.std[i] = h == BAD ? 0 : h;
        }
    }
    struct trailer tr = {.nfd = (U4)all, .args = args};
    memcpy(tr.magic, magic_fds, 8);
    for (char **a = argv; *a; a++) tr.nargs++;
    memcpy((char *)(extra + all), &tr, sizeof tr);
    si.blob = blob;
    si.nblob = (unsigned short)(4 + 13 * all + L(sizeof tr));
    r = create(app, cmd, env, cwd, &si, hl, 0, pi);
    while (ncopy) K(CloseHandle, copy[--ncopy]);
out:
    if (args) K(CloseHandle, args);
    __w_free(hl); __w_free(cmd); __w_free(env); __w_free(blob); __w_free(sl);
    return r;
}

/* A .bat or .cmd file: cmd.exe reads the line, and in it & | < > ^ and more mean something unless they stand in quotes;
   within them only % and the quote itself do, and nothing can take a line's end. What cannot be said is refused. (cmd is
   named here, for by itself Windows would start it with the user's own settings) */
__attribute__((noinline)) static long batch(const W *bat, char **argv, char **envp, struct pinfo *pi, const W *cwd)
{
    size_t need = __w_len(bat) + 64;
    int pc = 0;
    for (const W *p = bat; *p; p++) pc += *p == '%';
    if (pc > 1) return -EINVAL;
    for (char **a = argv; *a; a++) { if (a != argv && strpbrk(*a, "\"%\r\n")) return -EINVAL; need += strlen(*a) * 2 + 4; }
    W *l = __w_alloc(need * 2), *o = l, w[PATHW];
    if (!l) return -ENOMEM;
    o += widen("cmd.exe /d /e:on /v:off /s /c \"\"", o, 64);
    memcpy(o, bat, __w_len(bat) * 2); o += __w_len(bat);
    *o++ = '"';
    for (char **a = argv + (*argv != 0); *a; a++) {
        const char *p = *a;
        while ((*p & 0x80) || (*p | 32) - 'a' + 0u < 26 || *p - '0' + 0u < 10 || (*p && strchr("#$*+-./:?@\\_", *p))) p++;
        *o++ = ' ';
        if (*p || p == *a) {
            size_t bs = 0;
            *o++ = '"'; o += widen(*a, o, L(strlen(*a)) + 1);
            while (o[-1 - L(bs)] == '\\') bs++;
            while (bs--) *o++ = '\\'; /* (as programs read it) */
            *o++ = '"';
        } else o += widen(*a, o, L(strlen(*a)) + 1);
    }
    *o++ = '"'; *o = 0;
    K(GetSystemDirectoryW, L(w), PATHW - 16);
    memcpy(w + __w_len(w), (const W[]){'\\', 'c', 'm', 'd', '.', 'e', 'x', 'e', 0}, 18);
    const long r = o - l > 8000 ? -E2BIG : spawn_as(w, argv, l, envp, 0, pi, cwd); /* (cmd's own limit: 8191) */
    __w_free(l);
    return r;
}

/* what an exec'd program is told: a script's interpreter comes first */
static long start(const char *path, char **argv, char **envp, struct pinfo *pi, int depth)
{
    W w[PATHW];
    unsigned char b[1100];
    const char *last = strrchr(path, '/');
    const W *cwd = __w_me.vf && __w_me.vf->cwd_set ? __w_me.vf->cwd : 0;
    U4 got = 0;
    long r = find_program(path, w);
    if (r == -ENOENT && last && (!strncmp(path, "/bin/", 5) || !strncmp(path, "/usr/bin/", 9) || !strncmp(path, "/usr/local/bin/", 15))) {
        r = find_on_path(last + 1, envp, w);
        if (r == -ENOENT && !strcmp(last, "/sh") && argv[0] && argv[1] && !strcmp(argv[1], "-c") && argv[2]) {
            /* no shell at all: Windows' own takes simple commands */
            K(GetSystemDirectoryW, L(w), PATHW - 16);
            const size_t n = __w_len(w);
            memcpy(w + n, (const W[]){'\\', 'c', 'm', 'd', '.', 'e', 'x', 'e', 0}, 18);
            char *a[] = {"cmd", "/d", "/s", "/c", argv[2], 0};
            return spawn_as(w, a, 0, envp, 0, pi, cwd);
        }
    }
    if (r) return r;
    const long h = K(CreateFileW, L(w), 0x80000000L, 7, 0, 3, 0x80, 0);
    if (h == BAD) return __w_err();
    K(ReadFile, h, L(b), 1024, L(&got), 0);
    K(CloseHandle, h);
    b[got] = 0;
    if (got > 64 && b[0] == 'M' && b[1] == 'Z')
        return spawn_as(w, argv, 0, envp, !memcmp(b + 64 + 24 + 240, ".lead\0\0", 8), pi, cwd);
    const size_t n = __w_len(w);
    if (n > 4 && w[n - 4] == '.' && ((w[n - 3] | 32) == 'b' || (w[n - 3] | 32) == 'c')) /* .bat, .cmd */
        return batch(w, argv, envp, pi, cwd);
    if (got > 2 && b[0] == '#' && b[1] == '!' && depth < 4) {
        char *p = (char *)b + 2, *in, *arg = 0;
        int k = 0, ac = 0;
        p[strcspn(p, "\r\n")] = 0;
        while (*p == ' ' || *p == '\t') p++;
        in = p;
        p += strcspn(p, " \t");
        if (*p) { *p++ = 0; while (*p == ' ' || *p == '\t') p++; if (*p) arg = p; }
        for (size_t e = strlen(p); e && (p[e - 1] == ' ' || p[e - 1] == '\t'); ) p[--e] = 0;
        while (argv[ac]) ac++;
        char **v = __w_alloc(((size_t)ac + 4) * sizeof *v);
        if (!v) return -ENOMEM;
        v[k++] = in;
        if (arg) v[k++] = arg;
        v[k++] = (char *)path;
        for (int i = 1; i < ac; i++) v[k++] = argv[i];
        r = start(in, v, envp, pi, depth + 1);
        __w_free(v);
        return r;
    }
    return -ENOEXEC;
}

void __w_sig_exec(long pid);
long __w_exec(const char *path, char **argv, char **envp)
{
    struct pinfo pi = {0};
    struct wth *t = &__w_me;
    static char *none[1];
    if (!path) return -EFAULT;
    const long r = start(path, argv ? argv : none, envp ? envp : none, &pi, 0);
    if (r) return r;
    K(CloseHandle, pi.thread);
    if (t->vf) {
        t->vf->pid = child_add(pi.pid, pi.process, 0, 0);
        longjmp(t->vf->jb, 1);
    }
    /* This process stands for the program until it ends: it holds nothing open (a pipe's other end is to see the end
       of the program's), leaves ^C to it, and takes it along when killed (a job; what the program starts is not in it) */
    U4 code = 1;
    struct { long t0, t1; U4 fl, p0; U8 a, b; U4 c, p1; U8 aff; U4 pri, sch; U8 io[6], mem[4]; } job = {.fl = 0x3000};
    const long j = K(CreateJobObjectW, 0, 0);
    if (j) K(SetInformationJobObject, j, 9, L(&job), sizeof job), K(AssignProcessToJobObject, j, pi.process);
    K(SetConsoleCtrlHandler, 0, 1);
    for (int i = 0; i < __w_fds.top; i++) __w_close(i);
    for (int i = 0; i < 3; i++) K(SetStdHandle, -10 - i, 0);
    __w_sig_exec(pi.pid);
    K(WaitForSingleObject, pi.process, 0xffffffffL);
    K(GetExitCodeProcess, pi.process, L(&code));
    for (;;) K(TerminateProcess, -1, code);
}

/* ---- vfork ---- */
long __clone_raw(int (*fn)(void *), void *stack, long flags, void *arg, int *ptid, void *fs, int *ctid)
{
    struct wth *t = &__w_me;
    struct vfork_ctx *v;
    (void)stack; (void)ptid; (void)fs; (void)ctid;
    if ((flags & 0x4100) != 0x4100) return -ENOSYS; /* CLONE_VM | CLONE_VFORK */
    v = __w_alloc(sizeof *v);
    struct fdtab *f = __w_alloc(sizeof *f);
    if (!v || !f) return -ENOMEM;
    struct vfork_ctx *const was = t->vf;
    const struct fdtab *from = was ? was->fds : &__w_fds;
    extern volatile int __w_fdlock;
    __lock(&__w_fdlock);
    f->top = from->top;
    for (int i = 0; i < f->top; i++) if ((f->o[i] = from->o[i]) != 0) __atomic_fetch_add(&f->o[i]->refs, 1, __ATOMIC_SEQ_CST), f->cloexec[i] = from->cloexec[i];
    __unlock(&__w_fdlock);
    v->fds = f; v->insys = t->insys;
    if (!setjmp(v->jb)) {
        t->vf = v;
        __w_exit(fn(arg));
    }
    v = t->vf;
    t->vf = was;
    t->insys = v->insys;
    f = v->fds;
    for (int i = 0; i < f->top; i++) if (f->o[i]) __w_drop(f->o[i]);
    const long pid = v->pid;
    __w_free(f); __w_free(v);
    return pid;
}

/* ---- fork ---- */
static struct { jmp_buf jb; void *fs; char *sp, *lo, *hi; int insys; const char *dll[8]; } fk;
static volatile int forklock;
static void data_range(char **lo, long *n)
{
    extern const char __ehdr_start[];
    const char *ph = __ehdr_start + *(const long *)(__ehdr_start + 32);
    for (int i = 0; i < *(const unsigned short *)(__ehdr_start + 56); i++, ph += 56)
        if (*(const U4 *)ph == 1 && (*(const U4 *)(ph + 4) & 2)) { *lo = *(char **)(ph + 16); *n = *(const long *)(ph + 40); }
}
long __w_fork(void)
{
    struct wth *t = &__w_me;
    if (t->vf || !t->hi) return -ENOSYS;
    __lock(&forklock);
    if (setjmp(fk.jb)) return 0; /* the child */
    struct hlist *hl = __w_alloc(sizeof *hl);
    struct sinfo si = {0};
    struct pinfo pi = {0};
    struct forkblob b = {0, {0}, 0, 0};
    W app[PATHW];
    long r;
    fk.fs = __win_fs(); fk.lo = t->lo; fk.hi = t->hi; fk.insys = t->insys;
    fk.sp = (char *)fk.jb[6];
    memcpy(b.magic, magic_fork, 8);
    K(DuplicateHandle, -1, -1, -1, L(&b.parent), 0x1410, 1, 0); /* to read this process's memory */
    b.ready = K(CreateEventW, L(__w_inherit), 1, 0, 0);
    K(GetModuleFileNameW, 0, L(app), PATHW);
    if (!hl || !b.parent || !b.ready) r = -ENOMEM;
    else {
        for (int i = 0; i < __w_fds.top; i++) {
            struct ofd *o = __w_fds.o[i];
            if (!o || o->kind == F_DIR) continue;
            hl_add(o->h, hl);
            if (o->kind == F_FILE && __w_lock_id(o)) hl_add(o->tok, hl), hl_add(o->tab, hl);
        }
        __w_maps_handles(hl_add, hl);
        hl_add(b.parent, hl); hl_add(b.ready, hl);
        for (int i = 0; i < 3; i++) si.std[i] = __w_fds.o[i] && __w_fds.o[i]->kind != F_DIR ? __w_fds.o[i]->h : 0;
        memcpy(fk.dll, __w_forked_dlls, sizeof fk.dll);
        si.blob = (unsigned char *)&b; si.nblob = sizeof b;
        W *cl = (W *)K0(GetCommandLineW), *cmd = __w_alloc((__w_len(cl) + 1) * 2);
        memcpy(cmd, cl, __w_len(cl) * 2);
        r = create(app, cmd, 0, 0, &si, hl, 0, &pi);
        __w_free(cmd);
        if (!r) {
            const long h[2] = {b.ready, pi.process};
            K(CloseHandle, pi.thread);
            if (K(WaitForMultipleObjects, 2, L(h), 0, 0xffffffffL) != 0) { K(CloseHandle, pi.process); r = -EAGAIN; } /* it could not */
            else r = child_add(pi.pid, pi.process, 0, 0);
        }
    }
    if (b.parent) K(CloseHandle, b.parent);
    if (b.ready) K(CloseHandle, b.ready);
    __w_free(hl);
    __unlock(&forklock);
    return r;
}
void __w_sig_fork(void);
static void fork_failed(int why) { for (;;) K(ExitProcess, 0xF0 + why); }
static void child_goes_on(long parent, long ready)
{
    __win_set_stack(fk.hi, fk.lo);
    __win_set_zone(fk.lo - ZONE, ZONE_KEPT);
    __win_set_fs(fk.fs);
    __w_me.insys = fk.insys;
    forklock = 0;
    children = 0; clock_ = 0;
    __w_fd_fork();
    __w_net_fork();
    __w_sig_fork();
    K(CloseHandle, parent);
    K(SetEvent, ready);
    K(CloseHandle, ready);
    longjmp(fk.jb, 1);
}
/* in the child, on the stack Windows gave it, before anything else */
void __w_fork_child(const unsigned char *blob)
{
    struct forkblob b;
    char *lo = 0, *sp, *slo, name[8][32];
    const char *dll[8];
    long n = 0, did;
    memcpy(&b, blob, sizeof b);
    data_range(&lo, &n);
    /* the DLLs the parent had, before the addresses in them */
    if (!(int)K(ReadProcessMemory, b.parent, L(fk.dll), L(dll), sizeof dll, L(&did)) ||
        !(int)K(ReadProcessMemory, b.parent, L(&fk.sp), L(&sp), 8, L(&did)) || !(int)K(ReadProcessMemory, b.parent, L(&fk.lo), L(&slo), 8, L(&did))) fork_failed(1);
    for (int i = 0; i < 8 && dll[i]; i++) {
        memset(name[i], 0, 32);
        K(ReadProcessMemory, b.parent, L(dll[i]), L(name[i]), 31, L(&did));
        K(LoadLibraryA, L(name[i]));
    }
    __w_take_slot();
    if (!__w_fork_memory(b.parent, sp, slo)) fork_failed(2);
    if (!(int)K(ReadProcessMemory, b.parent, L(lo), L(lo), n, L(&did)) || did != n) fork_failed(3);
    if (!__w_fork_maps(b.parent)) fork_failed(4);
    child_goes_on(b.parent, b.ready);
}

/* ---- the start's part: what the parent left ---- */
static struct ofd given[3];
void __w_start_fds(const unsigned char *blob, long nblob)
{
    const struct trailer *tr = 0;
    long top = 0;
    if (nblob >= 4) {
        top = *(const int *)blob;
        if (top < 0 || 4 + 9 * top > nblob) top = 0;
        else if (nblob == 4 + 13 * top + L(sizeof *tr) && !memcmp(blob + 4 + 13 * top, magic_fds, 8)) tr = (const void *)(blob + 4 + 13 * top);
    }
    for (long i = 0; i < 3 || i < top; i++) {
        long h = 0;
        U4 x = 0;
        if (i < 3) h = K(GetStdHandle, -10 - i);
        else memcpy(&h, blob + 4 + top + 8 * i, 8);
        if (!h || h == BAD || (i >= 3 && !(blob[4 + i] & 1))) continue;
        if (tr && i < top) memcpy(&x, blob + 4 + 9 * top + 4 * i, 4);
        struct ofd *o = i < 3 ? &given[i] : __w_alloc(sizeof *o);
        const long type = K(GetFileType, h);
        o->h = h; o->refs = i < 3 ? 2 : 1;
        o->kind = x ? (int)(x >> 24 & 15) : type == 1 ? F_FILE : type == 3 ? F_PIPE : F_CHAR;
        o->fam = (int)(x >> 28); o->type = 1;
        o->flags = x ? (int)(x & 0xffffff) : i == 0 ? 0 : i < 3 ? 1 : 2;
        if (o->kind == F_SOCK && !o->fam) o->fam = 10;
        K(SetHandleInformation, h, 1, 1);
        __w_fds.o[i] = o;
        if (i >= __w_fds.top) __w_fds.top = (int)i + 1;
    }
    for (long i = 3; tr && i < top; i++) { /* what is no descriptor (slot, above) */
        U4 x;
        long v;
        if (blob[4 + i] & 1) continue;
        memcpy(&x, blob + 4 + 9 * top + 4 * i, 4); memcpy(&v, blob + 4 + top + 8 * i, 8);
        const U4 what = x >> 24, fd = x & 0xffffff;
        if (what == X_LINE) __w_line_exact = (U8)v;
        if (what < X_ID || what > X_DEV || fd >= NFD) continue;
        struct ofd *o = __w_fds.o[fd];
        if (what == X_MEM || what == X_DEV) {
            if (o || !(o = __w_alloc(sizeof *o))) continue;
            o->refs = 1;
            if (what == X_DEV) o->kind = F_DEV, o->pos = v & 255, o->flags = (int)(v >> 8);
            else {
                const long m = __w_section_map(v, 0);
                if (m < 0 && m > -4096) { __w_free(o); continue; }
                K(SetHandleInformation, v, 1, 1);
                o->kind = F_MEM; o->mem = (struct memf *)m;
            }
            __w_fds.o[fd] = o;
            if ((int)fd >= __w_fds.top) __w_fds.top = (int)fd + 1;
        } else if (o && o->kind == F_FILE) {
            if (what == X_ID) o->id = (U8)v;
            else { K(SetHandleInformation, v, 1, 1); if (what == X_TOK) o->tok = v; else o->tab = v; }
        }
    }
    if (tr && tr->args) {
        extern char *__w_given_args;
        extern long __w_given_nargs;
        /* (a copy: a program may write to its arguments, and a forked child has only this library's memory) */
        char *m = (char *)K(MapViewOfFile, tr->args, 4, 0, 0, 0), *q = m;
        for (U4 i = 0; q && i < tr->nargs; i++) q += strlen(q) + 1;
        if (m && (__w_given_args = __w_alloc((size_t)(q - m) + 1)) != 0) memcpy(__w_given_args, m, (size_t)(q - m));
        if (m) K(UnmapViewOfFile, L(m));
        __w_given_nargs = tr->nargs;
        K(CloseHandle, tr->args);
    }
}
