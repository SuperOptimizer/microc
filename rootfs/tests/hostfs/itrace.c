/* itrace OUT PROG ARGS: run PROG under ptrace, every thread, and write to OUT one line per syscall it returns from; for each
   ioctl its fd's path, request, _IOC size and argument bytes before the call (NVIDIA RM control 0x2a and alloc 0x2b: the
   nested parameters too); at each thread's end (a SIGKILL included: PTRACE_O_TRACEEXIT) its registers, 128 bytes at %fs,
   64 at the stack pointer and the mappings these are in. A strace for the hostfs image, which has none; written for
   rootfs/tests/hostfs/gpukill.md. microc's C library has no sys/ptrace.h: the numbers are spelt out. */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
long syscall(long, ...);
#define ptrace(req, pid, a, d) syscall(101, (long)(req), (long)(pid), (long)(a), (long)(d))
enum { PTRACE_TRACEME = 0, PTRACE_PEEKDATA = 2, PTRACE_GETREGS = 12, PTRACE_SYSCALL = 24, PTRACE_SETOPTIONS = 0x4200 };
enum { PTRACE_O_TRACESYSGOOD = 1, PTRACE_O_TRACECLONE = 8, PTRACE_O_EXITKILL = 0x100000 };
#ifndef __WALL
#define __WALL 0x40000000
#endif
struct user_regs_struct { unsigned long long r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi, orig_rax, rip, cs, eflags, rsp, ss, fs_base, gs_base, ds, es, fs, gs; };
static FILE *o;
static int peek(pid_t p, unsigned long long a, unsigned char *b, int n)
{
    int i;
    for (i = 0; i < n; i += 8) {
        long w = 0;
        if (syscall(101, (long)PTRACE_PEEKDATA, (long)p, (long)(a + i), (long)&w) < 0) return i;
        memcpy(b + i, &w, n - i < 8 ? n - i : 8);
    }
    return n;
}
static void hex(const char *tag, pid_t p, unsigned long long a, int n)
{
    static unsigned char b[1 << 16];
    int i, k;
    if (n > (int)sizeof b) n = sizeof b;
    k = peek(p, a, b, n);
    fprintf(o, " %s[%d]=", tag, n);
    for (i = 0; i < k; i++) fprintf(o, "%02x", b[i]);
    if (k < n) fprintf(o, "<unreadable>");
}
static void fdpath(pid_t p, long fd, char *s, int n)
{
    char l[64];
    snprintf(l, sizeof l, "/proc/%d/fd/%ld", p, fd);
    ssize_t k = readlink(l, s, n - 1);
    s[k > 0 ? k : 0] = 0;
}
int main(int argc, char **argv)
{
    o = fopen(argv[1], "w");
    pid_t c = fork();
    if (c == 0) { ptrace(PTRACE_TRACEME, 0, 0, 0); raise(SIGSTOP); execvp(argv[2], argv + 2); _exit(127); }
    int st, inside[65536] = {0};
    waitpid(c, &st, 0);
    ptrace(PTRACE_SETOPTIONS, c, 0, (void *)(long)(PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACECLONE | PTRACE_O_EXITKILL | 0x40 /* TRACEEXIT */));
    ptrace(PTRACE_SYSCALL, c, 0, 0);
    for (;;) {
        pid_t p = waitpid(-1, &st, __WALL);
        if (p < 0) break;
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
            if (WIFSIGNALED(st)) fprintf(o, "END [%d] signal %d\n", p, WTERMSIG(st));
            else fprintf(o, "END [%d] exit %d\n", p, WEXITSTATUS(st));
            if (p == c) break;
            continue;
        }
        int sig = 0, s = WSTOPSIG(st);
        if (s == (SIGTRAP | 0x80)) {
            struct user_regs_struct r;
            ptrace(PTRACE_GETREGS, p, 0, &r);
            int ent = !inside[p & 65535];
            inside[p & 65535] = ent;
            if (ent && r.orig_rax == 16) {   /* ioctl entry: argument bytes before the call */
                char path[128];
                unsigned req = (unsigned)r.rsi, sz = (req >> 16) & 0x3fff, nr = req & 0xff;
                fdpath(p, (long)r.rdi, path, sizeof path);
                fprintf(o, "IOCTL [%d] %s req=%#x size=%u sp%%16=%llu", p, path, req, sz, r.rsp % 16);
                if (sz && sz < 4096) hex("arg", p, r.rdx, sz);
                if (((req >> 8) & 0xff) == 'F' && sz >= 32 && (nr == 0x2a || nr == 0x2b)) {
                    unsigned char b[64];
                    peek(p, r.rdx, b, sz < 64 ? sz : 64);
                    unsigned long long pp; unsigned ps;
                    if (nr == 0x2a) { memcpy(&pp, b + 16, 8); memcpy(&ps, b + 24, 4); }
                    else { memcpy(&pp, b + 16, 8); memcpy(&ps, b + 32, 4); }
                    if (pp && ps && ps < 65536) hex("params", p, pp, ps);
                }
                fprintf(o, "\n");
            } else if (!ent) {
                fprintf(o, "SYS [%d] %lld (%#llx, %#llx, %#llx) = %lld\n", p, (long long)r.orig_rax, r.rdi, r.rsi, r.rdx, (long long)r.rax);
            }
        } else if (s == SIGTRAP && (st >> 16) == 6) { /* PTRACE_EVENT_EXIT: where this thread was */
            struct user_regs_struct r;
            char ml[256], line[256];
            FILE *m;
            ptrace(PTRACE_GETREGS, p, 0, &r);
            fprintf(o, "EXIT [%d] rip=%#llx rsp=%#llx fs=%#llx orig_rax=%lld rax=%lld", p, r.rip, r.rsp, r.fs_base, (long long)r.orig_rax, (long long)r.rax);
            hex("fs", p, r.fs_base, 0x80);
            hex("stack", p, r.rsp, 0x40);
            fprintf(o, "\n");
            snprintf(ml, sizeof ml, "/proc/%d/maps", p);
            if ((m = fopen(ml, "r")) != 0) {
                while (fgets(line, sizeof line, m)) {
                    unsigned long long lo = strtoull(line, 0, 16), hi = strtoull(strchr(line, '-') + 1, 0, 16);
                    if ((r.rip >= lo && r.rip < hi) || (r.rsp >= lo && r.rsp < hi) || (r.fs_base >= lo && r.fs_base < hi + 0x100))
                        fprintf(o, "  MAP %s", line);
                }
                fclose(m);
            }
        } else if (s != SIGTRAP && s != SIGSTOP) {
            fprintf(o, "SIGNAL [%d] %d\n", p, s);
            sig = s;
        }
        ptrace(PTRACE_SYSCALL, p, 0, (void *)(long)sig);
    }
    fclose(o);
    return 0;
}
