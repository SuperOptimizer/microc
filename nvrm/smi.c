/* mcuda-smi: the GPUs' memory, utilisation, performance state and processes, the way nvidia-smi reports them, with
   none of NVIDIA's user space (no NVML, no nvidia-smi, no libcuda): the kernel driver's RM API on /dev/nvidiactl and
   /dev/nvidiaN, as cuda/nvrm does, but only a client, a device and a subdevice per GPU - no UVM, no channels, no
   memory (it takes none of the GPU's: libcuda's context costs ~300 MB). The controls (open-gpu-kernel-modules
   ctrl2080fb.h, ctrl2080perf.h, ctrl2080gpu.h):
     FB_GET_INFO_V2 (0x20801303)  total and free memory (as nvidia-smi says them)
     PERF_GET_CURRENT_PSTATE      the performance state
     PERF_GET_GPUMON_PERFMON_UTIL_SAMPLES_V2 (0x20802096)  the GR and FB engines' utilisation samples (the last second's)
     GPU_GET_PIDS / GPU_GET_PID_INFO (0x2080018d/e)  the processes with memory on it, and how much
   Without the RM API (no /dev/nvidiactl, a driver that refuses it): libcuda (dlopen'ed) for name and memory only, a
   context each (its own memory is in the numbers it gives, as nvidia-smi's is not).
       mcuda-smi                          a table: each GPU, then its processes
       mcuda-smi -L                       one line a GPU, as nvidia-smi -L
       mcuda-smi [-i N] --query F[,F...]  F of each GPU (or GPU N), CSV without units, as
                                          nvidia-smi --query-gpu=F --format=csv,noheader,nounits: index, name, pstate,
                                          memory.total, memory.used, memory.free, memory.reserved (MiB), temperature.gpu (C), clocks.sm, clocks.mem (MHz; [N/A] where the driver does not say),
                                          utilization.gpu, utilization.memory (%)
       mcuda-smi [-i N] -p                processes: gpu, pid, MiB, graphics-engine %, command
       mcuda-smi [-i N] --query-compute-apps=pid,used_memory,name[,utilization.gpu]   as nvidia-smi's, CSV
       mcuda-smi --raw [-i N]             the FB info values RM gives (KiB), for checking
   N is the driver's order (PCI bus order, nvidia-smi's -i), not CUDA_VISIBLE_DEVICES'. Exit 0 if a GPU answered,
   1 if none did, 2 for a bad argument. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#define NV_ESC_RM_FREE 0x29
#define NV_ESC_RM_CONTROL 0x2A
#define NV_ESC_RM_ALLOC 0x2B
#define NV_ESC_CARD_INFO 200
#define NV_ESC_REGISTER_FD 201
#define NV_IOWR(nr, size) ((3u << 30) | (((size) & 0x3fff) << 16) | ('F' << 8) | (nr))

typedef struct { u32 hRoot, hObjectParent, hObjectOld, status; } NVOS00;
typedef struct { u32 hRoot, hObjectParent, hObjectNew, hClass; u64 pAllocParms; u32 paramsSize, status; } NVOS21;
typedef struct { u32 hClient, hObject, cmd, flags; u64 params; u32 paramsSize, status; } NVOS54;
typedef struct { u32 domain; u8 bus, slot, function; u16 vendor_id, device_id; } nv_pci_info;
typedef struct {
    u8 valid;
    nv_pci_info pci;
    u32 gpu_id;
    u16 interrupt_line;
    u64 reg_address, reg_size, fb_address, fb_size;
    u32 minor_number;
    u8 dev_name[10];
} nv_card_info;
typedef struct { u32 deviceId, hClientShare, hTargetClient, hTargetDevice, flags; u64 vaSpaceSize, vaStartInternal, vaLimitInternal; u32 vaMode; } NV0080_ALLOC;
typedef struct { u32 subDeviceId; } NV2080_ALLOC;

#define NV01_ROOT_CLIENT 0x41
#define NV01_DEVICE_0 0x80
#define NV20_SUBDEVICE_0 0x2080
#define NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2 0x205
#define C_NAME 0x20800110       /* GPU_GET_NAME_STRING (ASCII) */
#define C_FBINFO 0x20801303     /* FB_GET_INFO_V2 */
#define C_PSTATE 0x20802068     /* PERF_GET_CURRENT_PSTATE */
#define C_UTIL 0x20802096       /* PERF_GET_GPUMON_PERFMON_UTIL_SAMPLES_V2 */
#define C_PIDS 0x2080018d       /* GPU_GET_PIDS */
#define C_PIDINFO 0x2080018e    /* GPU_GET_PID_INFO */
#define C_THERMAL 0x20800513    /* THERMAL_SYSTEM_EXECUTE_V2 (ctrl2080thermal.h): instructions, here one sensor reading */
#define C_CLKSAMP 0x20801037    /* CLK_PMUMON_CLK_DOMAINS_GET_SAMPLES (ctrl2080clk.h): the PMU's clock samples */
/* FB info indices */
enum { FB_RAM = 0x7, FB_TOTAL = 0x8, FB_HEAP = 0x9, FB_HEAP_FREE = 0x16, FB_USABLE = 0x20 };

