/* nv.c: the driver's functions that mcudahw uses (hw.h, HW_DRIVER), done on NVIDIA's kernel driver directly (cuda/nvrm:
   its RM and UVM ioctls) instead of on libcuda: MCUDA_DRIVER=nvrm. The kernels are our own SASS (MCUDA_SASS=own).

   What it is: the NULL stream and blocking streams are the device's compute channel (lane 0), in order (a stream's work
   waits for all that came before on it); a non-blocking stream's kernels go to a lane of its own (nvrm_set_lane: a
   compute channel in a subcontext of its own, its QMDs releasing its semaphore), so they run beside the other streams'
   as libcuda's do - lanes round robin among the streams, NVRM_LANES=0 none. Copies and memsets are kernels of our own
   on lane 0, so a graph holds them too - except the asynchronous copies of a non-blocking stream between memory the GPU sees (pinned host memory,
   VRAM): those go to the copy engine's channel (ce_on; MCUDA_NVRM_CE=0: copy kernels), so they overlap the kernels as libcuda's do. The
   two channels are ordered on the GPU, by semaphore acquires, only where a stream or an event says so: a stream's
   copy waits for its kernels before it, its kernels for its copies before them. Waits for the GPU (synchronisations,
   synchronous copies) are done without the lock, so the other threads go on launching meanwhile. Host memory the GPU does not see
   (malloc's) goes through a staging buffer. No peer access, no driver compiler (no PTX JIT: no cuLink). */
#include "hw.h"
#include "../../nvrm/nvrm.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef unsigned long long u64;
typedef unsigned char u8;

int hw_sass_cubin(const char *const *text, int ntext, unsigned char **out, size_t *olen, char *why);

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static char why[512];
static pthread_cond_t stcv = PTHREAD_COND_INITIALIZER; /* (a staging buffer let go: stage_drop) */
#define LOCK() pthread_mutex_lock(&lk)
#define UNLOCK() pthread_mutex_unlock(&lk)
/* (e evaluated with the lock still held, then released: "return (UNLOCK(), (e))" ran e - ce_copy, nvrm_busy, st_done -
   without the lock, beside other threads' launches: a lane's launch chained to one another thread had just submitted,
   never run; copy engine pushbuffers written by two threads at once - hangs, wrong values, PBDMA / MMU / GR faults
   with 16 threads' streams copying on the copy engines, 2026-12-18) */
#define RET(e) do { __typeof__(e) ret_ = (e); UNLOCK(); return ret_; } while (0)

enum { OK = 0, EINVAL_ = 1, ENOMEM_ = 2, ENODEV_ = 100, EBADDEV_ = 101, EIMAGE_ = 200, EHANDLE_ = 400, ENOTFOUND_ = 500,
       ENOTREADY_ = 600, ELAUNCH_ = 719, ENOTSUP_ = 801, ECAPTURE_ = 900, EUNKNOWN_ = 999 };

#define STAGE (16u << 20) /* half of a device's staging buffer (a ring of 2 STAGE) */
/* a pageable copy's pieces: MCUDA_NVRM_PIECE bytes (default 4 MiB, a power of 2 from 64 KiB to STAGE). The CPU's memcpy
   of one beside the engine's copy of another; 16 MiB pieces, two at a time, got 4.2 GB/s for 20 MB copies on a
   Threadripper 1920X host where libcuda gets 7.0 */
static u64 piece(void)
{
    static u64 p;
    if (!p) {
        const char *e = getenv("MCUDA_NVRM_PIECE");
        u64 w = e ? (u64)atoll(e) : 4u << 20;
        for (p = 65536; p < STAGE && p * 2 <= w; p *= 2)
            ;
    }
    return p;
}

/* channels (nvrm_chan_*): 0 compute (lane 0), 1 host to device, 2 device to host, 3.. the other compute lanes */
#define NCH (2 + NVRM_NLANES)
#define IS_CC(y) ((y) == 0 || (y) >= 3)
struct stream {
    unsigned flags;
    int prio;
    int dev;    /* the device it was made on */
    int last;   /* the channel of its last work (nvrm_chan_*) */
    int cdirty; /* kernels since v[last] was taken (last a compute channel) */
    int cc;     /* its kernels' compute channel: 0, or a lane of its own (non-blocking streams: they run beside the
                   other streams' kernels); -1 none to be had */
    u64 v[NCH]; /* the value of its last work on each channel (v[last]: cdirty, not yet taken) */
    u64 w[NCH]; /* what the events it waits for ask of its next work (StreamWaitEvent) */
    int gj;     /* in capture gjc: the copy engines (nvrm_graph_copy's) whose nodes its next kernels wait for */
    unsigned gjc;
};
struct dev {
    struct nvrm_dev *d;
    int open, live; /* (opened: the GPU known; live: ready for work, dev_live) */
    struct nvrm_kernel *cp16, *cp1, *set16, *set1; /* copies and memsets */
    u8 *stage;
    u64 stageva;
    /* the staging buffer as a ring: its pieces in use, oldest first (sq[sqh..]: where, how long, the value of the
       channel ch that says the GPU is done with it - 0 nothing to wait for), and where the next one goes (rhead) */
    struct { u64 off, len, val; int ch; } sq[256];
    int sqh, sqn;
    u64 rhead;
    int stbusy; /* the staging buffer is a copy's (which may have released the lock: stage_own) */
    u64 *ts; /* timestamps of events: 16-byte slots */
    u64 tsva;
    int tsfree[4096], ntsfree, tsnext;
    struct graph *cap; /* the graph being captured */
    unsigned capid;    /* (captures begun) */
    struct stream nullst; /* the NULL stream's (and a stream of another device's) state */
    int ace;        /* async copy channels: 0 none, 1 one (both directions), 2; -1 not yet asked */
    u64 acq[NCH][NCH]; /* acq[x][y]: channel y's value that channel x already waits for (an acquire in it) */
    u64 dlast[NCH];    /* the copy channels' last values from here */
    int lanerr;        /* the next lane for a non-blocking stream (round robin) */
    void *capg;        /* (the same, while paused) */
    void *capstream;
};
static struct dev devs[HW_MAXDEV];
static int ndev = -1;

struct event {
    int dev, slot; /* the device it was recorded on; its timestamp slot (-1: none) */
    unsigned flags;
    u64 val[NCH]; /* done at: each channel's value (nvrm_chan_*) */
    int gj;       /* recorded in capture gjc: its stream's gj */
    unsigned gjc;
};
struct graph {
    int dev, refs;
    struct nvrm_graph *g;
};
struct mod {
    int dev;
    struct nvrm_module *m;
};
struct func {
    int dev;
    struct nvrm_kernel *k;
    char name[120];
};

static int cur(void) { return hw_cur(); }

/* ---- the copy kernels: PTX, compiled by our own code generator ---- */
static const char copy_ptx[] =
    ".visible .entry __nvrm_cp16(.param .u64 d, .param .u64 s, .param .u64 n)\n{\n"
    ".reg .u64 %rd<12>;\n.reg .u32 %r<12>;\n.reg .pred %p<2>;\n"
    "ld.param.u64 %rd1, [d];\nld.param.u64 %rd2, [s];\nld.param.u64 %rd3, [n];\n"
    "mov.u32 %r1, %ctaid.x;\nmov.u32 %r2, %ntid.x;\nmov.u32 %r3, %tid.x;\nmov.u32 %r4, %nctaid.x;\n"
    "mul.wide.u32 %rd4, %r1, %r2;\ncvt.u64.u32 %rd5, %r3;\nadd.u64 %rd4, %rd4, %rd5;\nmul.wide.u32 %rd6, %r4, %r2;\n"
    "L1:\nsetp.ge.u64 %p1, %rd4, %rd3;\n@%p1 bra L2;\n"
    "shl.b64 %rd7, %rd4, 4;\nadd.u64 %rd8, %rd2, %rd7;\nadd.u64 %rd9, %rd1, %rd7;\n"
    "ld.global.v4.u32 {%r5, %r6, %r7, %r8}, [%rd8];\nst.global.v4.u32 [%rd9], {%r5, %r6, %r7, %r8};\n"
    "add.u64 %rd4, %rd4, %rd6;\nbra L1;\nL2:\nret;\n}\n"
    ".visible .entry __nvrm_cp1(.param .u64 d, .param .u64 s, .param .u64 n)\n{\n"
    ".reg .u64 %rd<12>;\n.reg .u32 %r<12>;\n.reg .u16 %h<2>;\n.reg .pred %p<2>;\n"
    "ld.param.u64 %rd1, [d];\nld.param.u64 %rd2, [s];\nld.param.u64 %rd3, [n];\n"
    "mov.u32 %r1, %ctaid.x;\nmov.u32 %r2, %ntid.x;\nmov.u32 %r3, %tid.x;\nmov.u32 %r4, %nctaid.x;\n"
    "mul.wide.u32 %rd4, %r1, %r2;\ncvt.u64.u32 %rd5, %r3;\nadd.u64 %rd4, %rd4, %rd5;\nmul.wide.u32 %rd6, %r4, %r2;\n"
    "L1:\nsetp.ge.u64 %p1, %rd4, %rd3;\n@%p1 bra L2;\n"
    "add.u64 %rd8, %rd2, %rd4;\nadd.u64 %rd9, %rd1, %rd4;\n"
    "ld.global.u8 %h1, [%rd8];\nst.global.u8 [%rd9], %h1;\n"
    "add.u64 %rd4, %rd4, %rd6;\nbra L1;\nL2:\nret;\n}\n"
    ".visible .entry __nvrm_set16(.param .u64 d, .param .u32 v, .param .u64 n)\n{\n"
    ".reg .u64 %rd<12>;\n.reg .u32 %r<12>;\n.reg .pred %p<2>;\n"
    "ld.param.u64 %rd1, [d];\nld.param.u32 %r5, [v];\nld.param.u64 %rd3, [n];\n"
    "mov.u32 %r1, %ctaid.x;\nmov.u32 %r2, %ntid.x;\nmov.u32 %r3, %tid.x;\nmov.u32 %r4, %nctaid.x;\n"
    "mul.wide.u32 %rd4, %r1, %r2;\ncvt.u64.u32 %rd5, %r3;\nadd.u64 %rd4, %rd4, %rd5;\nmul.wide.u32 %rd6, %r4, %r2;\n"
    "L1:\nsetp.ge.u64 %p1, %rd4, %rd3;\n@%p1 bra L2;\n"
    "shl.b64 %rd7, %rd4, 4;\nadd.u64 %rd9, %rd1, %rd7;\n"
    "st.global.v4.u32 [%rd9], {%r5, %r5, %r5, %r5};\n"
    "add.u64 %rd4, %rd4, %rd6;\nbra L1;\nL2:\nret;\n}\n"
    ".visible .entry __nvrm_set1(.param .u64 d, .param .u32 v, .param .u64 n)\n{\n"
    ".reg .u64 %rd<12>;\n.reg .u32 %r<12>;\n.reg .u16 %h<2>;\n.reg .pred %p<2>;\n"
    "ld.param.u64 %rd1, [d];\nld.param.u32 %r5, [v];\nld.param.u64 %rd3, [n];\ncvt.u16.u32 %h1, %r5;\n"
    "mov.u32 %r1, %ctaid.x;\nmov.u32 %r2, %ntid.x;\nmov.u32 %r3, %tid.x;\nmov.u32 %r4, %nctaid.x;\n"
    "mul.wide.u32 %rd4, %r1, %r2;\ncvt.u64.u32 %rd5, %r3;\nadd.u64 %rd4, %rd4, %rd5;\nmul.wide.u32 %rd6, %r4, %r2;\n"
    "L1:\nsetp.ge.u64 %p1, %rd4, %rd3;\n@%p1 bra L2;\n"
    "add.u64 %rd9, %rd1, %rd4;\nst.global.u8 [%rd9], %h1;\n"
    "add.u64 %rd4, %rd4, %rd6;\nbra L1;\nL2:\nret;\n}\n";

