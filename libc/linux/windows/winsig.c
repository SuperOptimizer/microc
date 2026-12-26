/* winsig.c - threads, and signals: Windows' exceptions and console events, and what programs of this library send
   each other, delivered as Linux does. A signal for a thread that runs the program's own code interrupts it there: the
   thread is stopped, a frame with its registers is put on its stack and it goes on in the handler (start.S,
   __win_sigentry). One for a thread inside a system call waits for the end of the call, which it cuts short (EINTR). */
#include "win.h"

__thread struct wth __w_me;
static struct wth *threads; /* the first is the program's first */
static volatile int tlock;
static struct sigaction act[65];
static volatile unsigned long ppending; /* for the process, no thread free to take it yet */
static U4 main_tid;
extern const char __ehdr_start[], _end[];

struct ctx { /* CONTEXT */
    U8 home[6];
    U4 flags, mxcsr;
    unsigned short cs, ds, es, fs, gs, ss;
    U4 eflags;
    U8 dr[6];
    U8 rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15, rip;
    unsigned char fx[512], vec[416];
    U8 dbg[6];
};
_Static_assert(sizeof(struct ctx) == 1232);
struct xrec { U4 code, flags; struct xrec *next; void *addr; U4 n, pad; U8 info[15]; };
struct frame { /* the front is Linux's ucontext; the offsets are in start.S */
    U8 uc_flags, uc_link;
    stack_t uc_stack;
    U8 gregs[23]; /* r8 - r15 rdi rsi rbp rbx rdx rax rcx rsp rip eflags cs err trapno oldmask cr2 */
    U8 fpregs, res[8], sigmask[16];
    siginfo_t si;
    long sig;
    unsigned long mask_was;
    char pad[1024 - 568];
    U8 iret[8];
    unsigned char xsave[];
};
_Static_assert(offsetof(struct frame, gregs) == 40 && offsetof(struct frame, xsave) == 1088);
void __win_sigentry(void);
void __win_cb_exception(void);
void __win_cb_unhandled(void);
void __win_cb_ctrl(void);
void __win_cb_timer(void);
void __win_cb_sigthread(void);
void __win_cb_parent(void);
void __win_thread_entry(void);

#define BIT(s) (1ul << ((s) - 1))
#define SYNC (BIT(SIGSEGV) | BIT(SIGBUS) | BIT(SIGILL) | BIT(SIGFPE) | BIT(SIGTRAP))
static int ignored(int sig)
{
    if (act[sig].sa_handler == SIG_IGN) return 1;
    return act[sig].sa_handler == SIG_DFL && (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT);
}

/* ---- events and waiting ---- */
long __w_sigev(void)
{
    struct wth *t = ME();
    if (!t) return 0;
    if (!t->sigev) t->sigev = K(CreateEventW, 0, 1, 0, 0);
    return t->sigev;
}
long __w_ioev(void)
{
    struct wth *t = ME();
    if (!t) return 0;
    if (!t->ioev) t->ioev = K(CreateEventW, 0, 1, 0, 0);
    return t->ioev;
}
int __w_sig(void)
{
    const struct wth *t = ME();
    return t && ((t->pending | ppending) & ~t->mask) != 0;
}
long __w_wait(const long *h, long n, long ms)
{
    long v[64];
    if (n > 63) n = 63;
    for (long i = 0; i < n; i++) v[i] = h[i];
    const long e = __w_sigev();
    if (e) v[n] = e;
    for (;;) {
        if (e) { K(ResetEvent, e); if (__w_sig()) return -EINTR; }
        const long r = K(WaitForMultipleObjects, n + (e != 0), L(v), 0, ms < 0 || ms > 0x7ffffff0 ? 0xffffffffL : ms) & 0xffffffffL;
        if (r < n) return r;
        if (r == 258) return -ETIMEDOUT;
        if (r != n) return __w_err();
        if (__w_sig()) return -EINTR;
    }
}

/* ---- threads ---- */
static void unlist(struct wth *t)
{
    __lock(&tlock);
    for (struct wth **p = &threads; *p; p = &(*p)->next) if (*p == t) { *p = t->next; break; }
    __unlock(&tlock);
}
void __w_thread_enter(long h)
{
    struct wth *t = &__w_me;
    if (t->tid) return;
    if (!h) K(DuplicateHandle, -1, -2, -1, L(&h), 0, 0, 2);
    t->h = h;
    t->tid = (U4)K0(GetCurrentThreadId);
    __lock(&tlock);
    struct wth **p = &threads;
    if (*p) p = &(*p)->next; /* (the first thread stays first) */
    else main_tid = t->tid;
    t->next = *p; *p = t;
    __unlock(&tlock);
}
long __w_gettid(void)
{
    /* (the first thread's id is the process's, as Linux has it) */
    const long t = K0(GetCurrentThreadId);
    return (U4)t == main_tid ? K0(GetCurrentProcessId) : t;
}
struct wstart { int (*fn)(void *); void *arg, *fs; int *ctid; char *hi, *lo; long h; unsigned long mask; char *oldhi, *oldlo, *unmap; long unmapn; char *oldbase; };
void __win_get_stack(char **hi_lo);

