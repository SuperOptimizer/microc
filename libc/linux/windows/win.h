/* win.h - what the files of linux/windows share: Windows' entry points by name, descriptors, threads, processes. */
#ifndef MCC_WIN_H
#define MCC_WIN_H
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include "../src/thread.h"
#undef __syscall
long __syscall(long n, long a, long b, long c, long d, long e, long f); /* (x86-64's own numbers here) */

typedef unsigned short W;
typedef uint32_t U4;
typedef uint64_t U8;

long __wincall(void *fn, long n, const long *args);
extern void *__win_iat[3];
void *__win_sym(const char *name);                    /* of kernel32, kernelbase, ntdll */
void *__win_dllsym(const char *dll, const char *name); /* of another DLL, loaded now if it was not */
#define KP(p, ...) __extension__({ const long a_[] = {__VA_ARGS__}; __wincall(p, (long)(sizeof a_ / sizeof *a_), a_); })
#define K(name, ...) __extension__({ static void *p_; if (!p_) p_ = __win_sym(#name); KP(p_, __VA_ARGS__); })
#define K0(name) K(name, 0)
#define KD(dll, name, ...) __extension__({ static void *p_; if (!p_) p_ = __win_dllsym(dll, #name); KP(p_, __VA_ARGS__); })
#define L(x) ((long)(x))
#define BAD ((long)-1)
#define ARRAY(a) ((long)(sizeof(a) / sizeof *(a)))
/* GetLastError, and WSAGetLastError, which is the same: from where they read it. (Called by name, the first call's lookup
   would leave its own error there) */
static inline U4 __w_last(void) { U4 e; __asm__ volatile("movl %%gs:0x68, %0" : "=r"(e)); return e; }
extern const long __w_inherit[3]; /* a SECURITY_ATTRIBUTES: the handle may be passed to a child (only those named are) */
long __w_err(void);               /* GetLastError as a negated errno */
long __w_errno(U4 windows_error);

/* memory of this layer's own: it lies in the arena, which fork copies */
#define ARENA_LO 0x100000000000L
#define ARENA_HI 0x600000000000L
void *__w_alloc(size_t n); /* zeroed */
void __w_free(void *p);
long __w_mmap(long addr, long n, long prot, long fl, long fd, long off);
long __w_munmap(char *a, long n);
long __w_mprotect(char *a, long n, long prot);
long __w_mremap(long a, long old, long n, long fl);
long __w_madvise(char *a, long n, long what);
int __w_lazy_fault(char *a); /* memory promised and not yet committed: 1 if it is now */
extern char *__w_nomem;      /* where a touch got none, after a wait */
void __w_memsay(char *b, const char *s); /* "s: Windows has promised .." into b, 160 bytes or more */
void __w_say(const char *s); /* to standard error */
int __w_shared(const void *a); /* in a mapping other processes may share */
int __w_lazy_commit(char *p, long n);    /* all of that memory that lies there; 1 if there was any */
int __w_lazy(const char *p, long n);     /* some of it lies there */
long __w_section_map(long section, long n);
long __w_section_of(const void *a);
int __w_fork_memory(long parent, char *sp, char *stack_lo); /* in the child: the parent's private memory */
int __w_fork_maps(long parent);                             /* and its mappings, once the data is there */
void __w_maps_handles(void (*f)(long h, void *), void *ctx);

/* ---- descriptors ---- */
enum { F_FILE, F_CHAR, F_PIPE, F_DIR, F_MEM, F_SOCK, F_DEV, F_FIFO };
enum { DEV_ZERO, DEV_FULL, DEV_RANDOM };
struct ofd {
    long h;
    volatile int refs, lock;
    int kind, flags;     /* flags: open's */
    long par;            /* F_FILE: a second, overlapped handle, for pread and pwrite */
    long find, pos;      /* F_DIR: the search, how many names were given; F_DEV: which */
    volatile int eof;    /* F_DIR; F_SOCK: a listener (its pos is 1) that was shut down */
    int fam, type;       /* F_SOCK: the family and type */
    W *path;
    struct memf *mem;    /* F_MEM */
    long rcvto, sndto;   /* F_SOCK: time limits in ms, 0 none */
    U8 id;               /* F_FILE: what flock knows this open file by, in every process that has it: 0 none yet */
    long tok, tab;       /* and the handles that keep the lock (winlock.c) */
};
/* the text of a file that Windows has not: shared memory, so that a child reads on where its parent stopped */
struct memf { long pos, len; char b[]; };
#define NFD 8192
struct fdtab { struct ofd *o[NFD]; unsigned char cloexec[NFD]; int top; };
extern struct fdtab __w_fds;
struct ofd *__w_fd(long fd); /* with a reference, to be dropped */
void __w_drop(struct ofd *o);
long __w_fdnew(long h, int kind, int flags, W *path);
int __w_fdput(struct ofd *o, int from, int cloexec);
long __w_close(long fd);
long __w_rw(struct ofd *o, int wr, char *buf, long n);
void __w_fd_fork(void);
int __w_lock_id(struct ofd *o); /* flock: before another process gets the file; 0: not possible */
long __w_flock(struct ofd *o, long op);
#define LOCKED 0x4000000000000000L /* locks lie where nobody reads: Windows' are enforced */
long __w_lock_range(struct ofd *o, long op, long off, long n); /* op: 1 exclusive | 2 wait | 0 shared; 8 unlock */
int __w_pipe_state(struct ofd *o); /* bits of poll */
int __w_fifo_state(struct ofd *o);