static u8 *pfbuf; /* device printf's buffer */

/* CUDA_VISIBLE_DEVICES (numbers): the driver's GPUs, by our ordinal */
static int vis[HW_MAXDEV];

/* (a fork's child: a page the kernel zeroes in the child (MADV_WIPEONFORK) holds 1 - not getpid() at every call, a system
   call each, two of them in every launch and synchronisation (about 1 us apiece on a VM); getpid where the kernel has no
   WIPEONFORK, before 4.14) */
static int forked_child(void)
{
    static volatile int *mark;
    static int pid, nowipe;
    if (!mark && !nowipe) {
        void *p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED || madvise(p, 4096, 18 /* MADV_WIPEONFORK */)) {
            if (p != MAP_FAILED)
                munmap(p, 4096);
            nowipe = 1;
        } else
            mark = (volatile int *)p, *mark = 1;
    }
    if (mark) {
        if (*mark)
            return 0;
        *mark = 1;
        return 1;
    }
    if (pid && pid != (int)getpid())
        return pid = (int)getpid(), 1;
    pid = (int)getpid();
    return 0;
}
static int count(void)
{
    if (forked_child()) { /* (forked: the parent's devices are not ours) */
        memset(devs, 0, sizeof devs);
        if (pfbuf)
            munmap(pfbuf, NVRM_PRINTF_SIZE), pfbuf = 0;
        nvrm_forget();
    }
    if (ndev < 0) {
        const char *e = getenv("CUDA_VISIBLE_DEVICES");
        int all = nvrm_count(), i;
        ndev = 0;
        if (e) {
            char *x;
            while (*e && ndev < HW_MAXDEV) {
                long v = strtol(e, &x, 10);
                if (x == e || v < 0 || v >= all)
                    break; /* (as the driver: the list ends at the first that is not a GPU) */
                vis[ndev++] = (int)v;
                e = *x == ',' ? x + 1 : x;
                if (*x != ',')
                    break;
            }
        } else
            for (i = 0; i < all && i < HW_MAXDEV; i++)
                vis[ndev++] = i;
    }
    return ndev;
}

/* ---- device printf (mod.c's __mcuda_nvprintf): records in pinned host memory at NVRM_PRINTF_VA ---- */

/* a string of the device's: where the CPU cannot read it (VRAM it does not map: mcuda's globals), a copy */
static int copy(struct dev *v, struct stream *st, u64 dst, u64 src, u64 n, int fl);
static const char *pf_str(u64 p, int w) /* (w: which buffer: the format's, an argument's) */
{
    static char b[2][4096];
    struct nvrm_dev *o;
    u64 base, size, n;
    int kind, i;
    if (nvrm_range(p, &base, &size, &kind, &o) || kind != NVRM_VRAM)
        return (const char *)(size_t)p;
    for (i = 0; i < HW_MAXDEV && !(devs[i].open > 0 && devs[i].d == o); i++)
        ;
    if (i == HW_MAXDEV)
        return "(?)";
    n = base + size - p < sizeof b[0] - 1 ? base + size - p : sizeof b[0] - 1;
    if (copy(&devs[i], 0, (u64)(size_t)b[w], p, n, 1))
        return "(?)";
    b[w][n] = 0;
    return b[w];
}

static void do_vprintf(const char *fmt, const u8 *buf, int slots) /* (cuda/ptxops.c's) */
{
    u64 off = 0;
    char spec[40], out[400];
    if (!fmt)
        return;
    while (*fmt) {
        int n = 0, wide = 0;
        if (*fmt != '%') {
            fputc(*fmt++, stdout);
            continue;
        }
        spec[n++] = *fmt++;
        while (*fmt && strchr("-+ #0123456789.", *fmt) && n < 30)
            spec[n++] = *fmt++;
        while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z' || *fmt == 'j' || *fmt == 't') {
            if (*fmt != 'h')
                wide = 1;
            fmt++;
        }
        if (!*fmt)
            break;
        switch (*fmt) {
        case '%':
            fputc('%', stdout);
            break;
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'c':
            if (wide) {
                u64 v;
                off = (off + 7) & ~7UL;
                memcpy(&v, buf + off, 8);
                off += 8;
                spec[n++] = 'l';
                spec[n++] = *fmt;
                spec[n] = 0;
                sprintf(out, spec, v);
            } else {
                unsigned v;
                off = (off + (slots ? 7 : 3)) & (slots ? ~7UL : ~3UL);
                memcpy(&v, buf + off, 4);
                off += slots ? 8 : 4;
                spec[n++] = *fmt;
                spec[n] = 0;
                if (*fmt == 'd' || *fmt == 'i')
                    sprintf(out, spec, (int)v);
                else
                    sprintf(out, spec, v);
            }
            fputs(out, stdout);
            break;
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
            double v;
            off = (off + 7) & ~7UL;
            memcpy(&v, buf + off, 8);
            off += 8;
            spec[n++] = *fmt;
            spec[n] = 0;
            sprintf(out, spec, v);
            fputs(out, stdout);
            break;
        }
        case 's':
        case 'p': {
            u64 v;
            off = (off + 7) & ~7UL;
            memcpy(&v, buf + off, 8);
            off += 8;
            if (*fmt == 's')
                fputs(v ? pf_str(v, 1) : "(null)", stdout);
            else {
                sprintf(out, "0x%llx", v);
                fputs(out, stdout);
            }
            break;
        }
        default:
            fputc(*fmt, stdout);
            break;
        }
        fmt++;
    }
}

/* the records the device wrote, printed (the device is idle: after a synchronisation), and the buffer emptied */
static void pf_drain(void)
{
    volatile u64 *h = (volatile u64 *)pfbuf;
    u64 head, off = 0, cap;
    if (!pfbuf || !(head = h[0]))
        return;
    cap = h[1];
    if (head > cap)
        head = cap;
    while (off + 16 <= head) {
        unsigned len;
        u64 fmt;
        memcpy(&len, pfbuf + 64 + off, 4);
        if (!len)
            break;
        memcpy(&fmt, pfbuf + 64 + off + 8, 8);
        if (getenv("MCUDA_NVRM_PFDEBUG"))
            fprintf(stderr, "pf: head %llu off %llu len %u fmt 0x%llx\n", head, off, len, fmt);
        do_vprintf(pf_str(fmt, 0), pfbuf + 64 + off + 16, 0);
        off += len;
    }
    fflush(stdout);
    memset(pfbuf + 64, 0, (size_t)head);
    h[0] = 0;
}

static void pf_exit(void)
{
    int i;
    for (i = 0; i < HW_MAXDEV; i++)
        if (devs[i].open > 0)
            nvrm_sync(devs[i].d);
    pf_drain();
}

/* device i, opened (with its copy kernels, staging buffer, timestamps): 0 or an error */
static int dev_open(int i)
{
    struct dev *v;
    if (i < 0 || i >= count())
        return EBADDEV_;
    v = &devs[i];
    if (v->open)
        return v->open > 0 ? OK : EUNKNOWN_;
    v->open = -1;
    if (nvrm_open(vis[i], &v->d, why)) {
        fprintf(stderr, "mcuda: nvrm: GPU %d: %s\n", i, why);
        return EUNKNOWN_;
    }
    nvrm_set_eager(v->d, getenv("NVRM_EAGER") ? atoi(getenv("NVRM_EAGER")) : 1); /* (NVRM_EAGER=0: submitted only when asked) */
    v->open = 1; /* (the code generator asks for the device's attributes) */
    return OK;
}

/* (hw.h) */
void (*hw_see_kernel)(unsigned long long code, const char *name, const char *const *text, int ntext,
                      unsigned long long (*global)(void *module, const char *name), void *module);
static unsigned long long seen_global(void *m, const char *name)
{
    nvrm_u64 va, size;
    return nvrm_module_global((struct nvrm_module *)m, name, &va, &size) ? 0 : va;
}
static void tell_kernel(struct nvrm_module *m, struct nvrm_kernel *k, const char *name, const char *const *text, int ntext)
{
    if (hw_see_kernel)
        hw_see_kernel(nvrm_kernel_info(k)->code, name, text, ntext, seen_global, m);
}
void nv_seen(CUhandle m, CUhandle f, const char *name, const char *const *text, int ntext)
{
    tell_kernel(((struct mod *)m)->m, ((struct func *)f)->k, name, text, ntext);
}

/* the device made ready for work (D(): every call that allocates, copies, loads or launches): nvrm starts its channels
   and local memory, the copy kernels are loaded, the staging and timestamp buffers made. Not at open: a process that only
   asks about the GPU (nwc's precompile workers, 27 at once in a cold run) takes none of its memory */