static void on_own_stack(void *p)
{
    struct wstart *w = p;
    int (*const fn)(void *) = w->fn;
    void *const arg = w->arg;
    fn(arg);
    __w_thread_end(0, 0);
}
static __thread struct wstart mine;
void __win_thread_main(struct wstart *s)
{
    __win_set_fs(s->fs);
    mine = *s;
    __w_free(s);
    __win_get_stack(&mine.oldhi);
    struct wth *t = &__w_me;
    t->clear = mine.ctid; t->mask = mine.mask; t->lo = mine.lo; t->hi = mine.hi;
    __w_thread_enter(mine.h);
    if (mine.hi - mine.lo >= 3 * ZONE) { /* (the library's own stacks have the room: STACK_MORE in pthread.c) */
        t->lo = mine.lo += ZONE;
        __w_zone(mine.lo);
        mine.oldbase = __win_set_zone(mine.lo - ZONE, ZONE_KEPT);
    }
    __win_switch(mine.hi, mine.lo, on_own_stack, &mine);
}
static void last_words(void *p)
{
    struct wstart w = *(struct wstart *)p; /* (its thread's memory may go with the stack) */
    int *c = __w_me.clear;
    __win_set_fs(0);
    if (w.unmap) __w_munmap(w.unmap, w.unmapn);
    if (c) { __atomic_store_n(c, 0, __ATOMIC_SEQ_CST); K(WakeByAddressAll, L(c)); }
    for (;;) K(ExitThread, 0);
}
/* a thread is no longer one of ours: also one that a DLL made (windll.c) */
void __w_thread_leave(void)
{
    struct wth *t = &__w_me;
    t->insys = 1;
    unlist(t);
    if (t->ioev) K(CloseHandle, t->ioev);
    if (t->sigev) K(CloseHandle, t->sigev);
    if (t->timer) K(CloseHandle, t->timer);
    if (t->h) K(CloseHandle, t->h);
}
/* the thread ends, off its stack, which goes too if named; then whoever waits for its id is told */
void __w_thread_end(char *unmap, long n)
{
    struct wth *t = &__w_me;
    __w_thread_leave();
    if (!mine.oldhi) { /* the program's first thread */
        if (t->clear) { __atomic_store_n(t->clear, 0, __ATOMIC_SEQ_CST); K(WakeByAddressAll, L(t->clear)); }
        __win_set_fs(0);
        for (;;) K(ExitThread, 0);
    }
    mine.unmap = unmap; mine.unmapn = n;
    if (mine.oldbase) {
        if (!unmap) K(VirtualAlloc, L(mine.lo - ZONE), ZONE, 0x1000, 4); /* (the stack may be another thread's next) */
        __win_set_zone(mine.oldbase, 0);
    }
    __win_switch(mine.oldhi - 4096, mine.oldlo, last_words, &mine);
    __builtin_trap();
}
long __clone(int (*fn)(void *), void *stack, long flags, void *arg, int *ptid, void *tls, int *ctid)
{
    (void)flags;
    struct wstart *s = __w_alloc(sizeof *s);
    if (!s) return -ENOMEM;
    char *fs = (char *)tls + __tls.bias + __tls.memsz - __TCB_SIZE;
    *(char **)fs = fs;
    const struct __pthread *td = arg;
    struct wth *me = ME();
    *s = (struct wstart){.fn = fn, .arg = arg, .fs = fs, .ctid = ctid, .hi = stack, .lo = td->map + td->guard, .mask = me ? me->mask : 0};
    U4 id = 0;
    /* (Windows' own stack is for its start and end alone. Suspended until the id is in place) */
    const long h = K(CreateThread, 0, 65536, L(__win_thread_entry), L(s), 4 | 0x10000, L(&id));
    if (!h) { __w_free(s); return -EAGAIN; }
    s->h = h;
    *ptid = (int)id;
    K(ResumeThread, h);
    return (long)id;
}
void __unmap_exit(void *map, size_t size) { __w_thread_end(map, L(size)); }