/* ---- paths ---- */
#define PATHW 4096
long __w_path(long dir, const char *p, W *out);
long __w_name(long dir, const char *p, W *out, int last); /* with links followed, the last one too if asked */
long __w_utf8(const W *s, char *out, long cap); /* the length with the 0, or an error; / for \ */
size_t __w_len(const W *s);
W *__w_dup(const W *s);

/* ---- threads and signals ---- */
struct vfork_ctx {
    struct fdtab *fds;
    jmp_buf jb;
    long pid;
    int insys;
    W cwd[PATHW];
    int cwd_set;
};
struct wth {
    struct wth *next;
    U4 tid;
    long h;                       /* the thread, for others to suspend */
    volatile int insys;           /* inside __syscall: a signal waits for its end */
    volatile unsigned long pending;
    unsigned long mask, saved;    /* saved: the mask sigsuspend puts back once the handlers have run */
    int restore;
    int *clear;                   /* set_tid_address */
    volatile int *waitaddr;       /* a futex it may be asleep on */
    long ioev, sigev, timer;      /* events of its own, made when first needed */
    char *alt;
    size_t altn;
    int altfl;
    char *lo, *hi;                /* its stack */
    struct vfork_ctx *vf;
    char name[16];
};
void *__win_fs(void);
extern __thread struct wth __w_me;
#define ME() (__win_fs() ? &__w_me : (struct wth *)0)
void __w_thread_enter(long h);
void __w_thread_leave(void);
[[noreturn]] void __w_thread_end(char *unmap, long n);
int __w_sig(void);          /* a signal waits for this thread: the call it is in ends with EINTR */
long __w_sigev(void);       /* an event set when one comes */
long __w_ioev(void);
long __w_wait(const long *h, long n, long ms); /* WaitForMultipleObjects; -EINTR; -ETIMEDOUT */
long __w_raise(int sig);
void __w_sig_init(void);
[[noreturn]] void __w_die(int sig);
long __w_sigaction(long sig, const struct sigaction *a, struct sigaction *old);
long __w_sigmask(long how, const unsigned long *set, unsigned long *old);
long __w_run_signals(long r, long n);
long __w_kill(long pid, long sig);
long __w_tkill(long tid, long sig);
long __w_itimer(long which, const long *v, long *old);
long __w_sigwait(unsigned long set, siginfo_t *si, const struct timespec *t);
long __w_sigsuspend(unsigned long mask);
void __w_signals_handled(void (*f)(long h, void *), void *ctx);
void __w_chld_watch(void);
long __w_pdeathsig(long sig, long parent);

/* ---- processes ---- */
long __w_fork(void);
void __w_fork_child(const unsigned char *blob);
long __w_exec(const char *path, char **argv, char **envp);
long __w_waitpid(long pid, int *st, long opt, long *ru);
long __w_pid_handle(long pid); /* of a child, or 0 */
int __w_lived(long pid, U8 *born, U8 *died); /* died: 0 while it runs */
void __w_sigchld_all(void (*f)(long h));
[[noreturn]] void __w_exit(int code);
extern const char *__w_forked_dlls[8];
void __win_switch(char *hi, char *lo, void (*fn)(void *), void *arg); /* runs fn on another stack; never returns */
void __win_set_stack(char *hi, char *lo);
char *__win_set_zone(char *base, long bytes);
#define ZONE 0x10000L /* below a stack's end: the guard page that tells of its overflow, and room to handle that in */
#define ZONE_KEPT 0xC000L
void __w_zone(char *lo); /* makes [lo - ZONE, lo) that */
void __win_set_fs(void *fs);
U8 __w_line_sum(const W *cl); /* of a command line */
extern U8 __w_line_exact;      /* the one that a program of ours made for this process, or 0 */
void __w_take_slot(void);

/* ---- the rest ---- */
long __w_clock(long id, struct timespec *ts);
long __w_ms(const struct timespec *t);
long __w_sleep(const struct timespec *t); /* 0 or -EINTR */
long __w_net(long n, long a, long b, long c, long d, long e, long f);
long __w_poll(void *fds, long n, long ms); /* ms < 0: for ever */
long __w_select(long n, unsigned long *r, unsigned long *w, unsigned long *e, long ms);
long __w_sock_rw(struct ofd *o, int wr, char *buf, long n, int msgflags, void *addr, int *alen);
void __w_sock_close(long s);
void __w_net_fork(void);
long __w_virtual(const char *path); /* a file Windows has not: its descriptor, or -ENOENT */
#endif