static int dev_live(int i)
{
    struct dev *v = &devs[i];
    unsigned char *cubin = 0;
    size_t len = 0;
    struct nvrm_module *m;
    const char *tx[1];
    while (v->live == 2) { /* (another thread making it ready: its result) */
        UNLOCK();
        usleep(1000);
        LOCK();
    }
    if (v->live)
        return v->live > 0 ? OK : EUNKNOWN_;
    v->live = 2;
    {
        static char text[sizeof copy_ptx + 64];
        int maj, min;
        nvrm_cc(v->d, &maj, &min);
        snprintf(text, sizeof text, ".version 8.7\n.target sm_%d%d\n.address_size 64\n%s", maj, min, copy_ptx);
        tx[0] = text;
    }
    UNLOCK();
    if (hw_sass_cubin(tx, 1, &cubin, &len, why) < 0) {
        LOCK();
        fprintf(stderr, "mcuda: nvrm: the copy kernels: %s\n", why);
        v->live = -1;
        return EUNKNOWN_;
    }
    LOCK();
    if (!(m = nvrm_module_load(v->d, cubin, len, why)) || !(v->cp16 = nvrm_module_kernel(m, "__nvrm_cp16", why)) ||
        !(v->cp1 = nvrm_module_kernel(m, "__nvrm_cp1", why)) || !(v->set16 = nvrm_module_kernel(m, "__nvrm_set16", why)) ||
        !(v->set1 = nvrm_module_kernel(m, "__nvrm_set1", why))) {
        fprintf(stderr, "mcuda: nvrm: the copy kernels: %s\n", why);
        v->live = -1;
        return EUNKNOWN_;
    }
    free(cubin);
    tell_kernel(m, v->cp16, "__nvrm_cp16", tx, 1), tell_kernel(m, v->cp1, "__nvrm_cp1", tx, 1);
    tell_kernel(m, v->set16, "__nvrm_set16", tx, 1), tell_kernel(m, v->set1, "__nvrm_set1", tx, 1);
    if (!pfbuf) {
        if ((pfbuf = nvrm_alloc_host_at(v->d, NVRM_PRINTF_VA, NVRM_PRINTF_SIZE))) {
            ((u64 *)pfbuf)[1] = NVRM_PRINTF_SIZE - 64;
            atexit(pf_exit);
        } else
            fprintf(stderr, "mcuda: nvrm: no printf buffer: %s\n", why);
    } else
        nvrm_host_register(v->d, pfbuf, NVRM_PRINTF_SIZE);
    if (!(v->stage = nvrm_alloc(v->d, 2 * STAGE, NVRM_HOST, &v->stageva)) ||
        !(v->ts = nvrm_alloc(v->d, 4096 * 16, NVRM_HOST, &v->tsva))) {
        fprintf(stderr, "mcuda: nvrm: GPU %d: %s\n", i, why);
        v->live = -1;
        return ENOMEM_;
    }
    v->ace = -1; /* (the async copy channels: at the first copy that could use them) */
    v->live = 1;
    return OK;
}

/* what a failed wait means: the GPU stopped the channel (a fault: 719, launch failed) or not done in time */
static int werr(struct dev *v)
{
    if (nvrm_fault(v->d)) {
        static int said;
        if (!said++)
            fprintf(stderr, "mcuda: nvrm: %s\n", why);
        return 719;
    }
    fprintf(stderr, "mcuda: nvrm: %s\n", why);
    return EUNKNOWN_;
}

static struct dev *D(void)
{
    int i = cur();
    count(); /* (after a fork: starts again) */
    if (dev_open(i) || dev_live(i))
        return 0;
    return &devs[i];
}

/* ---- streams on the two channels ---- */
static struct stream *SS(struct dev *v, CUhandle s)
{
    struct stream *st = s;
    if ((size_t)s < 64 || st->dev != (int)(v - devs)) /* (NULL, CU_STREAM_LEGACY / PER_THREAD, another device's) */
        return &v->nullst;
    return st;
}

/* the copy engines' channels for copies between pinned host memory and VRAM (MCUDA_NVRM_CE=0: the copy kernels on the
   compute channel). (Off for a while on 12-18: 16 threads' streams copying on them faulted or hung - RET ran ce_copy
   after the lock was released, and the QMD ring wrapped over other lanes' launches; both fixed) */
static int gce_on(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("MCUDA_NVRM_GCE") ? atoi(getenv("MCUDA_NVRM_GCE")) : 1;
    return on;
}
static int ce_on(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("MCUDA_NVRM_CE") ? atoi(getenv("MCUDA_NVRM_CE")) : 1;
    return on;
}

/* the smallest copy between the host and VRAM the copy engines take (MCUDA_NVRM_CEMIN, default 64 KiB): below it a copy
   kernel on the compute channel. 0 (every size) was faster for synchronous copies of 192 B to 32 KiB on an RTX 5060 Ti (vast job 1260),
   us - pinned h2d 8.2 / 8.0 / 9.7 with kernels, 6.7 / 6.7 / 7.9 on the engine (libcuda 6.0 / 6.4 / 8.7); d2h 7.6 / 6.7 /
   8.8, 5.4 / 5.4 / 6.8 (libcuda 6.0 / 6.0 / 8.0); pageable h2d 8.4 / 8.5 / 15.1, 7.3 / 7.6 / 13.0 - but with it nwc's
   dp_gpu test, plans that offload small buffers on 2 x 2 replicas, got wrong parameters and NaN (gate of mcc 8e43c69,
   12-19): an order between the engines' small copies and the compute channel's kernels is missing. Back to 64 KiB until
   that is found */
static u64 ce_min(void)
{
    static long long m = -1;
    if (m < 0)
        m = getenv("MCUDA_NVRM_CEMIN") ? atoll(getenv("MCUDA_NVRM_CEMIN")) : 65536;
    return (u64)m;
}

/* p in VRAM (the device's own memory, mapped to the host or not) */
static int is_vram(u64 p)
{
    int kind;
    u64 base, size;
    struct nvrm_dev *o;
    return !nvrm_range(p, &base, &size, &kind, &o) && (kind == NVRM_VRAM || kind == NVRM_VRAM_MAPPED);
}

/* the async copy channel for a copy dst <- src (0: none, the copy kernels' path) */
static int ce_chan(struct dev *v, u64 dst)
{
    int kind;
    u64 base, size;
    struct nvrm_dev *o;
    if (v->ace < 0)
        v->ace = nvrm_async_copy(v->d);
    if (!v->ace)
        return 0;
    if (v->ace == 1)
        return 1;
    return nvrm_range(dst, &base, &size, &kind, &o) || kind != NVRM_VRAM ? 2 : 1; /* (to the host: the other engine) */
}

/* what channel x must see of stream st's work on channel y: a value of y's (0: nothing) */
static u64 st_need(struct dev *v, struct stream *st, int y)
{
    u64 need = st->w[y];
    if (st->last == y) {
        if (IS_CC(y) && st->cdirty)
            st->v[y] = nvrm_chan_record(v->d, y, 0), st->cdirty = 0;
        if (st->v[y] > need)
            need = st->v[y];
    }
    return need;
}

/* before work of stream st on channel x: the other channels' work it must see (its own before it, an event's) - an
   acquire on x, or nothing when that is done or x already waits for it */
static void pre_on(struct dev *v, struct stream *st, int x)
{
    int y;
    for (y = 0; y < NCH; y++) {
        u64 need;
        if (y == x || !(need = st_need(v, st, y)) || need <= v->acq[x][y] || nvrm_chan_done(v->d, y) >= need)
            continue;
        static int gacq = -1; /* MCUDA_NVRM_ACQ=0 (measuring): the host waits instead of the GPU */
        if (gacq < 0)
            gacq = getenv("MCUDA_NVRM_ACQ") ? atoi(getenv("MCUDA_NVRM_ACQ")) : 1;
        if ((IS_CC(x) && v->cap) || !gacq) /* (captured: done now, before the graph can be replayed) */
            nvrm_chan_wait(v->d, y, need, 600000);
        else if (!nvrm_chan_acquire(v->d, x, y, need))
            v->acq[x][y] = need;
    }
    memset(st->w, 0, sizeof st->w);
}

/* before kernels of stream st on compute channel x (0, or the stream's lane: nvrm_set_lane done) */
static void pre_ch(struct dev *v, struct stream *st, int x)
{
    if (v->cap && st->gjc == v->capid && st->gj) /* (the graph's copy-engine nodes of this stream before) */
        nvrm_graph_join(v->d, st->gj), st->gj = 0;
    pre_on(v, st, x);
    st->last = x;
    st->cdirty = 1;
}
static void pre_cc(struct dev *v, struct stream *st)
{
    pre_ch(v, st, 0);
}

/* the compute channel of stream st's kernels, its lane set (nvrm_set_lane): a non-blocking stream's its own lane, made at
   its first kernel (lanes round robin among the streams); the NULL stream's, a blocking stream's, a capture's: 0 */
static int st_lane(struct dev *v, struct stream *st)
{
    if (v->cap || st == &v->nullst || !(st->flags & 1 /* NON_BLOCKING */) || st->cc < 0)
        return 0;
    if (!st->cc) {
        int k = 1 + v->lanerr++ % (NVRM_NLANES - 1);
        if (nvrm_set_lane(v->d, k))
            return st->cc = -1, 0;
        st->cc = k + 2;
    }
    return nvrm_set_lane(v->d, st->cc - 2) ? 0 : st->cc;
}

/* an asynchronous copy of stream st on async copy channel x, after what it must see */
static int ce_copy(struct dev *v, struct stream *st, int x, u64 dst, u64 src, u64 n)
{
    u64 val;
    pre_on(v, st, x);
    if (!(val = nvrm_chan_copy(v->d, x, dst, src, n))) {
        fprintf(stderr, "mcuda: nvrm: copy engine: %s\n", why);
        return EUNKNOWN_;
    }
    st->v[x] = v->dlast[x] = val;
    st->last = x;
    return OK;
}

/* the values stream st's work so far is done at, per channel (the NULL stream's: all the device's) */
static void st_target(struct dev *v, struct stream *st, u64 t[NCH])
{
    int y;
    if (st == &v->nullst) {
        memset(t, 0, NCH * sizeof *t);
        t[0] = nvrm_record(v->d, 0), t[1] = v->dlast[1], t[2] = v->dlast[2];
        return;
    }
    for (y = 0; y < NCH; y++)
        t[y] = st_need(v, st, y);
}

static int st_done(struct dev *v, const u64 t[NCH])
{
    int y;
    for (y = 0; y < NCH; y++)
        if (t[y] && nvrm_chan_done(v->d, y) < t[y])
            return 0;
    return 1;
}

/* called with the lock held, returns with it released: the compute channel at cv and the copy channel at dv, waited for
   without the lock (the other threads launch and copy meanwhile) */
static int wait_rel(struct dev *v, const u64 t[NCH])
{
    struct nvrm_dev *d = v->d;
    int r = 0, y;
    u64 tt[NCH]; /* (the caller's array may be the stream's) */
    memcpy(tt, t, sizeof tt);
    UNLOCK();
    for (y = 0; y < NCH && !r; y++)
        if (tt[y])
            r = nvrm_chan_wait(d, y, tt[y], 600000);
    if (!r)
        return OK;
    LOCK();
    r = werr(v);
    UNLOCK();
    return r;
}

/* ---- copies on the GPU ---- */
static int launch(struct dev *v, struct nvrm_kernel *k, u64 n, const void *p, unsigned psize)
{
    unsigned g[3] = {1, 1, 1}, b[3] = {256, 1, 1};
    u64 blocks = (n + 255) / 256, most = 16 * 64;
    g[0] = (unsigned)(blocks < most ? blocks : most);
    if (!g[0])
        return 0;
    return nvrm_launch(v->d, k, g, b, p, psize) ? ELAUNCH_ : OK;
}

/* n bytes, both sides seen by the GPU; in pieces of at most 256 MiB, each a launch of its own: a copy kernel's blocks
   stride over their piece, and over GBs of the host's memory one ran for seconds - a block that long cannot be switched
   out, and the channel was stopped (error 0x6d, context switch timeout: nwc's plans with GBs offloaded, 2026-12-14) */