/* PERFMON_UTIL samples: a timestamp and six engines (fb, gr, nvenc, nvdec, nvjpg, nvofa), util in 1/100 % */
typedef struct { u32 util, vgpuScale, procId, subProcessID; char subProcessName[100]; u64 pOsPidInfo __attribute__((aligned(8))); } eng_sample;
typedef struct { u64 ts; eng_sample fb, gr, nvenc, nvdec, nvjpg, nvofa; } util_sample;
#define NUTIL 72
typedef struct { u8 type; u32 bufSize, count, tracker; util_sample s[NUTIL] __attribute__((aligned(8))); } util_params;
typedef struct { u32 idType, id, count; u32 pid[950]; } pids_params;
typedef struct {
    u32 pid, index, result;
    struct { u64 priv, sharedOwned, sharedDuped, pPriv, pSharedOwned, pSharedDuped; } mem __attribute__((aligned(8)));
    u32 ci, gi;
} pidinfo;
typedef struct { u32 n; pidinfo l[200] __attribute__((aligned(8))); } pidinfo_params;

typedef struct {
    int ok, minor;
    u32 device, subdevice;
    char name[128];
    u64 total, free, reserved; /* bytes */
    int pstate, util_gr, util_fb;
    char bus[32];        /* (nvidia-smi's pci.bus_id: 00000000:01:00.0) */
    int temp;            /* GPU temperature (C), -1000 if the driver does not say */
    int clk_sm, clk_mem; /* graphics and memory clocks (MHz), -1 if not said */
    int np;              /* the processes' graphics-engine utilisation of the last second, from the samples' process ids */
    u32 ppid[64];
    int putil[64];
} gpu;

static int fd_ctl = -1;
static u32 root;

static int nv_ioctl(int fd, u32 nr, void *arg, u32 size)
{
    int r;
    do
        r = ioctl(fd, NV_IOWR(nr, size), arg);
    while (r < 0 && errno == EINTR);
    return r;
}
static u32 rm_alloc(u32 parent, u32 cls, void *params, u32 psize)
{
    NVOS21 a;
    memset(&a, 0, sizeof a);
    a.hRoot = root, a.hObjectParent = parent, a.hClass = cls, a.pAllocParms = (u64)(size_t)params, a.paramsSize = psize;
    if (nv_ioctl(fd_ctl, NV_ESC_RM_ALLOC, &a, sizeof a) < 0 || a.status)
        return 0;
    return a.hObjectNew;
}
static int rm_control(u32 obj, u32 cmd, void *params, u32 psize)
{
    NVOS54 c;
    memset(&c, 0, sizeof c);
    c.hClient = root, c.hObject = obj, c.cmd = cmd, c.params = (u64)(size_t)params, c.paramsSize = psize;
    if (nv_ioctl(fd_ctl, NV_ESC_RM_CONTROL, &c, sizeof c) < 0 || c.status)
        return -1;
    return 0;
}