/* ---- the frame ---- */
static long xsave_size(void)
{
    static long n;
    if (!n) {
        unsigned a = 13, b, c = 0, d;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        n = b < 576 ? 576 : b;
    }
    return n;
}
static int ours(U8 rip) { return (rip >= (U8)__ehdr_start && rip < (U8)_end) || (rip >= ARENA_LO && rip < ARENA_HI); }

/* c, stopped at some instruction of thread t, is to go on in the handler of si's signal. With live: this is an exception's
   handler on that very stack, below c's end of it, and what Windows keeps there (c itself) is needed until it goes on */
static int push_frame(struct wth *t, struct ctx *c, int live, const siginfo_t *si, int trap, U8 err)
{
    const int sig = si->si_signo;
    const struct sigaction *a = &act[sig];
    const long n = (long)sizeof(struct frame) + xsave_size();
    char *sp = (char *)c->rsp - 128, *const now = (char *)__builtin_frame_address(0) - 16384;
    if (live && now < sp && sp - now < 1 << 20) sp = now;
    if ((a->sa_flags & SA_ONSTACK) && t->alt && !(t->altfl & 2) && !(sp >= t->alt && sp < t->alt + t->altn)) sp = t->alt + t->altn;
    else if (t->hi && sp < t->hi && sp >= t->lo && sp - n - 4096 < t->lo) return 0; /* no room for it */
    struct frame *f = (struct frame *)(L(sp - n) & ~63L);
    memset(f, 0, sizeof *f + 576);
    const U8 g[23] = {c->r8, c->r9, c->r10, c->r11, c->r12, c->r13, c->r14, c->r15, c->rdi, c->rsi, c->rbp, c->rbx, c->rdx, c->rax,
                      c->rcx, c->rsp, c->rip, c->eflags, 0x33 | (U8)0x2b << 48, err, (U8)trap, t->mask, (U8)si->si_addr};
    memcpy(f->gregs, g, sizeof g);
    f->fpregs = (U8)f->xsave;
    f->uc_stack = (stack_t){t->alt, t->altfl, t->altn};
    f->sigmask[0] = f->mask_was = t->mask;
    f->si = *si; f->sig = sig;
    t->mask |= *(const unsigned long *)&a->sa_mask | (a->sa_flags & SA_NODEFER ? 0 : BIT(sig));
    c->rsp = (U8)f; c->rip = (U8)__win_sigentry; c->eflags &= ~0x500u;
    return 1;
}
static void call_handler(int sig, siginfo_t *si, void *uc)
{
    const struct sigaction a = act[sig];
    if (a.sa_flags & SA_RESETHAND) act[sig].sa_handler = SIG_DFL;
    if (a.sa_handler == SIG_DFL || a.sa_handler == SIG_IGN) return;
    if (a.sa_flags & SA_SIGINFO) a.sa_sigaction(sig, si, uc);
    else a.sa_handler(sig);
}
void __win_sigrun(struct frame *f)
{
    struct wth *t = &__w_me;
    call_handler((int)f->sig, &f->si, f);
    t->mask = f->sigmask[0];
    if (__w_sig()) __w_run_signals(0, -1);
    f->iret[0] = f->gregs[16]; f->iret[1] = 0x33; f->iret[2] = f->gregs[17] & ~0x100ul; f->iret[3] = f->gregs[15]; f->iret[4] = 0x2b;
}

/* ---- exceptions ---- */
void __w_say(const char *s) { U4 did; K(WriteFile, K(GetStdHandle, -12), L(s), strlen(s), L(&did), 0); }
static char *hex(char *p, U8 v)
{
    *p++ = '0'; *p++ = 'x';
    int k = 60;
    while (k > 0 && !(v >> k & 15)) k -= 4;
    for (; k >= 0; k -= 4) *p++ = "0123456789abcdef"[v >> k & 15];
    *p = 0;
    return p;
}
static const char *const signame[32] = {"", "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL", "USR1", "SEGV", "USR2",
    "PIPE", "ALRM", "TERM", "STKFLT", "CHLD", "CONT", "STOP", "TSTP", "TTIN", "TTOU", "URG", "XCPU", "XFSZ", "VTALRM", "PROF", "WINCH", "IO", "PWR", "SYS"};