static int gcopy1(struct dev *v, u64 dst, u64 src, u64 n);
static int gcopy(struct dev *v, u64 dst, u64 src, u64 n)
{
    const u64 piece = 256ull << 20;
    int r = OK;
    u64 off;
    for (off = 0; off < n && !r; off += piece)
        r = gcopy1(v, dst + off, src + off, n - off < piece ? n - off : piece);
    return r;
}
static int gcopy1(struct dev *v, u64 dst, u64 src, u64 n)
{
    struct { u64 d, s, n; } p;
    u64 big = (dst | src) & 15 ? 0 : n & ~15ull;
    int r = OK;
    if (big) {
        p.d = dst, p.s = src, p.n = big / 16;
        r = launch(v, v->cp16, p.n, &p, sizeof p);
    }
    if (!r && n > big) {
        p.d = dst + big, p.s = src + big, p.n = n - big;
        r = launch(v, v->cp1, p.n, &p, sizeof p);
    }
    return r;
}

static int gset(struct dev *v, u64 dst, unsigned char c, u64 n)
{
    struct { u64 d; unsigned v, pad; u64 n; } p;
    u64 big = dst & 15 ? 0 : n & ~15ull;
    int r = OK;
    p.v = c * 0x01010101u, p.pad = 0;
    if (big) {
        p.d = dst, p.n = big / 16;
        r = launch(v, v->set16, p.n, &p, sizeof p);
    }
    if (!r && n > big) {
        p.d = dst + big, p.n = n - big;
        r = launch(v, v->set1, p.n, &p, sizeof p);
    }
    return r;
}

static int seen(struct dev *v, u64 p, u64 n)
{
    struct nvrm_dev *o;
    u64 base, size;
    int kind;
    if (nvrm_mapped(v->d, p, n ? n : 1))
        return 1;
    /* host memory of another device's (cudaHostAlloc, registered): this one sees it too, from now on */
    if (!nvrm_range(p, &base, &size, &kind, &o) && kind != NVRM_VRAM && kind != NVRM_VRAM_MAPPED && p + n <= base + size &&
        !nvrm_host_register(v->d, (void *)(size_t)base, size))
        return 1;
    return 0;
}

/* the staging buffer, the caller's alone until stage_drop: another thread's copy may have it with the lock released
   (stage_own waits for it, the lock released meanwhile) */
static void stage_own(struct dev *v)
{
    while (v->stbusy)
        pthread_cond_wait(&stcv, &lk);
    v->stbusy = 1;
}
static void stage_drop(struct dev *v)
{
    v->stbusy = 0;
    pthread_cond_broadcast(&stcv);
}

/* the oldest piece of the staging ring waited for (rel: without the lock) and let go */
static void stage_pop(struct dev *v, int rel)
{
    int q = v->sqh;
    u64 t = v->sq[q].val;
    int c = v->sq[q].ch;
    if (t && nvrm_chan_done(v->d, c) < t) {
        if (rel) {
            UNLOCK();
            nvrm_chan_wait(v->d, c, t, 600000);
            LOCK();
        } else
            nvrm_chan_wait(v->d, c, t, 600000);
    }
    v->sqh = (v->sqh + 1) % 256, v->sqn--;
}

/* len bytes of the staging ring (len <= STAGE), its piece *slot: the pieces before it there waited for. A ring, not two
   halves: recon's two 0.5-0.8 MB uploads a frame waited for the copies of the frame before (which wait for its kernels),
   host and GPU in step - 3000 such pairs beside 0.3 ms kernels 1168 ms against libcuda's 894 */
static u8 *stage_get(struct dev *v, u64 len, u64 *va, int rel, int *slot)
{
    u64 l4 = (len + 4095) & ~4095ull, at;
    int q;
    if (v->rhead + l4 > 2 * STAGE)
        v->rhead = 0;
    at = v->rhead;
    for (;;) {
        int k, hit = v->sqn == 256;
        for (k = 0; k < v->sqn && !hit; k++) {
            int e = (v->sqh + k) % 256;
            hit = v->sq[e].off < at + l4 && at < v->sq[e].off + v->sq[e].len;
        }
        if (!hit)
            break;
        stage_pop(v, rel);
    }
    q = (v->sqh + v->sqn) % 256;
    v->sq[q].off = at, v->sq[q].len = l4, v->sq[q].val = 0, v->sq[q].ch = 0;
    v->sqn++;
    v->rhead = at + l4;
    *slot = q;
    *va = v->stageva + at;
    return v->stage + at;
}

/* a staging piece's copy, piece q: on async copy channel x after the compute channel's work up to cv (the copy
   engine: a copy kernel writing the host's memory got 2.3-2.5 GB/s for malloc'd memory where libcuda gets 10.5), or a
   copy kernel (x 0); the piece says when it is done */
static int stage_xfer(struct dev *v, int q, int x, u64 cv, u64 dst, u64 src, u64 len)
{
    int r = OK;
    u64 val;
    if (x) {
        if (cv && cv > v->acq[x][0] && !nvrm_chan_acquire(v->d, x, 0, cv))
            v->acq[x][0] = cv;
        if (!(val = nvrm_chan_copy(v->d, x, dst, src, len))) {
            fprintf(stderr, "mcuda: nvrm: copy engine: %s\n", why);
            return EUNKNOWN_;
        }
        v->dlast[x] = val, v->sq[q].val = val, v->sq[q].ch = x;
        return OK;
    }
    r = gcopy(v, dst, src, len);
    v->sq[q].val = r ? 0 : nvrm_record(v->d, 0), v->sq[q].ch = 0;
    return r;
}

/* MCUDA_NVRM_CTIME=1: where a pageable copy's time goes, by direction (0 to the device, 1 from it) and phase (0 before:
   records, the ring's waits; 1 the engine's submissions; 2 the host's waits for them; 3 the host's memcpy), said at exit */
static int ct_on = -1;
static double ct_s[2][4];
static long ct_n[2];
static double ct_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
static void ct_say(void)
{
    int k;
    for (k = 0; k < 2; k++)
        if (ct_n[k])
            fprintf(stderr, "mcuda: nvrm: pageable %s: %ld copies, us each: before %.1f submit %.1f wait %.1f memcpy %.1f\n", k ? "d2h" : "h2d",
                    ct_n[k], ct_s[k][0] * 1e6 / ct_n[k], ct_s[k][1] * 1e6 / ct_n[k], ct_s[k][2] * 1e6 / ct_n[k], ct_s[k][3] * 1e6 / ct_n[k]);
}
static void ct_tick(int k)
{
    if (++ct_n[k] % 200 == 0) {
        ct_say();
        memset(ct_s, 0, sizeof ct_s), ct_n[0] = ct_n[1] = 0;
    }
}
static int ct(void)
{
    if (ct_on < 0) {
        ct_on = getenv("MCUDA_NVRM_CTIME") && atoi(getenv("MCUDA_NVRM_CTIME"));
        if (ct_on) {
            atexit(ct_say);
        }
    }
    return ct_on;
}

/* the host's memory a copy reads or writes: (rel) without the lock, the staging buffer the copy's (stage_own) */
static void host_copy(int rel, void *d, const void *s, u64 n)
{
    if (rel)
        UNLOCK();
    memcpy(d, s, n);
    if (rel)
        LOCK();
}

/* a copy dst <- src. st: a non-blocking stream's (asynchronous): through the copy engines after that stream's work
   only, its next work after the copy; 0: the caller ordered it on the compute channel (pre_cc), the compute channel's
   work before it and after it ordered with it. fl: 1 synchronous (the device's work waited for), 2 the lock may be
   released while the host copies to or from the staging buffer and waits for a piece of it (other threads launch and copy
   meanwhile; recon's uploads on a non-blocking stream waited for every kernel on the compute channel, its kernels for
   the uploads, and the lock was held through the 16 MiB memcpy: gpu.upload 6.1 s vs libcuda's 5.3) */