/* the RM path: every card this process can open, in the driver's order */
static int rm_gpus(gpu *g, int max)
{
    static nv_card_info cards[64];
    NVOS21 a;
    int n = 0, i;
    if ((fd_ctl = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC)) < 0)
        return -1;
    memset(&a, 0, sizeof a);
    a.hClass = NV01_ROOT_CLIENT;
    if (nv_ioctl(fd_ctl, NV_ESC_RM_ALLOC, &a, sizeof a) < 0 || a.status)
        return -1;
    root = a.hObjectNew;
    memset(cards, 0, sizeof cards);
    if (nv_ioctl(fd_ctl, NV_ESC_CARD_INFO, cards, sizeof cards) < 0)
        return -1;
    for (i = 0; i < 64 && n < max; i++) {
        char node[32];
        int fd, ctl = fd_ctl;
        u32 id[8];
        NV0080_ALLOC dp;
        NV2080_ALLOC sp;
        if (!cards[i].valid)
            continue;
        snprintf(node, sizeof node, "/dev/nvidia%u", cards[i].minor_number);
        if (access(node, R_OK | W_OK))
            continue;
        memset(&g[n], 0, sizeof g[n]);
        g[n].minor = (int)cards[i].minor_number, g[n].pstate = -1, g[n].util_gr = g[n].util_fb = -1;
        g[n].temp = -1000, g[n].clk_sm = g[n].clk_mem = -1;
        snprintf(g[n].bus, sizeof g[n].bus, "%08X:%02X:%02X.%X", cards[i].pci.domain, cards[i].pci.bus, cards[i].pci.slot, cards[i].pci.function);
        n++;
        if ((fd = open(node, O_RDWR | O_CLOEXEC)) < 0)
            continue;
        if (nv_ioctl(fd, NV_ESC_REGISTER_FD, &ctl, sizeof ctl) < 0)
            continue; /* (fd stays open: the registration is what RM keys this GPU's use to) */
        memset(id, 0, sizeof id);
        id[0] = cards[i].gpu_id;
        if (rm_control(root, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, id, sizeof id))
            continue;
        memset(&dp, 0, sizeof dp);
        dp.deviceId = id[2], dp.hClientShare = root;
        memset(&sp, 0, sizeof sp);
        if (!(g[n - 1].device = rm_alloc(root, NV01_DEVICE_0, &dp, sizeof dp)) ||
            !(g[n - 1].subdevice = rm_alloc(g[n - 1].device, NV20_SUBDEVICE_0, &sp, sizeof sp)))
            continue;
        g[n - 1].ok = 1;
    }
    return n;
}

static int fbinfo(gpu *g, const u32 *idx, u32 *val, int k)
{
    struct { u32 n; u32 l[2 * 128]; } fb;
    int i;
    memset(&fb, 0, sizeof fb);
    fb.n = (u32)k;
    for (i = 0; i < k; i++)
        fb.l[2 * i] = idx[i];
    if (rm_control(g->subdevice, C_FBINFO, &fb, sizeof fb))
        return -1;
    for (i = 0; i < k; i++)
        val[i] = fb.l[2 * i + 1];
    return 0;
}

/* temperature: a THERMAL_SYSTEM_EXECUTE_V2 list of one GET_STATUS_SENSOR_READING (opcode 0x1500) for sensor 0, the GPU's
   (each instruction: result, executed, opcode, then 8 words of operands) */
static void rm_temp(gpu *g)
{
    static struct { u32 ver, rev, isize, flags, ok, n; struct { u32 result, executed, opcode, op[8]; } in[32]; } t;
    memset(&t, 0, sizeof t);
    t.ver = 1, t.rev = 0, t.isize = sizeof t.in[0], t.n = 1;
    t.in[0].opcode = 0x1500, t.in[0].op[0] = 0; /* sensorIndex */
    if (!rm_control(g->subdevice, C_THERMAL, &t, sizeof t) && t.ok == 1 && t.in[0].executed && !t.in[0].result)
        g->temp = (int)t.in[0].op[1];
}
/* clocks: the latest of the PMU's clock samples (graphics and DRAM, kHz) */
static void rm_clocks(gpu *g)
{
    static struct {
        u32 tail, seq, head, num, resets, mode;
        struct { u64 ts; u32 gpc, dram, nvd, agpc; } s[250] __attribute__((aligned(8)));
    } c;
    int i, best = -1;
    memset(&c, 0, sizeof c);
    c.mode = 1; /* LATEST_SAMPLE_ONLY */
    if (rm_control(g->subdevice, C_CLKSAMP, &c, sizeof c))
        return;
    for (i = 0; i < 250; i++)
        if (c.s[i].ts && (best < 0 || c.s[i].ts > c.s[best].ts))
            best = i;
    if (best < 0)
        return;
    if (c.s[best].gpc != 0xffffffffu)
        g->clk_sm = (int)(c.s[best].gpc / 1000);
    if (c.s[best].dram != 0xffffffffu)
        g->clk_mem = (int)(c.s[best].dram / 1000);
}