static void report(int sig, U8 addr, U8 rip)
{
    char b[160], *p = b;
    memcpy(p, "killed by SIG", 13); p += 13;
    strcpy(p, signame[sig]); p += strlen(p);
    memcpy(p, ": address ", 10); p = hex(p + 10, addr);
    memcpy(p, ", code at ", 10); p = hex(p + 10, rip);
    *p++ = '\n'; *p = 0;
    __w_say(b);
    const char *const g = __atomic_load_n(&__w_nomem, __ATOMIC_ACQUIRE);
    if (g && sig == SIGSEGV && addr >= (U8)g && addr < (U8)g + 0x200000) __w_memsay(b, "out of memory"), __w_say(b);
}
/* Ended by a signal: the exit code says so to a parent of our kind (winproc.c), and & 255 is what a shell says. */
void __w_die(int sig)
{
    for (;;) K(TerminateProcess, -1, 0xC0DE0080L | sig);
}
static int decode(const struct xrec *r, struct ctx *c, siginfo_t *si, int *trap, U8 *err)
{
    memset(si, 0, sizeof *si);
    *trap = 13; *err = 0;
    si->si_addr = (void *)c->rip;
    switch (r->code) {
    case 0xC0000005: case 0x80000001: {
        struct { char *base, *abase; U4 aprot, p0; U8 size; U4 state, prot, type, p1; } m;
        si->si_signo = SIGSEGV; si->si_addr = (void *)r->info[1]; *trap = 14;
        *err = 4 | (r->info[0] == 1 ? 2 : r->info[0] == 8 ? 16 : 0);
        si->si_code = K(VirtualQuery, r->info[1], L(&m), sizeof m) && m.state == 0x1000 ? 2 : 1;
        if (r->info[1] == ~0ul) si->si_addr = 0, si->si_code = 128; /* (no canonical address: Windows does not say which) */
        return 1;
    }
    case 0xC0000006: si->si_signo = SIGBUS; si->si_code = 2; si->si_addr = (void *)r->info[1]; return 1;
    case 0x80000002: si->si_signo = SIGBUS; si->si_code = 1; *trap = 17; return 1;
    case 0xC000001D: si->si_signo = SIGILL; si->si_code = 2; *trap = 6; return 1;
    case 0xC0000096: si->si_signo = SIGSEGV; si->si_code = 128; si->si_addr = 0; return 1;
    case 0xC0000094: case 0xC0000095: si->si_signo = SIGFPE; si->si_code = 1; *trap = 0; return 1;
    case 0xC000008C: si->si_signo = SIGFPE; si->si_code = 8; return 1;
    case 0xC000008E: si->si_signo = SIGFPE; si->si_code = 3; *trap = 19; return 1;
    case 0xC000008D: case 0xC0000093: si->si_signo = SIGFPE; si->si_code = 5; *trap = 19; return 1;
    case 0xC000008F: si->si_signo = SIGFPE; si->si_code = 6; *trap = 19; return 1;
    case 0xC0000090: case 0xC0000092: case 0xC00002B4: case 0xC00002B5: si->si_signo = SIGFPE; si->si_code = 7; *trap = 19; return 1;
    case 0xC0000091: si->si_signo = SIGFPE; si->si_code = 4; *trap = 19; return 1;
    case 0x80000003: si->si_signo = SIGTRAP; si->si_code = 128; *trap = 3; return 1;
    case 0x80000004: si->si_signo = SIGTRAP; si->si_code = 2; *trap = 1; return 1;
    case 0xC00000FD: si->si_signo = SIGSEGV; si->si_code = 2; si->si_addr = (void *)r->info[1]; *trap = 14; return 1;
    }
    return 0;
}
long __win_exception(void **ptrs)
{
    const struct xrec *r = ptrs[0];
    struct ctx *c = ptrs[1];
    siginfo_t si;
    int trap;
    U8 err;
    if (r->code == 0xC0000005 && __w_lazy_fault((char *)r->info[1])) return -1;
    if (!ours(c->rip) && !(r->code == 0xC0000005 && r->info[0] == 8)) return 0; /* a DLL's own affair, until nobody takes it */
    if (!decode(r, c, &si, &trap, &err)) return 0;
    const int sig = si.si_signo;
    struct wth *t = ME();
    if (r->code == 0x80000003) c->rip++;
    if (act[sig].sa_handler == SIG_IGN && sig == SIGTRAP) return -1;
    if (!t || act[sig].sa_handler == SIG_DFL || act[sig].sa_handler == SIG_IGN || (t->mask & BIT(sig)) || !push_frame(t, c, 1, &si, trap, err)) {
        report(sig, (U8)si.si_addr, c->rip);
        __w_die(sig);
    }
    return -1;
}
long __win_unhandled(void **ptrs)
{
    const struct xrec *r = ptrs[0];
    struct ctx *c = ptrs[1];
    siginfo_t si;
    int trap;
    U8 err;
    if (!decode(r, c, &si, &trap, &err)) si.si_signo = SIGABRT, si.si_addr = (void *)(U8)r->code;
    report(si.si_signo, (U8)si.si_addr, c->rip);
    __w_die(si.si_signo);
}