static int copy(struct dev *v, struct stream *st, u64 dst, u64 src, u64 n, int fl)
{
    int r = OK, ds = seen(v, dst, n), ss = seen(v, src, n), sync = fl & 1;
    u64 off, sva;
    u8 *sp;
    if (!n)
        return OK;
    if (ds && ss) {
        if (st)
            pre_cc(v, st);
        r = gcopy(v, dst, src, n);
    } else if (v->cap)
        return ECAPTURE_; /* (host memory the GPU does not see: no part of a graph) */
    else if (ds) { /* from malloc's memory */
        int x = ce_on() && n >= ce_min() && is_vram(dst) ? ce_chan(v, dst) : 0, rel = x && (fl & 2);
        u64 cv = 0;
        if (st && x)
            pre_on(v, st, x); /* (the stream's work before: done first) */
        else {
            if (st)
                pre_cc(v, st);
            cv = x ? nvrm_record(v->d, 0) : 0; /* (the kernels before, which may read dst: done first) */
            if (cv && nvrm_chan_done(v->d, 0) >= cv)
                cv = 0; /* (done already: the engine need not wait for them) */
        }
        stage_own(v);
        double t0 = ct() ? ct_now() : 0, t1;
        /* (pieces of an eighth of the copy, a power of 2 from 64 KiB to piece(): the engine's copy of the last one is all
           that is not beside the CPU's memcpy - a 16 MB upload in 4 MiB pieces 2.45 ms against libcuda's 1.97) */
        u64 pc = 65536;
        while (pc * 2 <= n / 8 && pc * 2 <= piece())
            pc *= 2;
        for (off = 0; off < n && !r; off += pc) {
            u64 len = n - off < pc ? n - off : pc;
            int q;
            sp = stage_get(v, len, &sva, rel, &q);
            if (t0)
                t1 = ct_now(), ct_s[0][0] += t1 - t0, t0 = t1;
            host_copy(rel, sp, (const void *)(size_t)(src + off), len);
            if (t0)
                t1 = ct_now(), ct_s[0][3] += t1 - t0, t0 = t1;
            r = stage_xfer(v, q, x, cv, dst + off, sva, len);
            if (t0)
                t1 = ct_now(), ct_s[0][1] += t1 - t0, t0 = t1;
        }
        stage_drop(v);
        if (!r && x && st)
            st->v[x] = v->dlast[x], st->last = x;
        else if (!r && x && sync) { /* (synchronous: the host waits for the engine - the kernels after are launched after
                                       it; was the compute channel acquiring the engine's value, recorded and waited for) */
            u64 t[NCH] = {0};
            t[x] = v->dlast[x];
            if (rel)
                UNLOCK();
            if (nvrm_chan_wait(v->d, x, t[x], 600000))
                r = -1;
            if (t0)
                t1 = ct_now(), ct_s[0][2] += t1 - t0, t0 = t1;
            if (rel)
                LOCK();
            if (r)
                r = werr(v);
        }
        /* (the kernels after see what was copied: the compute channel waits for the engine) */
        else if (!r && x && nvrm_chan_acquire(v->d, 0, x, v->dlast[x]))
            r = nvrm_chan_wait(v->d, x, v->dlast[x], 600000) ? werr(v) : OK;
        if (t0)
            ct_tick(0);
    } else if (ss) { /* to malloc's memory: the engine copies the next pieces (as many as the ring holds) while the CPU
                        takes the oldest out (was one at a time, each waited for: 2.5 GB/s against libcuda's 7.1 on a 5060 Ti) */
        int x = ce_on() && n >= ce_min() && is_vram(src) ? ce_chan(v, v->stageva) : 0, rel = x && (fl & 2);
        /* (pieces of a quarter of the copy, a power of 2 from 64 KiB to piece(): the engine fills the next while the CPU
           takes one out. Reading what the engine wrote is slow on some hosts - 760 KB in 186 us where a hot memcpy took
           21, a Ryzen 5700X - and a 760 KB copy in one piece waited for all of the engine's work first) */
        u64 pc = 65536;
        while (pc * 2 <= n / 4 && pc * 2 <= piece())
            pc *= 2;
        int np = 2 * STAGE / pc < 255 ? (int)(2 * STAGE / pc) : 255;
        u64 cv = 0, so = 0, dn = 0;
        double t0 = ct() ? ct_now() : 0, t1;
        if (st && x)
            pre_on(v, st, x);
        else {
            if (st)
                pre_cc(v, st);
            cv = x ? nvrm_record(v->d, 0) : 0; /* (the kernels before, which may write src: done first) */
            if (cv && nvrm_chan_done(v->d, 0) >= cv)
                cv = 0;
        }
        stage_own(v);
        /* (the pieces from the ring's start, each piece() long but the last: at k piece() mod the ring, np of them in
           flight never overlap - one that wrapped onto a piece not yet taken out would overwrite it) */
        while (v->sqn)
            stage_pop(v, rel);
        v->rhead = 0;
        if (t0)
            t1 = ct_now(), ct_s[1][0] += t1 - t0, t0 = t1;
        while (!r && dn < n) {
            int q;
            u64 len;
            while (!r && so < n && v->sqn < np) {
                len = n - so < pc ? n - so : pc;
                sp = stage_get(v, len, &sva, rel, &q);
                r = stage_xfer(v, q, x, cv, sva, src + so, len);
                so += len;
            }
            if (r)
                break;
            if (t0)
                t1 = ct_now(), ct_s[1][1] += t1 - t0, t0 = t1;
            q = v->sqh, len = n - dn < pc ? n - dn : pc;
            if (rel)
                UNLOCK();
            if (v->sq[q].val && nvrm_chan_wait(v->d, v->sq[q].ch, v->sq[q].val, 600000))
                r = -1;
            else {
                if (t0)
                    t1 = ct_now(), ct_s[1][2] += t1 - t0, t0 = t1;
                memcpy((void *)(size_t)(dst + dn), v->stage + v->sq[q].off, len);
                if (t0)
                    t1 = ct_now(), ct_s[1][3] += t1 - t0, t0 = t1;
            }
            if (rel)
                LOCK();
            if (r) {
                r = werr(v);
                break;
            }
            v->sq[q].val = 0;
            stage_pop(v, 0);
            dn += len;
        }
        stage_drop(v);
        if (t0)
            ct_tick(1);
        if (!r && x && st)
            st->v[x] = v->dlast[x], st->last = x;
        return r;
    } else { /* host to host */
        if (nvrm_sync(v->d))
            return werr(v);
        memmove((void *)(size_t)dst, (const void *)(size_t)src, n);
        return OK;
    }
    if (!r && sync && !(fl & 2) && !v->cap && nvrm_sync(v->d)) /* (fl 2: the caller waits) */
        r = werr(v);
    return r;
}

/* ---- the functions ---- */
static CUresult nv_Init(unsigned f)
{
    (void)f;
    return count() ? OK : ENODEV_;
}
static CUresult nv_DriverGetVersion(int *v)
{
    *v = 13010;
    return OK;
}
static CUresult nv_DeviceGetCount(int *n)
{
    *n = count();
    return OK;
}
static CUresult nv_DeviceGet(CUdevice *d, int i)
{
    if (i < 0 || i >= count())
        return EBADDEV_;
    *d = i;
    return OK;
}
static CUresult nv_DeviceGetName(char *s, int n, CUdevice d)
{
    int r;
    LOCK();
    if ((r = dev_open(d)))
        RET(r);
    snprintf(s, (size_t)n, "%s", nvrm_name(devs[d].d));
    RET(OK);
}
static CUresult nv_DeviceGetUuid(void *u, CUdevice d)
{
    int r;
    LOCK();
    if ((r = dev_open(d)))
        RET(r);
    nvrm_uuid(devs[d].d, u);
    RET(OK);
}
static CUresult nv_DeviceTotalMem(size_t *t, CUdevice d)
{
    u64 tot = 0, fr = 0;
    int r;
    LOCK();
    if ((r = dev_open(d)))
        RET(r);
    nvrm_mem_info(devs[d].d, &tot, &fr);
    *t = (size_t)tot;
    RET(OK);
}

/* cuDeviceGetAttribute of an RTX 5060 Ti (sm_120, driver 595), 1..148; the device's own where it has them */
static const int attr120[149] = {
    0, 1024, 1024, 1024, 64, 2147483647, 65535, 65535, 49152, 65536, 32, 2147483647, 65536, 2692000, 512, 1, 36, 0, 0, 1,
    0, 131072, 131072, 65536, 16384, 16384, 16384, 32768, 32768, 2048, 512, 1, 0, 3, 0, 0, 14001000, 128, 33554432, 1536, 2,
    1, 32768, 2048, 1, 32768, 32768, 8192, 8192, 32768, 0, 32, 32768, 32768, 2046, 32768, 131072, 65536, 16384, 16384, 16384,
    32768, 2048, 32768, 32768, 2048, 32768, 32768, 2046, 268435456, 131072, 65000, 2097120, 32768, 32768, 12, 0, 32768, 1, 1,
    1, 102400, 65536, 1, 0, 0, 0, 64, 1, 1, 1, 1, 0, 0, 0, 1, 1, 101376, 0, 1, 0, 0, 1, 1, 0, 0, 24, 1, 20971520, 134217728,
    0, 1024, 1, 0, 1, 1, 0, 1, 100, 9, 1, 1, 1, 1, 0, 1, 4, 1, 1, 1, 0, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 1, 1, 0, 0, 1};

static CUresult nv_DeviceGetAttribute(int *v, int a, CUdevice d)
{
    int r, sms, bus, dv, dom, bw, l2, maj, min;
    if (a < 1 || a > 148)
        return EINVAL_;
    LOCK();
    if ((r = dev_open(d)))
        RET(r);
    nvrm_props(devs[d].d, &sms, &bus, &dv, &dom, &bw, &l2);
    nvrm_cc(devs[d].d, &maj, &min);
    *v = attr120[a];
    switch (a) {
    case 16: *v = sms; break;
    case 33: *v = bus; break;
    case 34: *v = dv; break;
    case 50: *v = dom; break;
    case 37: *v = bw; break;
    case 38: *v = l2; break;
    case 75: *v = maj; break;
    case 76: *v = min; break;
    case 89: *v = 0; break; /* (no driver compiler cache, no peer...) */
    default: break;
    }
    RET(OK);
}

static CUresult nv_PrimaryCtxRetain(CUhandle *c, CUdevice d)
{
    int r;
    LOCK();
    r = dev_open(d);
    *c = r ? 0 : (CUhandle)&devs[d];
    RET(r);
}
static CUresult nv_PrimaryCtxSetFlags(CUdevice d, unsigned f)
{
    (void)d, (void)f;
    return OK;
}
static CUresult nv_PrimaryCtxGetState(CUdevice d, unsigned *f, int *active)
{
    *f = 0;
    *active = d >= 0 && d < HW_MAXDEV && devs[d].open > 0;
    return OK;
}
static CUresult nv_CtxSetCurrent(CUhandle c)
{
    (void)c; /* (the device is the thread's: hw_cur) */
    return OK;
}
static CUresult nv_CtxEnablePeerAccess(CUhandle c, unsigned f)
{
    (void)c, (void)f;
    return 217; /* CUDA_ERROR_PEER_ACCESS_UNSUPPORTED */
}
static CUresult nv_CtxDisablePeerAccess(CUhandle c)
{
    (void)c;
    return 705; /* CUDA_ERROR_PEER_ACCESS_NOT_ENABLED */
}
static CUresult nv_DeviceCanAccessPeer(int *can, CUdevice a, CUdevice b)
{
    (void)a, (void)b;
    *can = 0;
    return OK;
}
static CUresult nv_DeviceGetP2PAttribute(int *v, int a, CUdevice x, CUdevice y)
{
    (void)a, (void)x, (void)y;
    *v = 0;
    return OK;
}
static CUresult nv_CtxSynchronize(void)
{
    struct dev *v;
    int r = OK;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    if (v->cap)
        RET(OK);
    {
        u64 t[NCH] = {nvrm_record(v->d, 0), v->dlast[1], v->dlast[2]};
        for (int y = 3; y < NCH; y++) /* (the lanes' work: nothing where a lane was not made) */
            t[y] = nvrm_chan_record(v->d, y, 0);
        if ((r = wait_rel(v, t)))
            return r;
    }
    LOCK();
    pf_drain();
    RET(OK);
}
static CUresult nv_CtxGetStreamPriorityRange(int *least, int *greatest)
{
    if (least)
        *least = 0;
    if (greatest)
        *greatest = -5;
    return OK;
}