static void rm_query(gpu *g)
{
    struct { u32 flags; char name[128]; } nm; /* (580, 590: the name a union with 64 UTF-16 units, 132 bytes; 595 on: 68) */
    static util_params up;
    u32 ps = 0, idx[3] = {FB_TOTAL, FB_HEAP, FB_HEAP_FREE}, v[3];
    int i;
    memset(&nm, 0, sizeof nm);
    if (!rm_control(g->subdevice, C_NAME, &nm, 68) || (memset(&nm, 0, sizeof nm), !rm_control(g->subdevice, C_NAME, &nm, 132)))
        memcpy(g->name, nm.name, 63);
    /* (as nvidia-smi: total is TOTAL_RAM_SIZE, reserved the part of it outside the heap RM manages, free the heap's
       free part, used the rest of the heap; checked against nvidia-smi on a dev desktop's 5060 Tis, 595.99.02) */
    if (!fbinfo(g, idx, v, 3)) {
        g->total = (u64)v[0] << 10, g->free = (u64)v[2] << 10;
        g->reserved = v[0] > v[1] ? (u64)(v[0] - v[1]) << 10 : 0;
    }
    rm_temp(g);
    rm_clocks(g);
    if (!rm_control(g->subdevice, C_PSTATE, &ps, sizeof ps))
        for (i = 0; i < 16; i++)
            if (ps == 1u << i)
                g->pstate = i;
    memset(&up, 0, sizeof up);
    up.type = 2; /* PERFMON_UTIL */
    up.bufSize = sizeof up.s;
    if (!rm_control(g->subdevice, C_UTIL, &up, sizeof up)) {
        /* (the samples of the last second, by their timestamps (ns), averaged: as NVML's utilisation rates) */
        u64 last = 0, win = getenv("MCUDA_SMI_WIN_MS") ? (u64)atoll(getenv("MCUDA_SMI_WIN_MS")) * 1000000ull : 1000000000ull;
        long sg = 0, sf = 0, n = 0;
        for (i = 0; i < NUTIL; i++)
            if (up.s[i].ts > last)
                last = up.s[i].ts;
        for (i = 0; i < NUTIL; i++)
            if (up.s[i].ts && up.s[i].ts + win > last)
                sg += up.s[i].gr.util, sf += up.s[i].fb.util, n++;
        if (n)
            g->util_gr = (int)((sg / n + 50) / 100), g->util_fb = (int)((sf / n + 50) / 100);
        /* (each process's: the graphics engine's samples it was named in, as nvidia-smi pmon's sm %) */
        {
            long tot[64] = {0};
            int j;
            g->np = 0;
            for (i = 0; i < NUTIL; i++) {
                u32 pid = up.s[i].gr.procId;
                if (!up.s[i].ts || up.s[i].ts + win <= last || !pid)
                    continue;
                for (j = 0; j < g->np && g->ppid[j] != pid; j++)
                    ;
                if (j == g->np && g->np < 64)
                    g->ppid[g->np++] = pid;
                if (j < 64)
                    tot[j] += up.s[i].gr.util;
            }
            for (j = 0; j < g->np; j++)
                g->putil[j] = n ? (int)((tot[j] / n + 50) / 100) : 0;
        }
    }
}