/* ---- delivery ---- */
/* the pending signals of this thread, their handlers called one after the other; r: what the call it was in returns */
long __w_run_signals(long r, long n)
{
    struct wth *t = &__w_me;
    int restart = 1;
    unsigned long todo, back = t->mask;
    if (t->restore) back = t->saved, t->restore = 0;
    while ((todo = (t->pending | ppending) & ~t->mask) != 0) {
        const int sig = __builtin_ctzl(todo) + 1;
        if (t->pending & BIT(sig)) __atomic_fetch_and(&t->pending, ~BIT(sig), __ATOMIC_SEQ_CST);
        else if (!(__atomic_fetch_and(&ppending, ~BIT(sig), __ATOMIC_SEQ_CST) & BIT(sig))) continue;
        if (ignored(sig)) continue;
        if (act[sig].sa_handler == SIG_DFL) __w_die(sig);
        struct { U8 u[125]; } uc = {{0}};
        siginfo_t si;
        memset(&si, 0, sizeof si);
        si.si_signo = sig;
        uc.u[37] = back;
        if (!(act[sig].sa_flags & SA_RESTART)) restart = 0;
        const unsigned long was = t->mask;
        const int in = t->insys;
        t->mask |= *(unsigned long *)&act[sig].sa_mask | (act[sig].sa_flags & SA_NODEFER ? 0 : BIT(sig));
        t->insys = 0;
        call_handler(sig, &si, &uc);
        t->insys = in;
        t->mask = was;
    }
    t->mask = back;
    /* (the calls Linux restarts: not poll, select, the sleeps, sigsuspend, sigtimedwait) */
    if (r == -EINTR && restart && n != 7 && n != 23 && n != 270 && n != 271 && n != 35 && n != 230 && n != 130 && n != 128) return -512;
    return r;
}

/* once: thread t made to notice what is pending. The list is locked */
static void nudge(struct wth *t)
{
    if (t->insys) {
        volatile int *w = t->waitaddr;
        if (t->sigev) K(SetEvent, t->sigev);
        if (w) K(WakeByAddressAll, L(w));
        K(CancelSynchronousIo, t->h);
        return;
    }
    /* (the entry points are found before anything is stopped: finding them takes locks) */
    static _Alignas(16) struct ctx c; /* (under tlock) */
    static void *susp, *res, *get, *set;
    if (!set) { susp = __win_sym("SuspendThread"); res = __win_sym("ResumeThread"); get = __win_sym("GetThreadContext"); set = __win_sym("SetThreadContext"); }
    if ((int)KP(susp, t->h) < 0) return;
    memset(&c, 0, sizeof c);
    c.flags = 0x100003; /* control and integer registers; the vector ones stay as they are */
    if ((int)KP(get, t->h, L(&c)) && !t->insys && ours(c.rip)) {
        const unsigned long todo = (t->pending | ppending) & ~t->mask;
        if (todo) {
            const int sig = __builtin_ctzl(todo) + 1;
            siginfo_t si;
            memset(&si, 0, sizeof si);
            si.si_signo = sig;
            if (push_frame(t, &c, 0, &si, 0, 0)) {
                if (t->pending & BIT(sig)) t->pending &= ~BIT(sig); else ppending &= ~BIT(sig);
                KP(set, t->h, L(&c));
            }
        }
    }
    KP(res, t->h);
}
static long exec_pid;
static long kill_one(long pid, long sig);
/* tid 0: to the process. Called on any thread, also one Windows made */
static long deliver(U4 tid, int sig, int tries)
{
    struct wth *t, *me = ME();
    if (exec_pid && !tid) return kill_one(exec_pid, sig);
    if (ignored(sig)) return 0;
    __lock(&tlock);
    for (t = threads; t; t = t->next) if (tid ? t->tid == tid : !(t->mask & BIT(sig))) break;
    if (tid && !t) { __unlock(&tlock); return -ESRCH; }
    if (act[sig].sa_handler == SIG_DFL && t && !(t->mask & BIT(sig))) { __unlock(&tlock); __w_die(sig); }
    volatile unsigned long *p = tid ? &t->pending : &ppending;
    __atomic_fetch_or(p, BIT(sig), __ATOMIC_SEQ_CST);
    if (!tid && !t) /* everybody blocks it: somebody may be in sigtimedwait */
        for (t = threads; t; t = t->next) if (t->sigev) K(SetEvent, t->sigev);
    if (t && t != me) {
        struct wth *const want = t;
        for (int i = 0; i < tries && (*p & BIT(sig)); i++) {
            for (t = threads; t && t != want; t = t->next) ;
            if (!t) break;
            nudge(t);
            __unlock(&tlock);
            if (*p & BIT(sig)) K(Sleep, i < 4 ? 0 : 1);
            __lock(&tlock);
        }
    }
    __unlock(&tlock);
    return 0;
}
long __w_raise(int sig) { return deliver(__w_me.tid, sig, 1); }
long __w_tkill(long tid, long sig)
{
    if (sig < 0 || sig > 64) return -EINVAL;
    if (tid == K0(GetCurrentProcessId)) tid = main_tid;
    if (!sig) {
        long r = -ESRCH;
        __lock(&tlock);
        for (struct wth *t = threads; t; t = t->next) if (t->tid == (U4)tid) r = 0;
        __unlock(&tlock);
        return r;
    }
    return deliver((U4)tid, (int)sig, 50);
}