static CUresult nv_ModuleLoadData(CUhandle *mh, const void *img)
{
    struct dev *v;
    struct mod *m;
    const unsigned char *b = img;
    u64 len;
    if (b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F')
        return EIMAGE_; /* (PTX: the driver's compiler, which this has not) */
    /* the length: the end of the section headers, or of the last section */
    {
        u64 shoff, end, o, sz;
        unsigned short shentsize, shnum, i;
        unsigned type;
        memcpy(&shoff, b + 0x28, 8);
        memcpy(&shentsize, b + 0x3a, 2);
        memcpy(&shnum, b + 0x3c, 2);
        end = shoff + (u64)shentsize * shnum;
        {
            u64 phoff;
            unsigned short phentsize, phnum;
            memcpy(&phoff, b + 0x20, 8);
            memcpy(&phentsize, b + 0x36, 2);
            memcpy(&phnum, b + 0x38, 2);
            if (phoff + (u64)phentsize * phnum > end)
                end = phoff + (u64)phentsize * phnum;
        }
        for (i = 0; i < shnum; i++) {
            memcpy(&type, b + shoff + (u64)i * shentsize + 4, 4);
            memcpy(&o, b + shoff + (u64)i * shentsize + 0x18, 8);
            memcpy(&sz, b + shoff + (u64)i * shentsize + 0x20, 8);
            if (type != 8 && o + sz > end)
                end = o + sz;
        }
        len = end;
    }
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    m = calloc(1, sizeof *m);
    m->dev = cur();
    if (!(m->m = nvrm_module_load(v->d, img, (size_t)len, why))) {
        free(m);
        /* (a fault before - another kernel's - is that error, 719, not a bad image: mega's distill, a kernel's illegal
           address, was reported as two images "invalid", error 200, job 1076) */
        if (nvrm_fault(v->d))
            RET(werr(v));
        fprintf(stderr, "mcuda: nvrm: module: %s\n", why);
        RET(strstr(why, "out of memory") ? ENOMEM_ : EIMAGE_); /* (ENOMEM: mod.c keeps the cached code) */
    }
    *mh = m;
    RET(OK);
}
static CUresult nv_ModuleUnload(CUhandle m)
{
    (void)m; /* (kept: its memory stays) */
    return OK;
}
static CUresult nv_ModuleLoadDataEx(CUhandle *m, const void *img, unsigned n, int *o, void **v)
{
    (void)n, (void)o, (void)v;
    return nv_ModuleLoadData(m, img);
}
static CUresult nv_ModuleGetFunction(CUhandle *fh, CUhandle mh, const char *name)
{
    struct mod *m = mh;
    struct func *f;
    struct nvrm_kernel *k;
    LOCK();
    if (!(k = nvrm_module_kernel(m->m, name, why))) {
        fprintf(stderr, "mcuda: nvrm: %s\n", why);
        RET(strstr(why, "out of device memory") ? ENOMEM_ : ENOTFOUND_); /* (its local memory refused: out of memory, not "no such kernel") */
    }
    f = calloc(1, sizeof *f);
    f->dev = m->dev;
    f->k = k;
    snprintf(f->name, sizeof f->name, "%s", name);
    *fh = f;
    RET(OK);
}
static CUresult nv_ModuleGetGlobal(CUdeviceptr *p, size_t *n, CUhandle mh, const char *name)
{
    struct mod *m = mh;
    u64 va, size;
    int r;
    LOCK();
    r = nvrm_module_global(m->m, name, &va, &size);
    UNLOCK();
    if (r)
        return ENOTFOUND_;
    if (p)
        *p = va;
    if (n)
        *n = (size_t)size;
    return OK;
}
static CUresult nv_LinkCreate(unsigned n, int *o, void **v, CUhandle *l)
{
    (void)n, (void)o, (void)v, (void)l;
    return ENOTSUP_;
}
static CUresult nv_LinkAddData(CUhandle l, int t, void *d, size_t n, const char *nm, unsigned no, int *o, void **v)
{
    (void)l, (void)t, (void)d, (void)n, (void)nm, (void)no, (void)o, (void)v;
    return ENOTSUP_;
}
static CUresult nv_LinkComplete(CUhandle l, void **c, size_t *n)
{
    (void)l, (void)c, (void)n;
    return ENOTSUP_;
}
static CUresult nv_LinkDestroy(CUhandle l)
{
    (void)l;
    return OK;
}

static CUresult nv_LaunchKernel(CUhandle fh, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by, unsigned bz,
                                unsigned shared, CUhandle s, void **args, void **extra)
{
    struct func *f = fh;
    const struct nvrm_kinfo *ki;
    struct dev *v;
    unsigned char buf[4096];
    unsigned g[3], b[3];
    int i, r;
    if (extra)
        return ENOTSUP_;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    if (f->dev != cur())
        RET(EHANDLE_);
    ki = nvrm_kernel_info(f->k);
    if (ki->psize > sizeof buf || shared > ki->max_dynamic || bx * by * bz > ki->max_threads || !bx || !by || !bz ||
        !gx || !gy || !gz)
        RET(ki->psize > sizeof buf ? ENOTSUP_ : 1 /* INVALID_VALUE */);
    memset(buf, 0, ki->psize);
    for (i = 0; i < ki->nparams; i++)
        memcpy(buf + ki->poff[i], args[i], ki->psz[i]);
    g[0] = gx, g[1] = gy, g[2] = gz, b[0] = bx, b[1] = by, b[2] = bz;
    {
        struct stream *st = SS(v, s);
        pre_ch(v, st, st_lane(v, st));
    }
    r = nvrm_launch_dyn(v->d, f->k, g, b, shared, buf, ki->psize);
    nvrm_set_lane(v->d, 0); /* (everything else: lane 0's) */
    if (r)
        fprintf(stderr, "mcuda: nvrm: launch: %s\n", why);
    {
        static int each = -1; /* MCUDA_NVRM_SYNC=1: each launch waited for (which one fails) */
        if (each < 0)
            each = getenv("MCUDA_NVRM_SYNC") ? atoi(getenv("MCUDA_NVRM_SYNC")) : 0;
        if (each && !r && !v->cap && nvrm_sync(v->d)) {
            fprintf(stderr, "mcuda: nvrm: %s <<<(%u %u %u), (%u %u %u), %u>>>: %s\n", f->name, gx, gy, gz, bx, by, bz, shared, why);
            r = 1;
        }
    }
    RET(r ? ELAUNCH_ : OK);
}

static CUresult nv_FuncSetAttribute(CUhandle fh, int a, int val)
{
    struct func *f = fh;
    if (a == 8) { /* MAX_DYNAMIC_SHARED_SIZE_BYTES */
        if (val < 0 || (unsigned)val + nvrm_kernel_info(f->k)->static_shared > 101376)
            return EINVAL_;
        nvrm_kernel_set_max_dynamic(f->k, (unsigned)val);
    }
    return OK;
}
static CUresult nv_FuncGetAttribute(int *out, int a, CUhandle fh)
{
    struct func *f = fh;
    const struct nvrm_kinfo *ki = nvrm_kernel_info(f->k);
    switch (a) {
    case 0: *out = (int)ki->max_threads; break;
    case 1: *out = (int)ki->static_shared; break;
    case 2: *out = 0; break;
    case 3: *out = (int)ki->local; break;
    case 4: *out = (int)ki->regs; break;
    case 5: case 6: *out = 120; break;
    case 8: *out = (int)ki->max_dynamic; break;
    default: *out = 0; break;
    }
    return OK;
}
/* blocks of a kernel an SM holds at once: by threads (1536), registers (64 Ki), shared memory (100 KiB less 1 KiB a
   block), and 24 blocks */
static CUresult nv_Occupancy(int *n, CUhandle fh, int block, size_t dyn, unsigned flags)
{
    struct func *f = fh;
    const struct nvrm_kinfo *ki = nvrm_kernel_info(f->k);
    int warps = (block + 31) / 32, by_t, by_r, by_s, rw;
    (void)flags;
    if (block <= 0)
        return EINVAL_;
    by_t = 48 / warps;
    rw = (int)((ki->regs * 32 + 255) & ~255u); /* registers a warp, in 256s */
    by_r = 65536 / (rw * warps);
    by_s = (int)(102400 / (ki->static_shared + dyn + 1024));
    *n = by_t < by_r ? by_t : by_r;
    *n = *n < by_s ? *n : by_s;
    *n = *n < 24 ? *n : 24;
    return OK;
}

/* Freed VRAM kept for the next allocation of about its size: an allocation and a free are RM calls, 150-250 us
   together (libcuda's 2 us: it suballocates). Up to 256 blocks of at most 256 MiB, a sixteenth of the GPU's memory (1
   GiB at most) in all; given back when an allocation does not fit, and counted free by cuMemGetInfo.
   MCUDA_NVRM_POOL=0: none. (Kept after nvrm_sync as before: the GPU is done with it) */
static struct pblk { struct nvrm_dev *d; u64 va, size; } pool[256];
static int npool;
static u64 pooled;
static void pool_flush(struct nvrm_dev *d)
{
    int i, j = 0;
    for (i = 0; i < npool; i++)
        if (!d || pool[i].d == d)
            nvrm_free(pool[i].d, pool[i].va), pooled -= pool[i].size;
        else
            pool[j++] = pool[i];
    npool = j;
}
static int pool_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MCUDA_NVRM_POOL");
        on = !(e && e[0] == '0');
    }
    return on;
}
static CUresult nv_MemAlloc(CUdeviceptr *p, size_t n)
{
    struct dev *v;
    u64 va = 0, want = n ? n : 1, most = want < (1u << 20) ? (1u << 20) : want + want / 4;
    int i, best = -1;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    for (i = 0; i < npool; i++) /* (the smallest that holds it, no more than a quarter over) */
        if (pool[i].d == v->d && pool[i].size >= want && pool[i].size <= most && (best < 0 || pool[i].size < pool[best].size))
            best = i;
    if (best >= 0) {
        *p = pool[best].va;
        pooled -= pool[best].size;
        pool[best] = pool[--npool];
        RET(OK);
    }
    nvrm_alloc(v->d, want, NVRM_VRAM, &va);
    if (!va && npool) { /* (what the pool holds given back first) */
        pool_flush(v->d);
        nvrm_alloc(v->d, want, NVRM_VRAM, &va);
    }
    *p = va;
    RET(va ? OK : ENOMEM_);
}
static CUresult nv_MemFree(CUdeviceptr p)
{
    struct nvrm_dev *d;
    u64 base = 0, size = 0, t = 0, f = 0;
    int r, kind = 0;
    if (!p)
        return OK;
    LOCK();
    if (nvrm_range(p, &base, &size, &kind, &d))
        RET(EINVAL_);
    nvrm_sync(d); /* (the GPU may still use it) */
    if (pool_on() && base == p && kind == NVRM_VRAM && size <= (256ull << 20) && npool < 256) {
        static u64 cap;
        if (!cap) {
            nvrm_mem_info(d, &t, &f);
            cap = t / 16 < (1ull << 30) ? t / 16 : (1ull << 30);
        }
        if (pooled + size <= cap) {
            pool[npool].d = d, pool[npool].va = p, pool[npool].size = size;
            npool++, pooled += size;
            RET(OK);
        }
    }
    r = nvrm_free(d, p);
    RET(r ? EINVAL_ : OK);
}
static CUresult nv_MemHostAlloc(void **p, size_t n, unsigned flags)
{
    struct dev *v;
    u64 va = 0;
    (void)flags;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    *p = nvrm_alloc(v->d, n ? n : 1, NVRM_HOST, &va);
    RET(*p ? OK : ENOMEM_);
}
static CUresult nv_MemFreeHost(void *p)
{
    struct nvrm_dev *d;
    int i;
    LOCK();
    if (nvrm_range((u64)(size_t)p, 0, 0, 0, &d))
        RET(EINVAL_);
    for (i = 0; i < HW_MAXDEV; i++)
        if (devs[i].open > 0) {
            nvrm_sync(devs[i].d);
            if (devs[i].d != d && nvrm_mapped(devs[i].d, (u64)(size_t)p, 1))
                nvrm_host_unregister(devs[i].d, p);
        }
    nvrm_free(d, (u64)(size_t)p);
    RET(OK);
}
static CUresult nv_MemAllocManaged(CUdeviceptr *p, size_t n, unsigned flags)
{
    void *h = 0;
    int r = nv_MemHostAlloc(&h, n, flags);
    *p = (CUdeviceptr)(size_t)h;
    return r;
}
static CUresult nv_MemGetInfo(size_t *fr, size_t *tot)
{
    struct dev *v;
    u64 t = 0, f = 0;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    nvrm_mem_info(v->d, &t, &f);
    for (int i = 0; i < npool; i++) /* (the pool's: free for an allocation) */
        if (pool[i].d == v->d)
            f += pool[i].size;
    *fr = (size_t)f, *tot = (size_t)t;
    RET(OK);
}
static CUresult nv_MemGetAddressRange(CUdeviceptr *base, size_t *size, CUdeviceptr p)
{
    u64 b, s;
    int r;
    LOCK();
    r = nvrm_range(p, &b, &s, 0, 0);
    UNLOCK();
    if (r)
        return EINVAL_;
    if (base)
        *base = b;
    if (size)
        *size = (size_t)s;
    return OK;
}
static CUresult nv_StreamIsCapturing(CUhandle s, int *st)
{
    struct dev *v;
    LOCK();
    v = D();
    *st = v && v->cap && (v->capstream == s || !s) ? 1 /* ACTIVE */ : 0;
    RET(OK);
}
static CUresult nv_MemHostRegister(void *p, size_t n, unsigned flags)
{
    struct dev *v;
    int r;
    (void)flags;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    r = nvrm_host_register(v->d, p, n);
    RET(r ? 712 /* HOST_MEMORY_ALREADY_REGISTERED, or worse */ : OK);
}
static CUresult nv_MemHostUnregister(void *p)
{
    int i, any = 0;
    LOCK();
    for (i = 0; i < HW_MAXDEV; i++)
        if (devs[i].open > 0 && nvrm_mapped(devs[i].d, (u64)(size_t)p, 1)) {
            nvrm_sync(devs[i].d);
            any |= !nvrm_host_unregister(devs[i].d, p);
        }
    RET(any ? OK : 713 /* NOT_REGISTERED */);
}
static CUresult nv_MemHostGetDevicePointer(CUdeviceptr *d, void *p, unsigned f)
{
    (void)f;
    *d = (CUdeviceptr)(size_t)p;
    return OK;
}
static CUresult nv_MemHostGetFlags(unsigned *f, void *p)
{
    (void)p;
    *f = 0;
    return OK;
}
static CUresult nv_PointerGetAttribute(void *out, int a, CUdeviceptr p)
{
    struct nvrm_dev *d;
    u64 b, s;
    int kind, i, r;
    LOCK();
    r = nvrm_range(p, &b, &s, &kind, &d);
    UNLOCK();
    if (r)
        return EINVAL_;
    switch (a) {
    case 2: *(unsigned *)out = kind == NVRM_VRAM || kind == NVRM_VRAM_MAPPED ? 2 : 1; break;
    case 3: *(CUdeviceptr *)out = p; break;
    case 4: *(void **)out = kind == NVRM_VRAM ? 0 : (void *)(size_t)p; break;
    case 8: *(int *)out = 0; break;
    case 9:
        *(int *)out = 0;
        for (i = 0; i < HW_MAXDEV; i++)
            if (devs[i].open > 0 && devs[i].d == d)
                *(int *)out = i;
        break;
    default: return EINVAL_;
    }
    return OK;
}