/* processes with memory on the GPU: pid, bytes */
static int rm_procs(gpu *g, u32 *pid, u64 *bytes, int max)
{
    static pids_params pp;
    static pidinfo_params pi;
    int n, i;
    memset(&pp, 0, sizeof pp);
    pp.idType = 0, pp.id = NV20_SUBDEVICE_0; /* (the subdevice's class: every process with anything on it) */
    if (rm_control(g->subdevice, C_PIDS, &pp, sizeof pp))
        return -1;
    n = (int)pp.count < max ? (int)pp.count : max;
    if (n > 200)
        n = 200;
    memset(&pi, 0, sizeof pi);
    pi.n = (u32)n;
    for (i = 0; i < n; i++)
        pi.l[i].pid = pp.pid[i], pi.l[i].index = 0; /* VIDEO_MEMORY_USAGE */
    if (n && rm_control(g->subdevice, C_PIDINFO, &pi, sizeof pi))
        return -1;
    for (i = 0; i < n; i++)
        pid[i] = pi.l[i].pid, bytes[i] = pi.l[i].result ? 0 : pi.l[i].mem.priv + pi.l[i].mem.sharedOwned;
    return n;
}

/* the fallback: libcuda, name and memory (a context each: its memory counts as used) */
static int cu_gpus(gpu *g, int max)
{
    void *h = dlopen("libcuda.so.1", RTLD_NOW);
    int (*init)(unsigned), (*count)(int *), (*get)(int *, int), (*name)(char *, int, int), (*retain)(void **, int),
        (*setctx)(void *), (*meminfo)(size_t *, size_t *), (*release)(int);
    int n = 0, i, dev;
    if (!h)
        return -1;
    init = (int (*)(unsigned))dlsym(h, "cuInit");
    count = (int (*)(int *))dlsym(h, "cuDeviceGetCount");
    get = (int (*)(int *, int))dlsym(h, "cuDeviceGet");
    name = (int (*)(char *, int, int))dlsym(h, "cuDeviceGetName");
    retain = (int (*)(void **, int))dlsym(h, "cuDevicePrimaryCtxRetain");
    setctx = (int (*)(void *))dlsym(h, "cuCtxSetCurrent");
    meminfo = (int (*)(size_t *, size_t *))dlsym(h, "cuMemGetInfo_v2");
    release = (int (*)(int))dlsym(h, "cuDevicePrimaryCtxRelease_v2");
    if (!init || !count || !get || !name || !retain || !setctx || !meminfo || init(0) || count(&n))
        return -1;
    if (n > max)
        n = max;
    for (i = 0; i < n; i++) {
        void *ctx = 0;
        size_t fr = 0, tot = 0;
        memset(&g[i], 0, sizeof g[i]);
        g[i].pstate = g[i].util_gr = g[i].util_fb = -1, g[i].minor = i;
        if (get(&dev, i))
            continue;
        name(g[i].name, sizeof g[i].name, dev);
        if (!retain(&ctx, dev) && !setctx(ctx) && !meminfo(&fr, &tot))
            g[i].total = tot, g[i].free = fr, g[i].ok = 1;
        if (release)
            release(dev);
    }
    return n;
}

static const char *comm(u32 pid, char *b, size_t n)
{
    char p[64];
    FILE *f;
    size_t k;
    snprintf(p, sizeof p, "/proc/%u/cmdline", pid);
    b[0] = 0;
    if ((f = fopen(p, "r"))) {
        k = fread(b, 1, n - 1, f);
        fclose(f);
        b[k] = 0;
        for (size_t i = 0; i + 1 < k; i++)
            if (!b[i])
                b[i] = ' ';
    }
    if (!b[0])
        snprintf(b, n, "(pid %u: not visible here)", pid);
    return b;
}

#define MIB(x) ((unsigned long long)(((x) + (1ull << 20) - 1) >> 20)) /* (rounded up, as nvidia-smi's MiB) */

static int putil(const gpu *g, u32 pid)
{
    int j;
    for (j = 0; j < g->np; j++)
        if (g->ppid[j] == pid)
            return g->putil[j];
    return 0;
}