/* ---- signals from other processes: an event and a word of bits, by names that have the process's id ---- */
static volatile unsigned long *box;
static long boxev;
static void box_name(W *w, long pid, char what)
{
    static const char s[] = "Local\\mcc-signals-";
    int n = 0;
    char d[16];
    for (int i = 0; s[i]; i++) w[n++] = (W)s[i];
    int k = 0;
    do d[k++] = (char)('0' + pid % 10); while ((pid /= 10) != 0);
    while (k) w[n++] = (W)d[--k];
    w[n++] = '-'; w[n++] = (W)what; w[n] = 0;
}
void __win_sigthread(void)
{
    for (;;) {
        K(WaitForSingleObject, boxev, 0xffffffffL);
        const unsigned long b = __atomic_exchange_n(box, 0, __ATOMIC_SEQ_CST);
        for (int s = 1; s <= 64; s++) if (b & BIT(s)) deliver(0, s, 1000);
    }
}
static volatile int boxlock;
static void box_open(void)
{
    W w[64];
    U4 id;
    __lock(&boxlock);
    if (!box) {
        const long pid = K0(GetCurrentProcessId);
        box_name(w, pid, 'm');
        const long m = K(CreateFileMappingW, -1, 0, 4, 0, 4096, L(w));
        volatile unsigned long *b = m ? (void *)K(MapViewOfFile, m, 2, 0, 0, 0) : 0;
        box_name(w, pid, 'e');
        boxev = K(CreateEventW, 0, 0, 0, L(w));
        if (b && boxev) {
            __atomic_store_n(&box, b, __ATOMIC_RELEASE);
            const long h = K(CreateThread, 0, 65536, L(__win_cb_sigthread), 0, 0x10000, L(&id));
            if (h) K(CloseHandle, h);
        }
    }
    __unlock(&boxlock);
}
static long kill_one(long pid, long sig)
{
    W w[64];
    if (pid == K0(GetCurrentProcessId)) {
        if (!sig) return 0;
        const struct wth *t = ME();
        if (t && !(t->mask & BIT(sig))) return __w_raise((int)sig);
        return deliver(0, (int)sig, 50);
    }
    long mine = __w_pid_handle(pid);
    const long h = mine ? mine : K(OpenProcess, 0x101001, 0, pid); /* (to end it, to ask, to wait) */
    if (!h) return __w_last() == 5 ? -EPERM : -ESRCH;
    const int gone = K(WaitForSingleObject, h, 0) == 0;
    long r = 0;
    if (gone) r = mine ? 0 : -ESRCH;
    else if (sig && sig != SIGCHLD && sig != SIGURG && sig != SIGWINCH && sig != SIGCONT) {
        box_name(w, pid, 'm');
        const long m = sig == SIGKILL ? 0 : K(OpenFileMappingW, 2, 0, L(w));
        volatile unsigned long *b = m ? (void *)K(MapViewOfFile, m, 2, 0, 0, 0) : 0;
        box_name(w, pid, 'e');
        const long e = b ? K(OpenEventW, 2, 0, L(w)) : 0;
        if (e) { __atomic_fetch_or(b, BIT(sig), __ATOMIC_SEQ_CST); K(SetEvent, e); K(CloseHandle, e); }
        else r = (int)K(TerminateProcess, h, 0xC0DE0080L | sig) ? 0 : __w_err(); /* it handles none */
        if (b) K(UnmapViewOfFile, L(b));
        if (m) K(CloseHandle, m);
    }
    if (!mine) K(CloseHandle, h);
    return r;
}
struct pe32 { U4 size, usage, pid, p0; U8 heap; U4 module, threads, parent, pri, flags; W exe[260]; };
/* a process and what descends from it stands for a process group. A child is one that names it as its parent and began
   while it ran (__w_lived) */