static CUresult do_copy(u64 dst, u64 src, size_t n, int sync, CUhandle s)
{
    struct dev *v;
    struct stream *st;
    int r;
    struct nvrm_graph *g;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    st = SS(v, s);
    /* Between the host's memory the GPU sees (pinned) and VRAM, of 64 KiB or more: the copy engines (MCUDA_NVRM_CE=0: the
       copy kernels). A copy kernel writing the host's memory got 2.6-3.6 GB/s where libcuda's copy engine got 14.3 (a
       PCIe 5 host); VRAM to VRAM stays a kernel (194 GB/s against the engine's 72). Asynchronous on a non-blocking
       stream: after that stream's work; synchronous: after all of the device's work, waited for without the lock. */
    if (!v->cap && ce_on() && n >= ce_min() && is_vram(dst) != is_vram(src) && seen(v, dst, n) && seen(v, src, n)) {
        int x = ce_chan(v, dst), blk = !sync && !(st != &v->nullst && (st->flags & 1 /* NON_BLOCKING */));
        if (x && !sync && !blk)
            RET(ce_copy(v, st, x, dst, src, n));
        if (x) {
            /* (synchronous, or asynchronous on the NULL stream or a blocking one - the compute channel's, and the copy
               engine's work before it, as the NULL stream's: after all of channel 0's work and the engines' copies, and
               channel 0's work after it waits for it. Was a copy kernel: nwc's offloads on its blocking stream, d2h at
               2.3-2.9 GB/s against the engine's 7.1 - mega2 NWC_PLAN=offload 3.29 s a step vs libcuda's 3.09) */
            struct stream t0;
            u64 t[NCH] = {0};
            if (blk)
                pre_cc(v, st); /* (what the stream waits for: channel 0 waits, so the record below covers it) */
            memset(&t0, 0, sizeof t0);
            t0.dev = (int)(v - devs), t0.w[0] = nvrm_record(v->d, 0), t0.w[1] = v->dlast[1], t0.w[2] = v->dlast[2];
            if ((r = ce_copy(v, &t0, x, dst, src, n)))
                RET(r);
            if (blk) {
                if (t0.v[x] > v->acq[0][x]) {
                    if (!nvrm_chan_acquire(v->d, 0, x, t0.v[x]))
                        v->acq[0][x] = t0.v[x];
                    else if (nvrm_chan_wait(v->d, x, t0.v[x], 600000))
                        r = werr(v);
                }
                RET(r);
            }
            t[x] = t0.v[x];
            return wait_rel(v, t);
        }
    }
    /* An asynchronous copy so captured: a copy-engine node of the graph (after its launches so far, before its next;
       MCUDA_NVRM_GCE=0: a copy kernel). A captured copy kernel to the host ran at 2.3-2.9 GB/s against the engine's 7.1,
       so nwc did not capture plans with host transfers */
    if (v->cap && !sync && gce_on() && ce_on() && n >= 65536 && is_vram(dst) != is_vram(src) && seen(v, dst, n) &&
        seen(v, src, n)) {
        int x = ce_chan(v, dst), e;
        if (x) {
            pre_on(v, st, 0);
            if ((e = nvrm_graph_copy(v->d, x, dst, src, n, st->gjc == v->capid ? st->gj : 0)) < 0)
                RET(EUNKNOWN_);
            st->gj = 1 << e, st->gjc = v->capid; /* (the stream's kernels after it wait for it; the others' do not) */
            RET(OK);
        }
    }
    /* a synchronous copy while a graph is captured (a module's set-up): not the graph's, done now */
    g = sync && v->cap ? nvrm_graph_pause(v->d) : 0;
    if (g) {
        v->cap = 0;
        r = copy(v, 0, dst, src, n, sync);
        nvrm_graph_resume(v->d, g), v->cap = (struct graph *)v->capg;
        RET(r);
    }
    {
        /* (an asynchronous copy on a non-blocking stream: after that stream's work only) */
        int nb = !sync && !v->cap && st != &v->nullst && (st->flags & 1 /* NON_BLOCKING */);
        if (!nb)
            pre_cc(v, st);
        r = copy(v, nb ? st : 0, dst, src, n, 2 | (sync && !v->cap));
    }
    if (r || !sync || v->cap)
        RET(r);
    {
        u64 t[NCH] = {nvrm_record(v->d, 0)};
        return wait_rel(v, t);
    }
}
static CUresult nv_MemcpyHtoD(CUdeviceptr d, const void *s, size_t n) { return do_copy(d, (u64)(size_t)s, n, 1, 0); }
static CUresult nv_MemcpyDtoH(void *d, CUdeviceptr s, size_t n) { return do_copy((u64)(size_t)d, s, n, 1, 0); }
static CUresult nv_MemcpyDtoD(CUdeviceptr d, CUdeviceptr s, size_t n) { return do_copy(d, s, n, 0, 0); }
static CUresult nv_MemcpyHtoDAsync(CUdeviceptr d, const void *s, size_t n, CUhandle st) { return do_copy(d, (u64)(size_t)s, n, 0, st); }
static CUresult nv_MemcpyDtoHAsync(void *d, CUdeviceptr s, size_t n, CUhandle st) { return do_copy((u64)(size_t)d, s, n, 0, st); }
static CUresult nv_MemcpyDtoDAsync(CUdeviceptr d, CUdeviceptr s, size_t n, CUhandle st) { return do_copy(d, s, n, 0, st); }
/* between devices: through the host (no peer access) */
static CUresult nv_MemcpyPeer(CUdeviceptr d, CUhandle dc, CUdeviceptr s, CUhandle sc, size_t n)
{
    struct dev *dv = dc, *sv = sc;
    u64 off, va;
    int r = OK;
    if (dv == sv)
        return do_copy(d, s, n, 1, 0);
    LOCK();
    if (dv->cap || sv->cap)
        RET(ECAPTURE_);
    nvrm_sync(dv->d);
    stage_own(sv);
    for (off = 0; off < n && !r; off += STAGE) {
        u64 len = n - off < STAGE ? n - off : STAGE;
        int q;
        u8 *sp = stage_get(sv, len, &va, 0, &q);
        r = gcopy(sv, va, s + off, len);
        if (!r && nvrm_sync(sv->d))
            r = EUNKNOWN_;
        if (!r)
            r = copy(dv, 0, d + off, (u64)(size_t)sp, len, 1);
    }
    stage_drop(sv);
    RET(r);
}
static CUresult nv_MemcpyPeerAsync(CUdeviceptr d, CUhandle dc, CUdeviceptr s, CUhandle sc, size_t n, CUhandle st)
{
    (void)st;
    return nv_MemcpyPeer(d, dc, s, sc, n);
}
static CUresult copy2d(const struct HwMemcpy2D *c, int sync, CUhandle st)
{
    struct dev *v;
    size_t y;
    int r = OK;
    if (c->srcArray || c->dstArray)
        return ENOTSUP_;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    pre_cc(v, SS(v, st));
    for (y = 0; y < c->Height && !r; y++) {
        u64 s = (c->srcMemoryType == 1 ? (u64)(size_t)c->srcHost : c->srcDevice) + (c->srcY + y) * c->srcPitch + c->srcXInBytes;
        u64 d = (c->dstMemoryType == 1 ? (u64)(size_t)c->dstHost : c->dstDevice) + (c->dstY + y) * c->dstPitch + c->dstXInBytes;
        r = copy(v, 0, d, s, c->WidthInBytes, 2);
    }
    if (r || !sync || v->cap)
        RET(r);
    {
        u64 t[NCH] = {nvrm_record(v->d, 0)};
        return wait_rel(v, t);
    }
}
static CUresult nv_Memcpy2DUnaligned(const struct HwMemcpy2D *c) { return copy2d(c, 1, 0); }
static CUresult nv_Memcpy2DAsync(const struct HwMemcpy2D *c, CUhandle s)
{
    return copy2d(c, 0, s);
}
static CUresult memset2d(CUdeviceptr d, size_t pitch, unsigned char c, size_t w, size_t h, int sync, CUhandle st)
{
    struct dev *v;
    size_t y;
    int r = OK;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    if (pitch == w)
        w *= h, h = 1;
    pre_cc(v, SS(v, st));
    for (y = 0; y < h && !r; y++) {
        if (!seen(v, d + y * pitch, w))
            r = EINVAL_;
        else
            r = gset(v, d + y * pitch, c, w);
    }
    if (r || !sync || v->cap)
        RET(r);
    {
        u64 t[NCH] = {nvrm_record(v->d, 0)};
        return wait_rel(v, t);
    }
}
static CUresult nv_MemsetD8(CUdeviceptr d, unsigned char c, size_t n) { return memset2d(d, n, c, n, 1, 1, 0); }
static CUresult nv_MemsetD8Async(CUdeviceptr d, unsigned char c, size_t n, CUhandle s)
{
    return memset2d(d, n, c, n, 1, 0, s);
}
static CUresult nv_MemsetD2D8(CUdeviceptr d, size_t p, unsigned char c, size_t w, size_t h) { return memset2d(d, p, c, w, h, 1, 0); }
static CUresult nv_MemsetD2D8Async(CUdeviceptr d, size_t p, unsigned char c, size_t w, size_t h, CUhandle s)
{
    return memset2d(d, p, c, w, h, 0, s);
}