static int field(gpu *g, int idx, const char *f, char *out, size_t n)
{
    if (!strcmp(f, "index")) snprintf(out, n, "%d", idx);
    else if (!strcmp(f, "pci.bus_id")) snprintf(out, n, "%s", g->bus[0] ? g->bus : "[N/A]");
    else if (!strcmp(f, "temperature.gpu")) g->temp <= -1000 ? snprintf(out, n, "[N/A]") : snprintf(out, n, "%d", g->temp);
    else if (!strcmp(f, "clocks.sm") || !strcmp(f, "clocks.gr")) g->clk_sm < 0 ? snprintf(out, n, "[N/A]") : snprintf(out, n, "%d", g->clk_sm);
    else if (!strcmp(f, "clocks.mem")) g->clk_mem < 0 ? snprintf(out, n, "[N/A]") : snprintf(out, n, "%d", g->clk_mem);
    /* (clocks: the PMU's samples are NOT_SUPPORTED (0x56) on a GeForce 5060 Ti, 595.99; power and fan: their controls are
       not in NVIDIA's open RM headers - [N/A], as nvidia-smi where a GPU does not say) */
    else if (!strcmp(f, "power.draw") || !strcmp(f, "power.limit") || !strcmp(f, "fan.speed")) snprintf(out, n, "[N/A]");
    else if (!strcmp(f, "name")) snprintf(out, n, "%s", g->name);
    else if (!strcmp(f, "pstate")) g->pstate < 0 ? snprintf(out, n, "[N/A]") : snprintf(out, n, "P%d", g->pstate);
    else if (!strcmp(f, "memory.total")) snprintf(out, n, "%llu", MIB(g->total));
    else if (!strcmp(f, "memory.free")) snprintf(out, n, "%llu", MIB(g->free));
    else if (!strcmp(f, "memory.used")) snprintf(out, n, "%llu", MIB(g->total - g->free - g->reserved));
    else if (!strcmp(f, "memory.reserved")) snprintf(out, n, "%llu", MIB(g->reserved));
    else if (!strcmp(f, "utilization.gpu")) g->util_gr < 0 ? snprintf(out, n, "[N/A]") : snprintf(out, n, "%d", g->util_gr);
    else if (!strcmp(f, "utilization.memory")) g->util_fb < 0 ? snprintf(out, n, "[N/A]") : snprintf(out, n, "%d", g->util_fb);
    else return -1;
    return 0;
}