static long kill_tree(long pid, long sig, int depth)
{
    long n = 0;
    U8 born, died, b, d;
    if (!__w_lived(pid, &born, &died)) return 0;
    const long s = K(CreateToolhelp32Snapshot, 2, 0);
    if (s != BAD && depth < 20) {
        struct pe32 e = {.size = sizeof e};
        for (int ok = (int)K(Process32FirstW, s, L(&e)); ok; ok = (int)K(Process32NextW, s, L(&e)))
            if (e.parent == (U4)pid && e.pid != (U4)pid && e.pid && __w_lived(e.pid, &b, &d) && !d && b >= born && (!died || b <= died))
                n += kill_tree(e.pid, sig, depth + 1);
    }
    if (s != BAD) K(CloseHandle, s);
    if (!died && (depth || pid != K0(GetCurrentProcessId))) n += kill_one(pid, sig) == 0;
    return n;
}
long __w_kill(long pid, long sig)
{
    if (sig < 0 || sig > 64) return -EINVAL;
    if (pid > 0) return kill_one(pid, sig);
    if (pid == -1) return -EPERM;
    const long self = K0(GetCurrentProcessId), top = pid ? -pid : self;
    const long n = kill_tree(top, sig, 0);
    if (top == self) return kill_one(self, sig);
    return n ? 0 : -ESRCH;
}

long __win_ctrl(U4 type)
{
    const int sig = type <= 1 ? SIGINT : SIGTERM; /* ^C, ^Break; the window closed, log-off, shutdown */
    if (act[sig].sa_handler == SIG_DFL) return 0; /* Windows ends the process (0xC000013A) */
    deliver(0, sig, 1000);
    if (type > 1) K(Sleep, 10000); /* (when this returns the process goes) */
    return 1;
}

/* ---- the calls ---- */
long __w_sigaction(long sig, const struct sigaction *a, struct sigaction *old)
{
    if (sig < 1 || sig > 64) return -EINVAL;
    const struct sigaction was = act[sig];
    if (a) {
        if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
        const struct wth *t = ME();
        if (!(t && t->vf)) {
            act[sig] = *a;
            if (!(BIT(sig) & SYNC) && a->sa_handler != SIG_DFL && !box) box_open();
            if (sig == SIGCHLD && a->sa_handler != SIG_DFL && a->sa_handler != SIG_IGN) __w_chld_watch();
        }
    }
    if (old) *old = was;
    return 0;
}
long __w_sigmask(long how, const unsigned long *set, unsigned long *old)
{
    struct wth *t = ME();
    if (!t) return 0;
    const unsigned long was = t->mask;
    if (set) {
        const unsigned long s = *set & ~(BIT(SIGKILL) | BIT(SIGSTOP));
        if (how < 0 || how > 2) return -EINVAL;
        t->mask = how == 0 ? was | s : how == 1 ? was & ~s : s;
    }
    if (old) *old = was;
    return 0;
}
long __w_sigpending(void) { return L((__w_me.pending | ppending) & __w_me.mask); }
long __w_altstack(const stack_t *s, stack_t *old)
{
    struct wth *t = &__w_me;
    if (old) *old = (stack_t){t->alt, t->alt ? t->altfl : 2, t->altn};
    if (s) { t->alt = s->ss_flags & 2 ? 0 : s->ss_sp; t->altn = s->ss_size; t->altfl = s->ss_flags; }
    return 0;
}
long __w_sigsuspend(unsigned long mask)
{
    struct wth *t = &__w_me;
    t->saved = t->mask; t->restore = 1;
    t->mask = mask & ~(BIT(SIGKILL) | BIT(SIGSTOP));
    for (;;) {
        while (!__w_sig()) __w_wait(0, 0, -1);
        /* (one that is ignored does not end the wait) */
        const unsigned long todo = (t->pending | ppending) & ~t->mask;
        const int sig = __builtin_ctzl(todo) + 1;
        if (!ignored(sig)) return -EINTR;
        t->pending &= ~BIT(sig); __atomic_fetch_and(&ppending, ~BIT(sig), __ATOMIC_SEQ_CST);
    }
}
long __w_sigwait(unsigned long set, siginfo_t *si, const struct timespec *ts)
{
    struct wth *t = &__w_me;
    const long end = ts ? K0(GetTickCount64) + __w_ms(ts) : 0;
    for (;;) {
        const long ev = __w_sigev();
        K(ResetEvent, ev);
        const unsigned long got = (t->pending | ppending) & set;
        if (got) {
            const int sig = __builtin_ctzl(got) + 1;
            if (t->pending & BIT(sig)) __atomic_fetch_and(&t->pending, ~BIT(sig), __ATOMIC_SEQ_CST);
            else if (!(__atomic_fetch_and(&ppending, ~BIT(sig), __ATOMIC_SEQ_CST) & BIT(sig))) continue;
            if (si) { memset(si, 0, sizeof *si); si->si_signo = sig; }
            return sig;
        }
        if (__w_sig()) return -EINTR;
        long left = ts ? end - K0(GetTickCount64) : 1000;
        if (ts && left <= 0) return -EAGAIN;
        K(WaitForSingleObject, ev, left > 1000 ? 1000 : left);
    }
}