static CUresult nv_StreamCreateWithPriority(CUhandle *s, unsigned flags, int prio)
{
    struct stream *st = calloc(1, sizeof *st);
    st->flags = flags, st->prio = prio, st->dev = cur();
    *s = st;
    return OK;
}
static CUresult nv_StreamGetPriority(CUhandle s, int *p)
{
    *p = s ? ((struct stream *)s)->prio : 0;
    return OK;
}
static CUresult nv_StreamGetFlags(CUhandle s, unsigned *f)
{
    *f = s ? ((struct stream *)s)->flags : 0;
    return OK;
}
static CUresult nv_StreamDestroy(CUhandle s)
{
    free(s);
    return OK;
}
static CUresult nv_StreamSynchronize(CUhandle s)
{
    struct dev *v;
    struct stream *st;
    u64 t[NCH];
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    st = SS(v, s);
    if (st == &v->nullst) {
        UNLOCK();
        return nv_CtxSynchronize();
    }
    if (v->cap)
        RET(OK);
    st_target(v, st, t);
    return wait_rel(v, t);
}
static CUresult nv_StreamQuery(CUhandle s)
{
    struct dev *v;
    struct stream *st;
    u64 t[NCH];
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    if (v->cap)
        RET(OK);
    st = SS(v, s);
    if (st == &v->nullst) {
        memset(t, 0, sizeof t);
        t[1] = v->dlast[1], t[2] = v->dlast[2];
        RET(nvrm_busy(v->d) || !st_done(v, t) ? ENOTREADY_ : OK);
    }
    st_target(v, st, t);
    RET(st_done(v, t) ? OK : ENOTREADY_);
}

static CUresult nv_EventCreate(CUhandle *e, unsigned flags)
{
    struct event *ev = calloc(1, sizeof *ev);
    ev->flags = flags;
    ev->slot = -1;
    ev->dev = -1;
    *e = ev;
    return OK;
}
static void slot_free(struct event *ev)
{
    if (ev->slot >= 0 && ev->dev >= 0 && devs[ev->dev].ntsfree < 4096)
        devs[ev->dev].tsfree[devs[ev->dev].ntsfree++] = ev->slot;
    ev->slot = -1;
}
static CUresult nv_EventDestroy(CUhandle e)
{
    LOCK();
    slot_free(e);
    free(e);
    RET(OK);
}
static CUresult nv_EventRecordWithFlags(CUhandle e, CUhandle s, unsigned flags)
{
    struct event *ev = e;
    struct dev *v;
    struct stream *st;
    int timing = !(ev->flags & 2 /* DISABLE_TIMING */);
    (void)flags;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    if (ev->dev != cur())
        slot_free(ev);
    ev->dev = cur();
    if (timing && ev->slot < 0) {
        if (v->ntsfree)
            ev->slot = v->tsfree[--v->ntsfree];
        else if (v->tsnext < 4096)
            ev->slot = v->tsnext++;
    }
    if (ev->slot >= 0)
        v->ts[2 * ev->slot] = 0;
    st = SS(v, s);
    memcpy(ev->val, st->w, sizeof ev->val);
    ev->gj = v->cap && st->gjc == v->capid ? st->gj : 0, ev->gjc = v->capid;
    if (st->last && !v->cap) { /* (the stream's last work a copy or a lane's kernels: that channel records it, and its time) */
        if (ev->slot >= 0) /* (a timed event after a wait for another stream's: its time after that work, as libcuda's - recon's
                              gpu.phase, timed from an event after the wait for its upload on a copy engine, counted the
                              upload: 1.6 s vs 0.85 on libcuda, 2026-12-18) */
            pre_on(v, st, st->last);
        u64 x = nvrm_chan_record(v->d, st->last, ev->slot >= 0 ? v->tsva + 16ull * ev->slot : 0);
        ev->val[st->last] = st->v[st->last] = x;
        if (IS_CC(st->last))
            st->cdirty = 0;
        else
            v->dlast[st->last] = x;
        RET(OK);
    }
    ev->val[0] = nvrm_record(v->d, ev->slot >= 0 ? v->tsva + 16ull * ev->slot : 0); /* (0 in a capture: done) */
    RET(OK);
}
static CUresult nv_EventQuery(CUhandle e)
{
    struct event *ev = e;
    int r;
    if (ev->dev < 0)
        return OK;
    LOCK();
    r = st_done(&devs[ev->dev], ev->val) ? OK : ENOTREADY_;
    RET(r);
}
static CUresult nv_EventSynchronize(CUhandle e)
{
    struct event *ev = e;
    int r = 0;
    if (ev->dev < 0)
        return OK;
    for (int y = 0; y < NCH && !r; y++) /* (reads only: no lock) */
        r = nvrm_chan_wait(devs[ev->dev].d, y, ev->val[y], 600000);
    if (r) {
        LOCK();
        r = werr(&devs[ev->dev]);
        RET(r);
    }
    return OK;
}
static CUresult nv_EventElapsedTime(float *ms, CUhandle a, CUhandle b)
{
    struct event *x = a, *y = b;
    volatile u64 *tx, *ty;
    if (x->dev < 0 || y->dev < 0 || x->slot < 0 || y->slot < 0)
        return 400; /* INVALID_HANDLE */
    if (nv_EventQuery(a) || nv_EventQuery(b))
        return ENOTREADY_;
    tx = devs[x->dev].ts + 2 * x->slot;
    ty = devs[y->dev].ts + 2 * y->slot;
    for (int i = 0; (!tx[0] || !ty[0]) && i < 1000000; i++) /* (a lane's time: written just after its value) */
        __asm__ volatile("" ::: "memory");
    *ms = (float)((double)(long long)(ty[1] - tx[1]) * 1e-6);
    return OK;
}
static CUresult nv_StreamWaitEvent(CUhandle s, CUhandle e, unsigned f)
{
    struct event *ev = e;
    struct dev *v;
    struct stream *st;
    (void)f;
    if (ev->dev < 0)
        return OK;
    if (ev->dev != cur())
        return nv_EventSynchronize(e); /* another device's: the host waits */
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    st = SS(v, s); /* (its next work waits for the event's, on the GPU) */
    if (v->cap && ev->gjc == v->capid && ev->gj) {
        if (st->gjc != v->capid)
            st->gj = 0, st->gjc = v->capid;
        st->gj |= ev->gj;
    }
    for (int y = 0; y < NCH; y++)
        if (ev->val[y] > st->w[y])
            st->w[y] = ev->val[y];
    RET(OK);
}

static CUresult nv_StreamBeginCapture(CUhandle s, int mode)
{
    struct dev *v;
    struct graph *g;
    (void)mode;
    LOCK();
    if (!(v = D()))
        RET(EUNKNOWN_);
    if (v->cap)
        RET(ECAPTURE_);
    g = calloc(1, sizeof *g);
    g->dev = cur();
    if (!(g->g = nvrm_graph_begin(v->d, 0))) {
        free(g);
        RET(ENOMEM_);
    }
    v->cap = g;
    v->capg = g;
    v->capid++;
    v->capstream = s;
    RET(OK);
}
static CUresult nv_StreamEndCapture(CUhandle s, CUhandle *out)
{
    struct dev *v;
    struct graph *g;
    (void)s;
    LOCK();
    if (!(v = D()) || !v->cap)
        RET(EINVAL_);
    g = v->cap;
    v->cap = 0;
    nvrm_graph_end(v->d, g->g);
    g->refs = 1;
    *out = g;
    RET(OK);
}
static CUresult nv_GraphInstantiate(CUhandle *e, CUhandle g, unsigned long long f)
{
    (void)f;
    LOCK();
    ((struct graph *)g)->refs++;
    *e = g;
    RET(OK);
}
static CUresult nv_GraphLaunch(CUhandle e, CUhandle s)
{
    struct graph *g = e;
    LOCK();
    if (g->dev != cur() || devs[g->dev].cap)
        RET(EINVAL_);
    pre_cc(&devs[g->dev], SS(&devs[g->dev], s));
    nvrm_graph_launch(devs[g->dev].d, g->g);
    RET(OK);
}
static CUresult unref(struct graph *g)
{
    LOCK();
    if (--g->refs == 0) {
        nvrm_graph_free(devs[g->dev].d, g->g);
        free(g);
    }
    RET(OK);
}
static CUresult nv_GraphExecDestroy(CUhandle e) { return unref(e); }
static CUresult nv_GraphDestroy(CUhandle g) { return unref(g); }

/* hw's table, of these */
#define NV_FN(m, name, args) (void *)nv_##m,
static void *const nv_fns[] = {HW_DRIVER(NV_FN) 0};

int hw_nvrm_fill(struct HwDriver *h)
{
    void **slot = (void **)(void *)h;
    int i;
    for (i = 0; nv_fns[i]; i++)
        slot[i] = nv_fns[i];
    return count() ? 0 : 100;
}