int main(int argc, char **argv)
{
    static gpu g[64];
    const char *query = 0, *apps = 0;
    int only = -1, list = 0, procs = 0, raw = 0, n, i, rm = 1, any = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-i") && i + 1 < argc) only = atoi(argv[++i]);
        else if (!strncmp(argv[i], "--id=", 5)) only = atoi(argv[i] + 5);
        else if (!strcmp(argv[i], "--query") && i + 1 < argc) query = argv[++i];
        else if (!strncmp(argv[i], "--query-gpu=", 12)) query = argv[i] + 12;
        else if (!strncmp(argv[i], "--query-compute-apps=", 21)) apps = argv[i] + 21;
        else if (!strcmp(argv[i], "-L")) list = 1;
        else if (!strcmp(argv[i], "-p")) procs = 1;
        else if (!strcmp(argv[i], "--raw")) raw = 1;
        else if (!strncmp(argv[i], "--format", 8)) ; /* (nvidia-smi's: CSV without header or units is all there is) */
        else {
            fprintf(stderr, "usage: mcuda-smi [-L] [-p] [-i N] [--query-gpu=F[,F...]] [--query-compute-apps=pid,used_memory,name,utilization.gpu] [--raw]\n");
            return 2;
        }
    }
    if (query) { /* (every field known, before any output) */
        char q[512], *s, *t, out[160];
        gpu z;
        memset(&z, 0, sizeof z);
        snprintf(q, sizeof q, "%s", query);
        for (s = strtok_r(q, ",", &t); s; s = strtok_r(0, ",", &t)) {
            while (*s == ' ')
                s++;
            if (field(&z, 0, s, out, sizeof out)) {
                fprintf(stderr, "mcuda-smi: no field %s (index name pci.bus_id pstate memory.total memory.used memory.free "
                                "memory.reserved utilization.gpu utilization.memory; [N/A] for now: temperature.gpu power.draw "
                                "power.limit clocks.sm clocks.mem fan.speed)\n", s);
                return 2;
            }
        }
    }
    n = getenv("MCUDA_SMI_LIBCUDA") && strcmp(getenv("MCUDA_SMI_LIBCUDA"), "0") ? 0 : rm_gpus(g, 64); /* (=1: the fallback, tested) */
    for (i = 0; i < n && !g[i].ok; i++)
        ;
    if (n <= 0 || i == n) { /* (no GPU answered by the RM API: libcuda's view) */
        if (getenv("MCUDA_SMI_DEBUG"))
            fprintf(stderr, "mcuda-smi: the RM API did not answer: libcuda instead\n");
        rm = 0;
        if ((n = cu_gpus(g, 64)) < 0)
            n = 0;
    }
    for (i = 0; i < n; i++) {
        char out[160], c[512];
        if ((only >= 0 && i != only) || !g[i].ok)
            continue;
        any = 1;
        if (rm)
            rm_query(&g[i]);
        if (list) {
            printf("GPU %d: %s\n", i, g[i].name);
            continue;
        }
        if (raw) {
            u32 idx[5] = {FB_RAM, FB_TOTAL, FB_HEAP, FB_HEAP_FREE, FB_USABLE}, v[5];
            if (rm && !fbinfo(&g[i], idx, v, 5))
                printf("gpu %d: RAM_SIZE %u TOTAL_RAM_SIZE %u HEAP_SIZE %u HEAP_FREE %u USABLE_RAM_SIZE %u (KiB)\n", i, v[0], v[1], v[2], v[3], v[4]);
            continue;
        }
        if (apps) { /* (nvidia-smi --query-compute-apps: a line a process with memory on the GPU; utilization.gpu, ours: its share
                       of the graphics engine in the last second) */
            u32 pid[200];
            u64 b[200];
            int k = rm ? rm_procs(&g[i], pid, b, 200) : 0, j;
            for (j = 0; j < k; j++) {
                char q[256], *s, *t;
                int first = 1;
                if (pid[j] == (u32)getpid() || !b[j])
                    continue;
                snprintf(q, sizeof q, "%s", apps);
                for (s = strtok_r(q, ",", &t); s; s = strtok_r(0, ",", &t)) {
                    while (*s == ' ')
                        s++;
                    if (!strcmp(s, "pid")) snprintf(out, sizeof out, "%u", pid[j]);
                    else if (!strcmp(s, "used_memory") || !strcmp(s, "used_gpu_memory")) snprintf(out, sizeof out, "%llu", MIB(b[j]));
                    else if (!strcmp(s, "name") || !strcmp(s, "process_name")) comm(pid[j], out, sizeof out);
                    else if (!strcmp(s, "utilization.gpu")) snprintf(out, sizeof out, "%d", putil(&g[i], pid[j]));
                    else if (!strcmp(s, "gpu_bus_id")) snprintf(out, sizeof out, "%s", g[i].bus);
                    else if (!strcmp(s, "gpu_index")) snprintf(out, sizeof out, "%d", i);
                    else snprintf(out, sizeof out, "[N/A]");
                    printf("%s%s", first ? "" : ", ", out);
                    first = 0;
                }
                printf("\n");
            }
            continue;
        }
        if (query) {
            char q[512], *s, *t;
            int first = 1;
            snprintf(q, sizeof q, "%s", query);
            for (s = strtok_r(q, ",", &t); s; s = strtok_r(0, ",", &t)) {
                while (*s == ' ')
                    s++;
                field(&g[i], i, s, out, sizeof out);
                printf("%s%s", first ? "" : ", ", out);
                first = 0;
            }
            printf("\n");
            continue;
        }
        if (!procs) {
            char u[16], p[16];
            snprintf(u, sizeof u, g[i].util_gr < 0 ? "-" : "%d%%", g[i].util_gr);
            snprintf(p, sizeof p, g[i].pstate < 0 ? "-" : "P%d", g[i].pstate);
            printf("GPU %d  %-30s %6llu / %6llu MiB used, %6llu free  util %4s  %s%s\n", i, g[i].name, MIB(g[i].total - g[i].free - g[i].reserved),
                   MIB(g[i].total), MIB(g[i].free), u, p, rm ? "" : "  (libcuda)");
        }
        if (rm) {
            u32 pid[200];
            u64 b[200];
            int k = rm_procs(&g[i], pid, b, 200), j;
            for (j = 0; j < k; j++)
                if (pid[j] != (u32)getpid() && b[j]) /* (as nvidia-smi: the processes holding memory there) */
                    printf("  %d %8u %6llu MiB %3d%%  %s\n", i, pid[j], MIB(b[j]), putil(&g[i], pid[j]), comm(pid[j], c, sizeof c));
        }
    }
    return any ? 0 : 1;
}