/* ---- timers: the three interval timers, all by the clock on the wall ---- */
static struct { long h, end, every; } tim[3];
static const int timsig[3] = {SIGALRM, SIGVTALRM, SIGPROF};
void __win_timer(long which)
{
    if (tim[which].every) tim[which].end = K0(GetTickCount64) + tim[which].every;
    deliver(0, timsig[which], 5);
}
long __w_itimer(long which, const long *v, long *old)
{
    if (which < 0 || which > 2) return -EINVAL;
    if (old) {
        long left = tim[which].h ? tim[which].end - K0(GetTickCount64) : 0;
        if (tim[which].h && left <= 0) left = tim[which].every ? 1 : 0;
        old[0] = tim[which].every / 1000; old[1] = tim[which].every % 1000 * 1000;
        old[2] = left / 1000; old[3] = left % 1000 * 1000;
    }
    if (v) {
        const long every = v[0] * 1000 + (v[1] + 999) / 1000, first = v[2] * 1000 + (v[3] + 999) / 1000;
        if (tim[which].h) K(DeleteTimerQueueTimer, 0, tim[which].h, 0), tim[which].h = 0;
        tim[which].every = every;
        if (first) {
            tim[which].end = K0(GetTickCount64) + first;
            if (!(int)K(CreateTimerQueueTimer, L(&tim[which].h), 0, L(__win_cb_timer), which, first, every, 0)) return -EAGAIN;
        }
    }
    return 0;
}

/* ---- prctl(PR_SET_PDEATHSIG): the parent's end, waited for by one of Windows' own threads. It outlives an execve as it
   does on Linux: this process stands for the program then, and one killed takes that along (__w_exec) ---- */
static struct { long wait, parent; volatile int sig; } pdeath;
void __win_parent(void)
{
    const int s = pdeath.sig;
    if (s == SIGKILL) __w_die(s);
    if (s) __w_kill(K0(GetCurrentProcessId), s);
}
long __w_pdeathsig(long sig, long parent)
{
    if (sig < 0 || sig > 64) return -EINVAL;
    pdeath.sig = (int)sig;
    if (sig && !pdeath.wait) {
        if (!pdeath.parent) pdeath.parent = K(OpenProcess, 0x100000 /* SYNCHRONIZE */, 0, parent);
        if (pdeath.parent) K(RegisterWaitForSingleObject, L(&pdeath.wait), pdeath.parent, L(__win_cb_parent), 0, 0xffffffffL, 8 /* once */);
    }
    return 0;
}

/* at the start, and in a forked child */
void __w_sig_init(void)
{
    K(SetErrorMode, 0x8003);
    K(AddVectoredExceptionHandler, 1, L(__win_cb_exception));
    K(SetUnhandledExceptionFilter, L(__win_cb_unhandled));
    K(SetConsoleCtrlHandler, L(__win_cb_ctrl), 1);
}
void __w_sig_fork(void)
{
    struct wth *t = &__w_me;
    int any = 0;
    tlock = boxlock = 0;
    box = 0; boxev = 0; ppending = 0;
    threads = 0;
    t->tid = 0; t->h = t->ioev = t->sigev = t->timer = 0; t->pending = 0; t->waitaddr = 0;
    memset(tim, 0, sizeof tim);
    memset(&pdeath, 0, sizeof pdeath);
    __w_thread_enter(0);
    __w_sig_init();
    for (int s = 1; s <= 64; s++) any |= !(BIT(s) & SYNC) && act[s].sa_handler != SIG_DFL;
    if (any) box_open();
}
/* execve: this process stands for another now, which gets its signals */
void __w_sig_exec(long pid)
{
    for (int s = 1; s <= 64; s++) if (act[s].sa_handler != SIG_IGN) act[s].sa_handler = SIG_DFL;
    ppending = 0;
    exec_pid = pid;
}
