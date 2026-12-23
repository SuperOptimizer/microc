/* nvrm.c - see nvrm.h. The steps (the same ones NVIDIA's libcuda and tinygrad's NV back end take):
     /dev/nvidiactl: a client (NV01_ROOT_CLIENT); the cards (NV_ESC_CARD_INFO); /dev/nvidiaN registered to it;
     the device (NV01_DEVICE_0), subdevice (NV20_SUBDEVICE_0), a virtual-memory object (NV01_MEMORY_VIRTUAL), the
     usermode MMIO page (doorbell); a GPU VA space (FERMI_VASPACE_A) owned by UVM (/dev/nvidia-uvm registers the GPU
     and the VA space), so that a buffer has one address for the CPU and the GPU;
     a channel group (TSG) with a context share, and in it two GPFIFO channels: compute (subchannel 1) and copy
     (subchannel 4); each channel's ring and USERD (GPPut) in VRAM the CPU maps; work is submitted by writing a
     GPFIFO entry, GPPut, and the channel's token to the doorbell.
   A launch is a QMD (V05_00 on Blackwell, 384 bytes) and constant bank 0 (0x380 bytes the driver's, then the
   parameters) in memory, sent by SEND_PCAS_A / SEND_SIGNALING_PCAS2_B; launches of one submission are chained
   (each QMD names the next as its dependent), so they run in order like a stream. Completion: a semaphore release
   (SEM_EXECUTE with WFI) in host memory the CPU polls. */
#define _GNU_SOURCE
#include "nvrm.h"
#include "own.h"
/* the cubin reader is sassy's (github.com/SuperOptimizer/sassy: cubin.h / cubin.c). Vendored in microc at
   nvrm/ beside sass/, the relative path finds it; a standalone build sets NVRM_CUBIN_H (Makefile: SASS=) */
#ifndef NVRM_CUBIN_H
#define NVRM_CUBIN_H "../sass/cubin.h"
#endif
#include NVRM_CUBIN_H
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

/* ---- the RM API: escapes and their parameters (nv_escape.h, nv-ioctl-numbers.h, nvos.h) ---- */
#define NV_ESC_RM_ALLOC_MEMORY 0x27
#define NV_ESC_RM_FREE 0x29
#define NV_ESC_RM_CONTROL 0x2A
#define NV_ESC_RM_ALLOC 0x2B
#define NV_ESC_RM_MAP_MEMORY 0x4E
#define NV_ESC_RM_MAP_MEMORY_DMA 0x57
#define NV_ESC_CARD_INFO 200
#define NV_ESC_REGISTER_FD 201
#define NV_IOWR(nr, size) ((3u << 30) | (((size) & 0x3fff) << 16) | ('F' << 8) | (nr))

typedef struct { u32 hRoot, hObjectParent, hObjectOld, status; } NVOS00;
typedef struct { u32 hRoot, hObjectParent, hObjectNew, hClass, flags; u64 pMemory, limit; u32 status; } NVOS02;
typedef struct { NVOS02 p; int fd; } NVOS02_FD;
typedef struct { u32 hRoot, hObjectParent, hObjectNew, hClass; u64 pAllocParms; u32 paramsSize, status; } NVOS21;
typedef struct { u32 hClient, hDevice, hMemory; u64 offset, length, pLinearAddress; u32 status, flags; } NVOS33;
typedef struct { NVOS33 p; int fd; } NVOS33_FD;
typedef struct { u32 hClient, hDevice, hDma, hMemory; u64 offset, length; u32 flags, flags2, kindOverride; u64 dmaOffset; u32 status; } NVOS46;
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

typedef struct {
    u32 owner, type, flags, width, height;
    int pitch;
    u32 attr, attr2, format, comprCovg, zcullCovg;
    u64 rangeLo, rangeHi, size, alignment, offset, limit, address;
    u32 ctagOffset, hVASpace, internalflags, tag;
    int numaNode;
} NV_MEMORY_ALLOCATION_PARAMS;
typedef struct { u32 deviceId, hClientShare, hTargetClient, hTargetDevice, flags; u64 vaSpaceSize, vaStartInternal, vaLimitInternal; u32 vaMode; } NV0080_ALLOC;
typedef struct { u32 subDeviceId; } NV2080_ALLOC;
typedef struct { u64 offset, limit; u32 hVASpace; } NV_MEMORY_VIRTUAL_ALLOC;
typedef struct { u32 index, flags; u64 vaSize, vaStartInternal, vaLimitInternal; u32 bigPageSize; u64 vaBase; u32 pasid; } NV_VASPACE_ALLOC;
/* (RM copies its own sizeof of an alloc's parameters, whatever size is passed: these are as large as the largest of the
   drivers nvrm knows, zeroed - 615 added reserved, internalFlags to the group's, 620 reserved2 to it and reserved to the
   context share's; an older RM reads its own prefix) */
typedef struct { u32 hObjectError, hObjectEccError, hVASpace, engineType; u8 bIsCallingContextVgpuPlugin; u32 reserved, reserved2, internalFlags; } NV_CHANNEL_GROUP_ALLOC;
typedef struct { u32 hVASpace, flags, subctxId, reserved; } NV_CTXSHARE_ALLOC;
typedef struct { u64 base, size; u32 addressSpace, cacheAttrib; } NV_MEMORY_DESC;
/* the channel's parameters as 580-595 have them; 610 on: hHandleVASpace after hVASpace, the rest 8 bytes on
   (chan_new writes the newer layout from this one) */
typedef struct {
    u32 hObjectError, hObjectBuffer;
    u64 gpFifoOffset;
    u32 gpFifoEntries, flags;
    u32 hContextShare, hVASpace;
    u32 hUserdMemory[8];
    u64 userdOffset[8];
    u32 engineType, cid, subDeviceId, hObjectEccError;
    NV_MEMORY_DESC instanceMem, userdMem, ramfcMem, mthdbufMem;
    u32 hPhysChannelGroup, internalFlags;
    NV_MEMORY_DESC errorNotifierMem, eccErrorNotifierMem;
    u32 ProcessID, SubProcessID;
    u32 encryptIv[3], decryptIv[3], hmacNonce[8];
    u32 tpcConfigID;
} NV_CHANNEL_ALLOC;

/* classes */
#define NV01_ROOT_CLIENT 0x41
#define NV01_DEVICE_0 0x80
#define NV20_SUBDEVICE_0 0x2080
#define NV01_MEMORY_VIRTUAL 0x70
#define NV1_MEMORY_USER 0x40
#define NV01_MEMORY_SYSTEM 0x3e
#define NV01_MEMORY_SYSTEM_OS_DESCRIPTOR 0x71
#define FERMI_VASPACE_A 0x90f1
#define KEPLER_CHANNEL_GROUP_A 0xa06c
#define FERMI_CONTEXT_SHARE_A 0x9067
#define TURING_USERMODE_A 0xc461
#define HOPPER_USERMODE_A 0xc661

/* controls */
#define NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION_V2 0x13e
#define NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2 0x205
#define NV0080_CTRL_CMD_GPU_GET_CLASSLIST 0x800201
#define NV2080_CTRL_CMD_GPU_GET_GID_INFO 0x2080014a
#define NV2080_CTRL_CMD_GR_GET_INFO 0x20801201
#define NVA06C_CTRL_CMD_GPFIFO_SCHEDULE 0xa06c0101
#define NVA06C_CTRL_CMD_SET_TIMESLICE 0xa06c0103
#define NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN 0xc36f0108

/* ---- UVM (uvm_ioctl.h, uvm_linux_ioctl.h): the request is the number itself ---- */
#define UVM_INITIALIZE 0x30000001
#define UVM_REGISTER_GPU_VASPACE 25
#define UVM_REGISTER_CHANNEL 27
#define UVM_MAP_EXTERNAL_ALLOCATION 33
#define UVM_REGISTER_GPU 37
#define UVM_CREATE_EXTERNAL_RANGE 73
#define UVM_MM_INITIALIZE 75
typedef struct { u8 uuid[16]; } nv_uuid;
typedef struct { u64 flags; u32 rmStatus; } UVM_INITIALIZE_PARAMS;
typedef struct { int uvmFd; u32 rmStatus; } UVM_MM_INITIALIZE_PARAMS;
typedef struct { nv_uuid gpu_uuid; u8 numaEnabled; int numaNodeId, rmCtrlFd; u32 hClient, hSmcPartRef, rmStatus; } UVM_REGISTER_GPU_PARAMS;
typedef struct { nv_uuid gpuUuid; int rmCtrlFd; u32 hClient, hVaSpace, rmStatus; } UVM_REGISTER_GPU_VASPACE_PARAMS;
typedef struct { nv_uuid gpuUuid; int rmCtrlFd; u32 hClient, hChannel; u64 base, length; u32 rmStatus; } UVM_REGISTER_CHANNEL_PARAMS;
typedef struct { u64 base, length; u32 rmStatus; } UVM_CREATE_EXTERNAL_RANGE_PARAMS;
typedef struct { nv_uuid gpuUuid; u32 gpuMappingType, gpuCachingType, gpuFormatType, gpuElementBits, gpuCompressionType; } UvmGpuMappingAttributes;
typedef struct {
    u64 base, length, offset;
    UvmGpuMappingAttributes perGpuAttributes[256];
    u64 gpuAttributesCount;
    int rmCtrlFd;
    u32 hClient, hMemory, rmStatus;
} UVM_MAP_EXTERNAL_ALLOCATION_PARAMS;

/* ---- methods (clc56f host, clc6c0 compute, clc6b5 copy) ---- */
#define NVC56F_NON_STALL_INTERRUPT 0x20
#define NVC56F_SEM_ADDR_LO 0x5c
#define NVC6C0_SET_OBJECT 0x0
#define NVC6C0_SET_SHADER_SHARED_MEMORY_WINDOW_A 0x2a0
#define NVC6C0_SEND_PCAS_A 0x2b4
#define NVC6C0_SEND_SIGNALING_PCAS2_B 0x2c0
#define NVC6C0_SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A 0x2e4
#define NVC6C0_SET_SHADER_LOCAL_MEMORY_A 0x790
#define NVC6C0_SET_SHADER_LOCAL_MEMORY_WINDOW_A 0x7b0
#define NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI 0x1698
#define NVC6B5_SET_SEMAPHORE_A 0x240
#define NVC6B5_LAUNCH_DMA 0x300
#define NVC6B5_OFFSET_IN_UPPER 0x400
#define NVC6B5_LINE_LENGTH_IN 0x418
#define SUBC_COMPUTE 1
#define SUBC_COPY 4

#define SHARED_WINDOW 0x729400000000ull
#define LOCAL_WINDOW 0x729300000000ull
#define GPFIFO_ENTRIES 0x400
#define PB_SIZE (4u << 20)   /* a channel's command buffer (ring of pushbuffer space) */
#define QMD_SLOT 8192u       /* a launch's QMD (384 bytes, then constant bank 0 at +512: 0x380 bytes, 4 KiB of parameters) */
#define QMD_RING (64u << 20) /* launches in flight: 8192 */

struct chan {
    u32 h;           /* the channel */
    u32 token;       /* work submit token (to the doorbell) */
    volatile u64 *ring; /* GPFIFO entries */
    volatile u32 *gpput, *gpget;
    u32 put;         /* entries written */
    u64 entval[GPFIFO_ENTRIES]; /* the semaphore value that says entry i is done (USERD's GPGet is not kept up to
                                   date on GB20x: read 0 with 1022 entries done) */
    u32 relpos;      /* pbpos after the last semaphore release */
    u32 *pb;         /* command buffer (host memory) */
    u64 pbva;
    u32 pbpos, pbstart; /* dwords: the next free one; the start of what is not yet submitted */
    volatile u64 *sem;  /* semaphore the channel releases (host memory) */
    u64 semva, value;
    volatile u32 *note; /* its own error notifier (lanes, async copy channels; 0: the device's) */
    struct { u32 put, line; u64 val, ev; } kh[16]; /* (its last submissions, where from: hang_dump) */
};

/* a compute channel and the launches of its submission being built */
struct lane {
    struct chan c;
    u8 *prev_qmd;        /* the last launch of the submission being built: the next one chains to it */
    u8 prev_shadow[384];
    int pending;         /* launches not yet submitted */
    int inv;             /* a module loaded since the last invalidation of the shader caches */
    struct { u64 v; u8 *slot; struct nvrm_kernel *k; int head; u32 put; } hist[64]; /* (the last launches: hang_dump) */
    u32 prev_put;        /* (the channel's GPFIFO entries when prev_qmd was launched: a kick since and it is submitted) */
};
#define NVRM_LANES NVRM_NLANES

struct prof_rec;
struct nvrm_dev {
    struct own *own;      /* the card was started by us, not by the kernel's driver (own.h); 0: by that */
    int started;          /* nvrm_start's done (nvrm_open leaves it to the first use that needs a channel: NVRM_LAZY=0, at once) */
    u8 *pts;              /* NVRM_PROF: the launches' timestamps (16 bytes each: payload, GPU ns), in host memory */
    u64 ptsva, plast;     /* (their GPU address; the last record's semaphore value) */
    unsigned pslot;       /* (the next free one) */
    struct prof_rec *prec; /* (the launches they belong to) */
    int fd_ctl, fd_uvm, fd_uvm2, fd_dev, minor;
    u32 root, device, subdevice, virtmem, vaspace, usermode, group, ctxshare;
    u32 compute_class, gpfifo_class, dma_class, usermode_class;
    u32 sm_version, gpcs, tpc_per_gpc, sm_per_tpc, warps_per_sm;
    volatile u32 *mmio;
    nv_uuid uuid;
    u64 lmem_va, lmem_per_tpc, lmem_size, lmem_slm; /* local memory: lmem_slm bytes a thread */
    struct lane ln[NVRM_LANES]; /* compute channels: lane 0 the device's, the others non-blocking streams' (nvrm_set_lane) */
    struct lane *L;      /* the lane launches go to */
    int nln;             /* lanes made */
    struct chan dc;      /* copy */
    struct chan ac[2];   /* async copy engines, each a TSG of its own (host to device, device to host); h 0: none */
    int ac_tried;
    u32 hfifo; u64 fifova; u8 *fifocpu; u32 hnote; /* (the rings' memory: ac's after cc's and dc's) */
    u8 *qmd;             /* ring of QMD slots (host memory) */
    u64 qmdva;
    u32 qmdpos;
    u8 build[QMD_SLOT];  /* (QMDs are made in CPU memory and copied: the slots are write-combined VRAM, where a read
                            costs a PCIe round trip) */
    struct nvrm_graph *cap; /* being captured into, or 0 */
    int eager;           /* nvrm_set_eager */
    int qmdver;          /* 5 (Blackwell: V05_00), 3 (Ampere, Ada: V03_00) */
    u32 smc, smcexec;    /* MIG: the GPU instance's and compute instance's references (0: no MIG) */
    char mig[32];
    volatile u32 *note;  /* error notifier */
    int fault;
    u32 sms, pci_domain, pci_bus, pci_slot, buswidth, l2;
    u64 bar1;  /* the CPU's window on VRAM (BAR1), bytes: 256 MB without resizable BAR */
    int qhost; /* QMDs in host memory (NVRM_QMDHOST=1, or a BAR1 that refused even the small ring) */
    int smallbar; /* a BAR1 under 4 GB: the modules' code in VRAM the CPU does not map */
    u32 qring; /* the QMD ring's size */
    char name[128];
    char desc[256], drv[64];
};

#define GRAPH_CHUNK (512u * QMD_SLOT)
struct nvrm_graph {
    u8 *qmd;           /* its QMDs and bank-0 blocks (VRAM, the CPU's write-combined mapping), kept for every replay: */
    u64 qmdva;         /* the chunk being filled */
    u32 qpos, qcap;
    u64 chunk[4096];   /* (each chunk's address, for nvrm_graph_free) */
    int nchunk;
    u8 *sprev, sshadow[384]; /* (its chain while paused) */
    struct chan ch;    /* (only the command-buffer fields: its own commands, sent whole at each replay) */
    u32 vpos;          /* the dword of the semaphore value in them */
    u64 last;          /* the value its last replay releases */
    int n;             /* launches */
    /* copy-engine nodes (nvrm_graph_copy): each async copy engine's commands of the graph, sent with each replay. The
       compute commands release gsem[0] (after a wait for idle) before a copy; the engine acquires it, copies, releases
       gsem[2 + e]; the compute commands acquire that where the caller says (nvrm_graph_join: before the launch of a stream
       that waits for it) and at the graph's end. The words are host memory, zeroed by the
       host before each replay (the replay before is done then), so the values are the same each time: no patching */
    u32 *gsem;
    u64 gsemva;
    struct chan cb[2]; /* (command buffers only) */
    u32 cvpos[2];      /* (the dword of the engine's own semaphore value in cb[e], set at each replay) */
    u32 k0, kc[2], kj[2]; /* (the values released so far; the engines' the compute commands have acquired) */
    int ln0;              /* (launches since gsem[0]'s last release) */
};

struct nvrm_kernel {
    struct nvrm_kinfo info;
    u64 image_va;
    u8 *image;
    u64 prog_off, prog_size;
    u32 regs, shmem, slm, cb0size, barriers;
    u8 cb0init[QMD_SLOT - 512]; /* .nv.constant0's bytes, if any (the driver's part and the parameters are set at launch) */
    int ncb;
    struct { int idx; u64 off, size; } cb[8]; /* other constant banks in the image */
    char name[160]; /* (the profiler's: NVRM_PROF) */
};

struct nvrm_module {
    struct nvrm_dev *d;
    u64 va, size;        /* the image in VRAM */
    u8 *cpu;             /* (its CPU mapping) */
    struct cubin c;
    u64 *secoff;         /* each section's place in the image, ~0 if none */
    struct cu_sym *syms;
    int nsym;
    struct nvrm_kernel **k; /* by symbol, made at the first nvrm_module_kernel */
};

static int wait_sem(struct nvrm_dev *d, volatile u64 *s, u64 v, unsigned ms);
static void sem_acquire(struct chan *c, u64 va, u64 v, int wide, int sw);
/* the process's one RM client and UVM address space, which every device opened shares */
static struct {
    int refs, fd_ctl, fd_uvm, fd_uvm2;
    unsigned root;
    char drv[64];
    int major, minor; /* the kernel driver's version (drv: "595.99.02") */
} client;
/* the kernel drivers whose RM / UVM interface nvrm knows (open-gpu-kernel-modules 580.65.06 .. 621.73.04, compared
   field by field with 595.99.02): what differs is keyed on the major version - the channel's parameters (610 on), UVM_FREE
   (580: base, length), GR_GET_SM_TO_GPC_TPC_MAPPINGS (610 on: 512 SMs), GPU_GET_NAME_STRING (580, 590: a unicode
   union). Another version: nvrm_ident fails, saying so, and mcuda takes libcuda (NVRM_ANY_DRIVER=1: try it anyway) */
enum { NVRM_DRV_MIN = 580, NVRM_DRV_MAX = 621 };
static int lmem_grow(struct nvrm_dev *d, u64 slm);
/* The TPCs local memory is kept for: the live ones (the SM map's SMs over the SMs a TPC), as NVIDIA's driver keeps it.
   Measured on an RTX 5060 Ti (36 SMs, 18 TPCs live; vast job 1306), the memory a frame's growth took:
   - libcuda: 16 KB frame +679.5 MB, 46 KB frame +1698.7 MB;
   - nvrm, live TPCs: +679.5 and +1698.8 MB, the same to the MB;
   - nvrm, the chip's design (GR_GET_INFO's litter GPCs times TPCs a GPC: 96 TPCs): 5.3x as much. A 4 KB frame took
     1208 MB against 227 MB. A 46 KB frame would take 13.9 GB, refused on a 16 GB card (mega2's train, a tuned schedule,
     nwc 7820529).
   The first-kept 1 KB stack shrinks with it, about 300 -> 57 MB a process.
   Each thread of 8 waves of full occupancy filled its 4, 16 and 46 KB frame and read it back with no mismatch, and
   nwc's mx/conv tests and mega2's train ran the same. NVRM_LMEM_LIVE=0: the chip's design, as before */
static u64 lmem_tpcs(const struct nvrm_dev *d)
{
    static int live = -1;
    if (live < 0)
        live = !getenv("NVRM_LMEM_LIVE") || atoi(getenv("NVRM_LMEM_LIVE")) != 0;
    if (live && d->sms > 0 && d->sm_per_tpc > 0)
        return ((u64)d->sms + d->sm_per_tpc - 1) / d->sm_per_tpc;
    return (u64)d->tpc_per_gpc * d->gpcs;
}
static void cc_setup(struct nvrm_dev *d, struct chan *c);
struct nvrm_graph *nvrm_graph_pause(struct nvrm_dev *d);
static int graph_join(struct nvrm_dev *d, struct nvrm_graph *g, int mask);
void nvrm_graph_resume(struct nvrm_dev *d, struct nvrm_graph *g);
int nvrm_sync(struct nvrm_dev *d);
static char *why_buf;
static int fail(const char *fmt, ...)
{
    va_list ap;
    if (why_buf) {
        va_start(ap, fmt);
        vsnprintf(why_buf, 256, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static int nv_ioctl(int fd, u32 nr, void *arg, u32 size)
{
    int r;
    do
        r = ioctl(fd, NV_IOWR(nr, size), arg);
    while (r < 0 && errno == EINTR);
    return r;
}

static u32 rm_alloc(struct nvrm_dev *d, u32 parent, u32 cls, void *params, u32 psize)
{
    NVOS21 a;
    memset(&a, 0, sizeof a);
    a.hRoot = d->root;
    a.hObjectParent = parent;
    a.hClass = cls;
    a.pAllocParms = (u64)(size_t)params;
    a.paramsSize = psize;
    if (nv_ioctl(d->fd_ctl, NV_ESC_RM_ALLOC, &a, sizeof a) < 0 || a.status) {
        fail("rm_alloc class 0x%x (params %u bytes): status 0x%x errno %d", cls, psize, a.status, errno);
        return 0;
    }
    return a.hObjectNew;
}

static int rm_control(struct nvrm_dev *d, u32 obj, u32 cmd, void *params, u32 psize)
{
    NVOS54 c;
    memset(&c, 0, sizeof c);
    c.hClient = d->root;
    c.hObject = obj;
    c.cmd = cmd;
    c.params = (u64)(size_t)params;
    c.paramsSize = psize;
    if (nv_ioctl(d->fd_ctl, NV_ESC_RM_CONTROL, &c, sizeof c) < 0 || c.status)
        return fail("rm_control 0x%x on 0x%x: status 0x%x errno %d", cmd, obj, c.status, errno);
    return 0;
}

static int uvm(struct nvrm_dev *d, int fd, unsigned long cmd, void *p, u32 *status)
{
    int r;
    do
        r = ioctl(fd, cmd, p);
    while (r < 0 && errno == EINTR);
    if (r < 0 || *status)
        return fail("uvm ioctl %lu: ret %d errno %d status 0x%x", cmd, r, errno, *status);
    return 0;
}

static int gpu_fd(struct nvrm_dev *d)
{
    char p[32];
    int fd, ctl;
    snprintf(p, sizeof p, "/dev/nvidia%d", d->minor);
    fd = open(p, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return fail("%s: %s", p, strerror(errno));
    ctl = d->fd_ctl;
    if (nv_ioctl(fd, NV_ESC_REGISTER_FD, &ctl, sizeof ctl) < 0) {
        close(fd);
        return fail("register fd: %s", strerror(errno));
    }
    return fd;
}

/* the CPU mapping of memory object h at va (or anywhere when va is 0): through a new fd of the device (or of
   nvidiactl for system memory), which the RM ties the mapping to */
static void *cpu_map(struct nvrm_dev *d, u32 h, u64 size, u64 va, u32 flags, int sys)
{
    NVOS33_FD m;
    void *p;
    int fd = sys ? open("/dev/nvidiactl", O_RDWR | O_CLOEXEC) : gpu_fd(d);
    if (fd < 0)
        return 0;
    memset(&m, 0, sizeof m);
    m.p.hClient = d->root;
    m.p.hDevice = d->device;
    m.p.hMemory = h;
    m.p.length = size;
    m.p.flags = flags;
    m.fd = fd;
    if (nv_ioctl(d->fd_ctl, NV_ESC_RM_MAP_MEMORY, &m, sizeof m) < 0 || m.p.status) {
        fail("map memory 0x%x: status 0x%x", h, m.p.status);
        close(fd);
        return 0;
    }
    p = mmap((void *)(size_t)va, size, PROT_READ | PROT_WRITE, MAP_SHARED | (va ? MAP_FIXED_NOREPLACE : 0), fd, 0);
    close(fd); /* (the mapping keeps what it needs) */
    if (p == MAP_FAILED || (va && (u64)(size_t)p != va)) {
        fail("mmap of 0x%x at 0x%llx: %s", h, va, strerror(errno));
        return 0;
    }
    return p;
}

/* the GPU mapping of memory object h at va in our VA space: an external range of UVM's, the RM's DMA mapping,
   and UVM's mapping of the allocation (as tinygrad does it) */
static u32 gpu_map_ps; /* (the GPU page size of the next mappings when not 0: NVOS46_FLAGS_PAGE_SIZE - alloc_h's pieces) */
static int gpu_map_r(struct nvrm_dev *d, u32 h, u64 size, u64 va, int range)
{
    UVM_CREATE_EXTERNAL_RANGE_PARAMS r;
    NVOS46 m;
    static UVM_MAP_EXTERNAL_ALLOCATION_PARAMS x;
    memset(&r, 0, sizeof r);
    r.base = va;
    r.length = size;
    if (range && uvm(d, d->fd_uvm, UVM_CREATE_EXTERNAL_RANGE, &r, &r.rmStatus))
        return -1;
    memset(&m, 0, sizeof m);
    m.hClient = d->root;
    m.hDevice = d->device;
    m.hDma = d->virtmem;
    m.hMemory = h;
    m.length = size;
    {
        /* GPU page size of the mapping: 4 KB (tinygrad) or, where the size and placement allow, 2 MB (fewer TLB misses
           where the GPU walks a ring of QMDs); NVRM_GPUPAGE=n forces NVOS46_FLAGS_PAGE_SIZE n */
        static int pg = -2;
        u32 ps = 1; /* 4KB */
        if (pg == -2)
            pg = getenv("NVRM_GPUPAGE") ? atoi(getenv("NVRM_GPUPAGE")) : -1;
        if (pg >= 0)
            ps = (u32)pg;
        else if (gpu_map_ps)
            ps = gpu_map_ps;
        else if (!(size & ((2u << 20) - 1)) && !(va & ((2u << 20) - 1)))
            ps = 4; /* HUGE */
        m.flags = (ps << 8) | (1u << 4) /* CACHE_SNOOP_ENABLE */ | (1u << 15) /* DMA_OFFSET_FIXED */;
    }
    m.dmaOffset = va;
    if (nv_ioctl(d->fd_ctl, NV_ESC_RM_MAP_MEMORY_DMA, &m, sizeof m) < 0 || m.status || m.dmaOffset != va)
        return fail("map dma 0x%x at 0x%llx: status 0x%x got 0x%llx", h, va, m.status, m.dmaOffset);
    memset(&x, 0, sizeof x);
    x.base = va;
    x.length = size;
    x.perGpuAttributes[0].gpuUuid = d->uuid;
    x.perGpuAttributes[0].gpuMappingType = 1; /* UvmGpuMappingTypeReadWriteAtomic */
    x.gpuAttributesCount = 1;
    x.rmCtrlFd = d->fd_ctl;
    x.hClient = d->root;
    x.hMemory = h;
    return uvm(d, d->fd_uvm, UVM_MAP_EXTERNAL_ALLOCATION, &x, &x.rmStatus);
}

static int gpu_map(struct nvrm_dev *d, u32 h, u64 size, u64 va) { return gpu_map_r(d, h, size, va, 1); }

/* A process's GPU addresses, in three regions: low (QMDs, constant banks, the channels, host memory: under 1 TB, where
   the 32-bit QMD pointers (address >> 8) reach), code (module images) and high (device memory). Each starts at a random
   2 MB step, per process: with every process at the same layout, two nvrm processes timesliced on one GPU had different
   code at the same address, and a chain of launches resumed after the other's timeslice ran the other's instructions from
   the SM's instruction cache (testmodes -j 8: 20-41 tests a mode with the channel stopped, error 0xd, Xid 13 "Illegal
   Instruction Encoding"; none at -j 1, none beside libcuda). NVRM_VARAND=0: the fixed layout (debugging). */
enum { VA_LOW, VA_HIGH, VA_CODE };
static int va_code; /* (set around a module image's nvrm_alloc) */
static u64 va_rand(void)
{
    u64 x = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    struct timespec ts;
    if (fd >= 0) {
        if (read(fd, &x, sizeof x) != (ssize_t)sizeof x)
            x = 0;
        close(fd);
    }
    clock_gettime(CLOCK_MONOTONIC, &ts);
    x ^= (u64)getpid() * 0x9e3779b97f4a7c15ull ^ (u64)ts.tv_nsec;
    x ^= x >> 31, x *= 0xbf58476d1ce4e5b9ull, x ^= x >> 29; /* (splitmix's finaliser) */
    return x;
}
static u64 va_take(struct nvrm_dev *d, u64 size, u64 align, int region)
{
    /* (one address space for the process: the devices' allocations must not meet, each is the CPU's address too; all
       of them below the shared and local windows, 0x7293.. 0x7294..) */
    static u64 next[3];
    u64 *n = &next[region], v;
    (void)d;
    if (!next[0]) {
        const char *e = getenv("NVRM_VARAND");
        u64 r = e && !atoi(e) ? 0 : va_rand();
        next[VA_LOW] = 0x1000000000ull + ((r & 0x1ffff) << 21);           /* 64 GB + up to 256 GB */
        next[VA_CODE] = 0x20000000000ull + (((r >> 17) & 0x7fffff) << 21); /* 2 TB + up to 16 TB */
        next[VA_HIGH] = 0x140000000000ull + ((r >> 40) << 21);             /* 20 TB + up to 32 TB */
    }
    v = (*n + align - 1) & ~(align - 1);
    *n = v + size;
    return v;
}

/* the processes with memory on the GPU and how much, "pid MiB, ..." into out (GPU_GET_PIDS / GPU_GET_PID_INFO, as mcuda-smi
   -p): said with a refusal of device memory, so the one that filled the card is named */
static void gpu_holders(struct nvrm_dev *d, char *out, size_t cap)
{
    if (d->own) { /* (one process, or those that the card's server knows) */
        struct own_holder h[64];
        int n = own_holders(d->own, h, 64);
        size_t o = 0;
        out[0] = 0;
        for (int i = 0; i < n && o + 40 < cap; i++)
            o += (size_t)snprintf(out + o, cap - o, "%s%u %llu MiB", i ? ", " : "", h[i].pid, h[i].bytes >> 20);
        return;
    }
    static struct { u32 idType, id, count; u32 pid[950]; } pp;
    static struct {
        u32 n;
        struct {
            u32 pid, index, result;
            struct { u64 priv, sharedOwned, sharedDuped, pPriv, pSharedOwned, pSharedDuped; } mem __attribute__((aligned(8)));
            u32 ci, gi;
        } l[64] __attribute__((aligned(8)));
    } pi;
    size_t o = 0;
    u32 i, n;
    char *wsave = why_buf; /* (its own failures are not the caller's reason: in a container the query is refused) */
    out[0] = 0;
    why_buf = 0;
    memset(&pp, 0, sizeof pp);
    pp.idType = 0, pp.id = 0x2080; /* (the subdevice's class: every process with anything on it) */
    if (rm_control(d, d->subdevice, 0x2080018d, &pp, sizeof pp)) {
        why_buf = wsave;
        return;
    }
    n = pp.count < 64 ? pp.count : 64;
    memset(&pi, 0, sizeof pi);
    pi.n = n;
    for (i = 0; i < n; i++)
        pi.l[i].pid = pp.pid[i];
    if (n && rm_control(d, d->subdevice, 0x2080018e, &pi, sizeof pi)) {
        why_buf = wsave;
        return;
    }
    why_buf = wsave;
    for (i = 0; i < n && o + 32 < cap; i++)
        o += (size_t)snprintf(out + o, cap - o, "%s%u %llu MiB", i ? ", " : "", pi.l[i].pid,
                              (unsigned long long)((pi.l[i].result ? 0 : pi.l[i].mem.priv + pi.l[i].mem.sharedOwned) >> 20));
}

static u32 alloc_obj(struct nvrm_dev *d, u64 size, int sysmem, u64 page, int contig)
{
    NV_MEMORY_ALLOCATION_PARAMS p;
    memset(&p, 0, sizeof p);
    p.owner = d->root;
    p.type = sysmem ? 13 /* NOTIFIER */ : 0 /* IMAGE */;
    p.flags = 0x8000 /* MAP_NOT_REQUIRED */ | 0x100 /* ALIGNMENT_FORCE */ | 0x1 /* IGNORE_BANK_PLACEMENT */ |
              (sysmem ? 0 : 0x10000 /* PERSISTENT_VIDMEM */);
    p.attr = ((contig ? 2u : 3u) << 27) /* PHYSICALITY */ | (page > (64u << 10) ? 3u << 23 : page > 4096 ? 2u << 23 : 0) /* PAGE_SIZE_HUGE, _BIG */ |
             (sysmem ? 1u << 25 : 0) /* LOCATION_PCI */;
    p.attr2 = ((sysmem ? 2u : 1u) << 2) /* GPU_CACHEABLE */ | (page > (64u << 10) ? 1u << 20 : 0) /* HUGE_2MB */ | 1 /* PREFER_NO_ZBC */;
    p.format = 6;
    p.size = size;
    p.alignment = page;
    p.limit = size - 1;
    return rm_alloc(d, d->device, sysmem ? NV01_MEMORY_SYSTEM : NV1_MEMORY_USER, &p, sizeof p);
}

static u64 fixed_va; /* (nvrm_alloc_host_at) */

/* memory with its object handle (*h) */
/* Host memory goes to the GPU in pieces of at most this many bytes (NVRM_HOSTCHUNK, default 4 GB), each an OS descriptor of
   its own (consecutive handles) mapped at its place in one UVM range: one 46.8 GB descriptor's DMA mapping was refused
   (status 0x51, NO_MEMORY) where libcuda's cudaMallocHost of it worked (winding train untuned at NWC_VRAM=7936M) */
static u64 host_chunk(void)
{
    static u64 c;
    if (!c) {
        const char *e = getenv("NVRM_HOSTCHUNK");
        c = e && atoll(e) > 0 ? ((u64)atoll(e) + 4095) & ~4095ull : 4ull << 30;
    }
    return c;
}

static int alloc_quiet; /* (a refusal that will be retried: not said) */
static u32 piece_h[1024]; /* (a large host allocation's pieces: alloc_h to nvrm_alloc) */
static int npiece;
static u64 alloc_page(size_t size, int kind)
{
    if (kind == NVRM_HOST && !fixed_va && (u64)size > host_chunk())
        return 2u << 20; /* (a large one: the RM's system memory in 2 MB pages, in pieces - alloc_h) */
    /* (device memory: 2 MB pages from 8 MB, and from 2 MB where rounding up wastes no more than a quarter; 64 KB pages from
       64 KB. It was 4 KB under 8 MB: recon's 180 x 4800 complex FFT, 6.9 MB, read down its columns - a row apart, 38 KB -
       was 17.3 us a pass against libcuda's 15.2, the kernels the same. NVRM_VPAGE=0: as it was) */
    static int vp0 = -1;
    int vp;
    if (vp0 < 0)
        vp0 = !(getenv("NVRM_VPAGE") && !atoi(getenv("NVRM_VPAGE")));
    vp = vp0;
    if (kind == NVRM_HOST)
        return 4096;
    if (kind != NVRM_VRAM) /* (CPU-mapped: as it was) */
        vp = 0;
    if (size >= (8u << 20) || (vp && size >= (2u << 20) && ((((u64)size + (2u << 20) - 1) & ~((2ull << 20) - 1)) - size) * 4 <= size))
        return 2u << 20;
    return vp && size >= (64u << 10) ? 64u << 10 : 4096;
}

static struct own_mem *own_last; /* (what alloc_h made: to nvrm_alloc) */
static void *alloc_own(struct nvrm_dev *d, size_t size, int kind, u64 *va)
{
    static const int kinds[] = {GSP_VRAM, GSP_VRAM_SEEN, GSP_HOST};
    char w[256];
    u64 sz = gsp_mem_size(size), v = fixed_va && kind == NVRM_HOST ? fixed_va : /* (aligned for large pages) */
             va_take(d, sz, sz >= 2u << 20 ? 2u << 20 : 64u << 10, va_code ? VA_CODE : kind != NVRM_VRAM ? VA_LOW : VA_HIGH);
    *va = 0;
    if (!(own_last = own_alloc(d->own, kinds[kind], size, v, w)))
        return fail("%s", w), (void *)0;
    *va = v;
    return kind == NVRM_VRAM ? 0 : (void *)(size_t)v;
}
static void *alloc_h(struct nvrm_dev *d, size_t size, int kind, u64 *va, u32 *h, u32 mapflags)
{
    if (d->own)
        return *h = 0, alloc_own(d, size, kind, va);
    u64 page = alloc_page(size, kind);
    u64 sz = (size + page - 1) & ~(page - 1), v;
    void *cpu = 0;
    *va = 0;
    v = fixed_va && kind == NVRM_HOST ? fixed_va : va_take(d, sz, page, va_code ? VA_CODE : kind != NVRM_VRAM ? VA_LOW : VA_HIGH);
    static int host2m = -1; /* NVRM_HOST2M=0: large host memory of 4 KB pages only (the fallback, tested) */
    if (host2m < 0)
        host2m = !(getenv("NVRM_HOST2M") && !atoi(getenv("NVRM_HOST2M")));
    /* (up to 32 GB, NVRM_HOST2M_OVER: the process's own memory, below - the RM's memory took 0.6-2.7 s for 12 GB and its
       CPU mapping then faulted in at 76 s for 12 GB on a 9950X host, where libcuda took 1.7 s and the own memory 0.9) */
    static u64 h2over;
    if (!h2over)
        h2over = getenv("NVRM_HOST2M_OVER") && atoll(getenv("NVRM_HOST2M_OVER")) > 0 ? (u64)atoll(getenv("NVRM_HOST2M_OVER")) : 32ull << 30;
    if (kind == NVRM_HOST && !fixed_va && sz > host_chunk() && host2m && sz > h2over) {
        /* Over 4 GB: the RM's own system memory in 2 MB pages, in 1 GB pieces, CPU-mapped and GPU-mapped back to back in one
           UVM range. With 4 KB GPU pages the RM mapped about 34 GB of host memory a process and refused the rest (status
           0x51; OS descriptors or its own memory alike, in 1 or 4 GB pieces); with 2 MB pages 64 GB went (job 141). One
           46.8 GB object of 2 MB pages was refused too (status 0xffff): pieces. The handles: piece_h (nvrm_alloc keeps them). */
        /* (pieces of 1 GB, NVRM_HOSTPIECE: one of 4 or 8 GB of 2 MB pages was refused at its mapping, status 0xffff; 64 of
           1 GB went) */
        static u64 ch;
        if (!ch)
            ch = getenv("NVRM_HOSTPIECE") && atoll(getenv("NVRM_HOSTPIECE")) > 0 ? ((u64)atoll(getenv("NVRM_HOSTPIECE")) + (2u << 20) - 1) & ~((2ull << 20) - 1) : 1ull << 30;
        u64 off, mapped = 0, tail = sz;
        int ok = 1, n2m = 0, n64 = 0;
        /* (NVRM_XH2MFAIL=k, NVRM_XH64FAIL=k: from piece k on, that page size refused - the fallbacks, tested) */
        const int x2 = getenv("NVRM_XH2MFAIL") ? atoi(getenv("NVRM_XH2MFAIL")) : -1, x64 = getenv("NVRM_XH64FAIL") ? atoi(getenv("NVRM_XH64FAIL")) : -1;
        UVM_CREATE_EXTERNAL_RANGE_PARAMS r;
        memset(&r, 0, sizeof r);
        r.base = v, r.length = sz;
        if (uvm(d, d->fd_uvm, UVM_CREATE_EXTERNAL_RANGE, &r, &r.rmStatus))
            return 0;
        npiece = 0;
        for (off = 0; off < sz && ok; off += ch) {
            const u64 n = sz - off < ch ? sz - off : ch;
            u32 hh;
            /* (a piece of 2 MB pages refused - none free, on a host whose memory is fragmented: recon's 35.8 GB frame
               buffer on the desk - then of 64 KB pages, mapped so; neither: the rest is the process's own memory,
               below) */
            if (npiece == (int)(sizeof piece_h / sizeof *piece_h) - 64) {
                tail = off;
                break;
            }
            alloc_quiet++;
            hh = x2 >= 0 && npiece >= x2 ? 0 : alloc_obj(d, n, 1, page, 0);
            gpu_map_ps = 0;
            if (hh)
                n2m++;
            else if ((hh = x64 >= 0 && npiece >= x64 ? 0 : alloc_obj(d, n, 1, 64u << 10, 0)) != 0)
                gpu_map_ps = 2 /* BIG */, n64++;
            alloc_quiet--;
            if (!hh) {
                tail = off;
                break;
            }
            piece_h[npiece++] = hh;
            if (!cpu_map(d, hh, n, v + off, 0, 1)) {
                ok = 0;
                break;
            }
            mapped = off + n;
            if (gpu_map_r(d, hh, n, v + off, 0))
                ok = 0;
            gpu_map_ps = 0;
        }
        gpu_map_ps = 0;
        if (ok && tail < sz) {
            /* (the rest: the process's own memory, OS descriptors of 4 KB pages - the RM maps about 32 GB of those a
               process, so with the pieces above most of a large buffer is theirs) */
            static u32 next_t = 0xcd000000;
            const u64 tc = host_chunk();
            void *c = mmap((void *)(size_t)(v + tail), sz - tail, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (c == MAP_FAILED || (u64)(size_t)c != v + tail)
                ok = 0;
            else {
                madvise(c, sz - tail, MADV_DONTFORK);
                mapped = sz;
            }
            for (off = tail; off < sz && ok; off += tc) {
                const u64 n = sz - off < tc ? sz - off : tc;
                NVOS02_FD m;
                memset(&m, 0, sizeof m);
                m.p.hRoot = d->root;
                m.p.hObjectParent = d->device;
                m.p.hObjectNew = ++next_t;
                m.p.hClass = NV01_MEMORY_SYSTEM_OS_DESCRIPTOR;
                m.p.flags = (1u << 4) /* NONCONTIGUOUS */ | (1u << 12) /* COHERENCY_CACHED */ | (1u << 30) /* MAPPING_NO_MAP */;
                m.p.pMemory = v + off;
                m.p.limit = n - 1;
                m.fd = -1;
                if (nv_ioctl(d->fd_dev, NV_ESC_RM_ALLOC_MEMORY, &m, sizeof m) < 0 || m.p.status) {
                    fail("host memory descriptor of %llu bytes at +%llu: status 0x%x errno %d", (unsigned long long)n,
                         (unsigned long long)off, m.p.status, errno);
                    ok = 0;
                    break;
                }
                piece_h[npiece++] = m.p.hObjectNew;
                if (gpu_map_r(d, m.p.hObjectNew, n, v + off, 0))
                    ok = 0;
            }
        }
        if (getenv("NVRM_VERBOSE") || (ok && tail < sz && !getenv("NVRM_QUIET")))
            fprintf(stderr, "mcuda: nvrm: %llu MB of host memory: %d pieces of 2 MB pages, %d of 64 KB, %llu MB of 4 KB%s\n",
                    (unsigned long long)(sz >> 20), n2m, n64, (unsigned long long)((sz - tail) >> 20), ok ? "" : ": refused");
        if (ok) {
            *h = piece_h[0];
            *va = v;
            return (void *)(size_t)v;
        }
        /* (refused - the RM finds no 2 MB pages free on a host whose memory is fragmented: an 8.7 GB output stage of nwc's
           conv_wide_gpu on one 5060 Ti pod, status 0x51 - so undone, and made of 4 KB pages below: the 34 GB a process
           they are mapped for is plenty for most) */
        {
            u64 f[3] = {v, client.major < 590 ? sz : 0, 0};
            NVOS00 o;
            int k;
            ioctl(d->fd_uvm, 34 /* UVM_FREE */, f);
            if (mapped)
                munmap((void *)(size_t)v, mapped);
            for (k = 0; k < npiece; k++) {
                memset(&o, 0, sizeof o);
                o.hRoot = d->root, o.hObjectParent = d->device, o.hObjectOld = piece_h[k];
                nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
            }
            npiece = 0;
        }
    }
    if (kind == NVRM_HOST) {
        static u32 next_h = 0xcf000000; /* (the handle of an OS descriptor is the client's choice) */
        NVOS02_FD m;
        /* NVRM_HOSTMAP: 1 private (not shared memory: no fork's child gets it, MADV_DONTFORK), 2 transparent huge pages,
           4 populated at the mmap. Default 1: 12 GB pinned in 1.6 s (libcuda 1.65; shared 4 KB pages 2.0 s), a 5060 Ti
           on a 9950X host. 3 (huge pages) took 0.9 s there, but on a desk whose memory was full of page cache the kernel
           compacted for them: recon's processes 30-40 s longer each (nvab7) */
        static int hmap = -1;
        if (hmap < 0)
            hmap = getenv("NVRM_HOSTMAP") ? atoi(getenv("NVRM_HOSTMAP")) : 1;
        cpu = mmap((void *)(size_t)v, sz, PROT_READ | PROT_WRITE,
                   ((hmap & 1) ? MAP_PRIVATE : MAP_SHARED) | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | ((hmap & 4) && !(hmap & 2) ? MAP_POPULATE : 0), -1, 0);
        if (cpu == MAP_FAILED || (u64)(size_t)cpu != v) {
            fail("host mmap at 0x%llx: %s", v, strerror(errno));
            return 0;
        }
        if (hmap & 1)
            madvise(cpu, sz, MADV_DONTFORK);
        if ((hmap & 2) && sz >= (2u << 20)) {
            madvise(cpu, sz, MADV_HUGEPAGE);
            if (hmap & 4)
                madvise(cpu, sz, 23 /* MADV_POPULATE_WRITE */);
        }
        const u64 ch = host_chunk();
        u64 off;
        if (sz > ch) { /* (in pieces: one UVM range, each piece's descriptor mapped in it) */
            UVM_CREATE_EXTERNAL_RANGE_PARAMS r;
            memset(&r, 0, sizeof r);
            r.base = v, r.length = sz;
            if (uvm(d, d->fd_uvm, UVM_CREATE_EXTERNAL_RANGE, &r, &r.rmStatus)) {
                munmap(cpu, sz);
                return 0;
            }
        }
        for (off = 0; off < sz; off += ch) {
            const u64 n = sz - off < ch ? sz - off : ch;
            memset(&m, 0, sizeof m);
            m.p.hRoot = d->root;
            m.p.hObjectParent = d->device;
            m.p.hObjectNew = ++next_h;
            m.p.hClass = NV01_MEMORY_SYSTEM_OS_DESCRIPTOR;
            m.p.flags = (1u << 4) /* NONCONTIGUOUS */ | (1u << 12) /* COHERENCY_CACHED */ | (1u << 30) /* MAPPING_NO_MAP */;
            m.p.pMemory = v + off;
            m.p.limit = n - 1;
            m.fd = -1;
            if (nv_ioctl(d->fd_dev, NV_ESC_RM_ALLOC_MEMORY, &m, sizeof m) < 0 || m.p.status) {
                fail("host memory descriptor of %llu bytes at +%llu: status 0x%x errno %d", (unsigned long long)n,
                     (unsigned long long)off, m.p.status, errno);
                return 0;
            }
            if (!off)
                *h = m.p.hObjectNew;
            if (sz > ch && gpu_map_r(d, m.p.hObjectNew, n, v + off, 0)) {
                char t[256];
                snprintf(t, sizeof t, "%s", why_buf ? why_buf : "");
                fail("%s (the piece at +%llu MB of %llu MB)", t, (unsigned long long)(off >> 20), (unsigned long long)(sz >> 20));
                return 0;
            }
        }
        if (sz > ch) {
            *va = v;
            return cpu;
        }
    } else {
        static int vpieces = -1; /* NVRM_VRAM_PIECES=1: device memory over 4 GB always in pieces (the fallback, tested) */
        if (vpieces < 0)
            vpieces = getenv("NVRM_VRAM_PIECES") && atoi(getenv("NVRM_VRAM_PIECES"));
        if ((vpieces && kind == NVRM_VRAM && sz > (4ull << 30)) || !(*h = alloc_obj(d, sz, 0, page, mapflags != 0))) {
            /* (device memory over 4 GB in one object refused: the same in 1 GB pieces, back to back in one UVM range - an
               address range is all a caller needs to be one; nwc's mednext arena of 15.2 GB failed on some cards, and
               libcuda gave it) */
            if (kind == NVRM_VRAM && sz > (4ull << 30)) {
                const u64 ch = 1ull << 30;
                u64 off;
                int ok = 1, k;
                UVM_CREATE_EXTERNAL_RANGE_PARAMS r;
                memset(&r, 0, sizeof r);
                r.base = v, r.length = sz;
                if (uvm(d, d->fd_uvm, UVM_CREATE_EXTERNAL_RANGE, &r, &r.rmStatus))
                    return 0;
                npiece = 0;
                for (off = 0; off < sz && ok; off += ch) {
                    const u64 n = sz - off < ch ? sz - off : ch;
                    u32 hh = npiece < (int)(sizeof piece_h / sizeof *piece_h) ? alloc_obj(d, n, 0, page, 0) : 0;
                    if (!hh) {
                        ok = 0;
                        break;
                    }
                    piece_h[npiece++] = hh;
                    if (gpu_map_r(d, hh, n, v + off, 0))
                        ok = 0;
                }
                if (ok) {
                    *h = piece_h[0];
                    *va = v;
                    return 0; /* (device memory: no CPU mapping; *va says it is made) */
                }
                {
                    u64 f[3] = {v, client.major < 590 ? sz : 0, 0};
                    NVOS00 o;
                    ioctl(d->fd_uvm, 34 /* UVM_FREE */, f);
                    for (k = 0; k < npiece; k++) {
                        memset(&o, 0, sizeof o);
                        o.hRoot = d->root, o.hObjectParent = d->device, o.hObjectOld = piece_h[k];
                        nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
                    }
                    npiece = 0;
                }
            }
            return 0;
        }
        if (kind == NVRM_VRAM_MAPPED && !(cpu = cpu_map(d, *h, sz, v, mapflags, 0))) {
            NVOS00 o; /* (the VRAM back: the caller may take host memory instead) */
            memset(&o, 0, sizeof o);
            o.hRoot = d->root, o.hObjectParent = d->device, o.hObjectOld = *h;
            nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
            return 0;
        }
    }
    if (gpu_map(d, *h, sz, v)) {
        /* (the object goes with its refused mapping, or it is held for nothing: a failed allocation leaked its memory) */
        NVOS00 o;
        char t[256];
        snprintf(t, sizeof t, "%s", why_buf ? why_buf : "");
        if (cpu && kind != NVRM_HOST)
            munmap(cpu, sz);
        memset(&o, 0, sizeof o);
        o.hRoot = d->root, o.hObjectParent = d->device, o.hObjectOld = *h;
        nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
        if (kind == NVRM_HOST && cpu)
            munmap(cpu, sz);
        fail("%s", t);
        return 0;
    }
    *va = v;
    return cpu;
}

/* the allocations nvrm_alloc and nvrm_host_register made: what nvrm_free and nvrm_range look up */
struct alloc {
    u64 va, size;
    u32 h;
    int kind; /* NVRM_*, or 3: host memory registered (the caller's) */
    struct nvrm_dev *d;
    u32 *ph;  /* (host memory in pieces: their handles) */
    struct own_mem *own; /* (a card of our own's: own.h) */
    int nph;
};
static struct alloc *allocs;
static int nallocs, capallocs;

static void track(struct nvrm_dev *d, u64 va, u64 size, u32 h, int kind)
{
    if (nallocs == capallocs) {
        capallocs = capallocs ? 2 * capallocs : 256;
        allocs = realloc(allocs, capallocs * sizeof *allocs);
    }
    allocs[nallocs].va = va, allocs[nallocs].size = size, allocs[nallocs].h = h, allocs[nallocs].kind = kind;
    allocs[nallocs].d = d;
    allocs[nallocs].ph = 0, allocs[nallocs].nph = 0, allocs[nallocs].own = 0;
    nallocs++;
}

static int find_alloc(u64 p)
{
    int i, reg = -1;
    for (i = nallocs - 1; i >= 0; i--)
        if (p >= allocs[i].va && p < allocs[i].va + allocs[i].size) {
            if (allocs[i].kind != 3)
                return i; /* (the owner's, before another device's registration of the same) */
            if (reg < 0)
                reg = i;
        }
    return reg;
}

int nvrm_range(nvrm_u64 p, nvrm_u64 *base, nvrm_u64 *size, int *kind, struct nvrm_dev **d)
{
    int i = find_alloc(p);
    if (i < 0)
        return -1;
    if (base)
        *base = allocs[i].va;
    if (size)
        *size = allocs[i].size;
    if (kind)
        *kind = allocs[i].kind;
    if (d)
        *d = allocs[i].d;
    return 0;
}

int nvrm_start(struct nvrm_dev *d, char *why);
/* the device started, if it is not yet: its address space, channels, local memory and QMD ring are made at the first use
   that needs them, not at open - a process that only asks about the GPU (nwc's precompile workers: 27 of them at once
   in a cold run, each 290 MB for nothing, took a 10.5 GB arena's room) costs it nothing */
static int live(struct nvrm_dev *d)
{
    static char w[256];
    if (d->started)
        return 0;
    return nvrm_start(d, why_buf ? why_buf : w);
}

void *nvrm_alloc(struct nvrm_dev *d, size_t size, int kind, nvrm_u64 *va)
{
    if (live(d))
        return *va = 0, (void *)0;
    u32 h;
    char w[256] = "", *wsave = why_buf; /* (why a host allocation failed: said below) */
    npiece = 0;
    why_buf = w;
    void *p = alloc_h(d, size, kind, va, &h, kind == NVRM_VRAM_MAPPED ? 2u << 23 /* WRITECOMBINED */ : 0);
    why_buf = wsave;
    if (!*va && kind == NVRM_VRAM_MAPPED) { /* (BAR1 full - 256 MB shared by every process without resizable BAR -
                                               or VRAM: what the CPU writes and the GPU reads goes to host memory) */
        static int said;
        if (!said++)
            fprintf(stderr, "mcuda: nvrm: CPU-mapped VRAM refused (BAR1 %llu MB): modules and QMDs in host memory\n",
                    (unsigned long long)(d->bar1 >> 20));
        kind = NVRM_HOST;
        why_buf = w;
        p = alloc_h(d, size, kind, va, &h, 0);
        why_buf = wsave;
    }
    if (*va) {
        u64 page = alloc_page(size, kind);
        track(d, *va, (size + page - 1) & ~(page - 1), h, kind);
        if (d->own)
            allocs[nallocs - 1].own = own_last;
        if (npiece > 0) { /* (made of pieces: host memory over 4 GB, or device memory one object of which was refused) */
            allocs[nallocs - 1].ph = malloc(npiece * sizeof *piece_h);
            memcpy(allocs[nallocs - 1].ph, piece_h, npiece * sizeof *piece_h);
            allocs[nallocs - 1].nph = npiece;
        }
    } else if (kind == NVRM_HOST) /* (pinned host memory: the mmap or the RM's descriptor of it - its pages pinned) */
        fprintf(stderr, "mcuda: nvrm: %zu bytes of host memory refused: %s\n", size, w[0] ? w : "?");
    else if (!alloc_quiet) { /* (out of device memory: what this process holds, by kind) */
        u64 b[4] = {0}, tot = 0, fr = 0;
        int n[4] = {0}, i;
        for (i = 0; i < nallocs; i++)
            if (allocs[i].d == d && allocs[i].kind >= 0 && allocs[i].kind < 4)
                b[allocs[i].kind] += allocs[i].size, n[allocs[i].kind]++;
        nvrm_mem_info(d, &tot, &fr);
        char who[700];
        gpu_holders(d, who, sizeof who);
        fprintf(stderr, "mcuda: nvrm: %zu bytes of device memory%s refused: held %d device allocations (%.1f MB), %d mapped "
                "(modules, QMDs: %.1f MB), %d host (%.1f MB); the device: %.1f MB free of %.1f MB; its processes (pid, memory): %s\n", size,
                kind == NVRM_VRAM_MAPPED ? " (mapped)" : "", n[0], b[0] / 1e6, n[1], b[1] / 1e6, n[2], b[2] / 1e6, fr / 1e6, tot / 1e6,
                who[0] ? who : "?");
    }
    return p;
}

void *nvrm_alloc_host_at(struct nvrm_dev *d, nvrm_u64 va, size_t size)
{
    if (live(d))
        return 0;
    nvrm_u64 got;
    void *p;
    fixed_va = va;
    p = nvrm_alloc(d, size, NVRM_HOST, &got);
    fixed_va = 0;
    return p;
}

int nvrm_free(struct nvrm_dev *d, nvrm_u64 va)
{
    int i;
    for (i = nallocs - 1; i >= 0 && !(allocs[i].d == d && allocs[i].va == va); i--)
        ;
    u64 f[3]; /* UVM_FREE: {base, rmStatus}; 580: {base, length (the range's own), rmStatus} */
    NVOS00 o;
    if (i < 0 || allocs[i].va != va)
        return fail("free of 0x%llx: not an allocation", va);
    if (d->own) {
        char w[256];
        if (own_free(d->own, allocs[i].own, w))
            return fail("free of 0x%llx: %s", va, w);
        allocs[i] = allocs[--nallocs];
        return 0;
    }
    memset(f, 0, sizeof f);
    f[0] = va;
    if (client.major < 590)
        f[1] = allocs[i].size;
    ioctl(d->fd_uvm, 34 /* UVM_FREE */, f);
    if (allocs[i].kind != 3) {
        /* (host memory in pieces: their descriptors' consecutive handles) */
        u64 k, nch = allocs[i].nph ? (u64)allocs[i].nph : allocs[i].kind == NVRM_HOST ? (allocs[i].size + host_chunk() - 1) / host_chunk() : 1;
        for (k = 0; k < nch; k++) {
            memset(&o, 0, sizeof o);
            o.hRoot = d->root;
            o.hObjectParent = d->device;
            o.hObjectOld = allocs[i].nph ? allocs[i].ph[k] : allocs[i].h + (u32)k;
            nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
        }
        free(allocs[i].ph);
        if (allocs[i].kind != NVRM_VRAM)
            munmap((void *)(size_t)va, allocs[i].size);
    }
    allocs[i] = allocs[--nallocs];
    return 0;
}

/* the caller's host memory [p, p + size) (page-aligned outward), for the GPU at the same address */
int nvrm_host_register(struct nvrm_dev *d, void *p, size_t size)
{
    if (live(d))
        return -1;
    static u32 next_h = 0xce000000;
    u64 a = (u64)(size_t)p & ~4095ull, e = ((u64)(size_t)p + size + 4095) & ~4095ull;
    NVOS02_FD m;
    if (d->own) {
        char w[256];
        struct own_mem *o = own_lend(d->own, (void *)(size_t)a, e - a, w);
        if (!o)
            return fail("host register 0x%llx: %s", a, w);
        track(d, a, e - a, 0, 3);
        allocs[nallocs - 1].own = o;
        return 0;
    }
    memset(&m, 0, sizeof m);
    m.p.hRoot = d->root;
    m.p.hObjectParent = d->device;
    m.p.hObjectNew = ++next_h;
    m.p.hClass = NV01_MEMORY_SYSTEM_OS_DESCRIPTOR;
    m.p.flags = (1u << 4) | (1u << 12) | (1u << 30);
    m.p.pMemory = a;
    m.p.limit = e - a - 1;
    m.fd = -1;
    if (nv_ioctl(d->fd_dev, NV_ESC_RM_ALLOC_MEMORY, &m, sizeof m) < 0 || m.p.status)
        return fail("host register 0x%llx: status 0x%x errno %d", a, m.p.status, errno);
    {
        /* (memory another device sees already: its range is there, this GPU is mapped into it) */
        int i, there = 0;
        for (i = 0; i < nallocs; i++)
            there |= allocs[i].d != d && allocs[i].va == a && allocs[i].size == e - a;
        if (gpu_map_r(d, m.p.hObjectNew, e - a, a, !there)) {
            /* (refused - the RM maps about 34 GB of 4 KB-page host memory a process: the descriptor, which holds the pages
               pinned, and the range go, or a caller falling back to cudaMallocHost holds the memory twice) */
            u64 f[3] = {a, client.major < 590 ? e - a : 0, 0};
            NVOS00 o;
            char t[256];
            snprintf(t, sizeof t, "%s", why_buf ? why_buf : "");
            if (!there)
                ioctl(d->fd_uvm, 34 /* UVM_FREE */, f);
            memset(&o, 0, sizeof o);
            o.hRoot = d->root, o.hObjectParent = d->device, o.hObjectOld = m.p.hObjectNew;
            nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
            return fail("%s", t);
        }
    }
    track(d, a, e - a, m.p.hObjectNew, 3);
    return 0;
}

int nvrm_host_unregister(struct nvrm_dev *d, void *p)
{
    int i, j, there = 0;
    NVOS00 o;
    struct { u64 base; u32 rmStatus; } f;
    for (i = nallocs - 1; i >= 0; i--)
        if (allocs[i].d == d && (u64)(size_t)p >= allocs[i].va && (u64)(size_t)p < allocs[i].va + allocs[i].size)
            break;
    if (i < 0 || allocs[i].kind != 3)
        return fail("not registered");
    if (d->own)
        return nvrm_free(d, allocs[i].va);
    for (j = 0; j < nallocs; j++)
        there |= j != i && allocs[j].va == allocs[i].va;
    if (there) { /* (the others keep the range: this GPU leaves it) */
        struct { u64 base, length; nv_uuid gpu; u32 rmStatus; } u;
        memset(&u, 0, sizeof u);
        u.base = allocs[i].va, u.length = allocs[i].size, u.gpu = d->uuid;
        ioctl(d->fd_uvm, 66 /* UVM_UNMAP_EXTERNAL */, &u);
    } else {
        memset(&f, 0, sizeof f);
        f.base = allocs[i].va;
        ioctl(d->fd_uvm, 34, &f);
    }
    memset(&o, 0, sizeof o);
    o.hRoot = d->root;
    o.hObjectParent = d->device;
    o.hObjectOld = allocs[i].h;
    nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
    allocs[i] = allocs[--nallocs];
    return 0;
}

/* ---- command buffers ---- */
static void pb_put(struct chan *c, u32 w)
{
    c->pb[c->pbpos++] = w;
}
/* method header: incrementing, count data words for subchannel subc from method mthd */
static void mth(struct chan *c, int subc, u32 mthd, int count)
{
    pb_put(c, (2u << 28) | ((u32)count << 16) | ((u32)subc << 13) | (mthd >> 2));
}

static void sem_release_w(struct chan *c, u64 va, u64 v, int wfi)
{
    mth(c, 0, NVC56F_SEM_ADDR_LO, 5);
    pb_put(c, (u32)va);
    pb_put(c, (u32)(va >> 32));
    pb_put(c, (u32)v);
    pb_put(c, (u32)(v >> 32));
    pb_put(c, 1 /* RELEASE */ | (wfi ? 1u << 20 : 0) /* RELEASE_WFI */ | (1u << 24) /* PAYLOAD 64 bit */);
    mth(c, 0, NVC56F_NON_STALL_INTERRUPT, 1);
    pb_put(c, 0);
    c->relpos = c->pbpos;
}
static void sem_release(struct chan *c, u64 va, u64 v) { sem_release_w(c, va, v, 1); }

/* GPPut written, the doorbell: the ring and USERD are VRAM written through BAR1, the doorbell is BAR0's, and the GPU can
   take the doorbell before the BAR1 writes land. With the channel resident that did not show (the host looks at GPPut
   again); with another context on the GPU the channel was switched out, the doorbell brought it in with the old GPPut,
   and its work waited forever (winding train beside a second process: "not done", the semaphore one short; ink_hecate
   and plan_inplace at -j 2). A read of GPPut back first: the writes before it are done. */
static void ring_doorbell(struct nvrm_dev *d, struct chan *c)
{
    static int rb = -1; /* NVRM_DBRB=0 (measuring): no read back */
    if (rb < 0)
        rb = getenv("NVRM_DBRB") ? atoi(getenv("NVRM_DBRB")) : 1;
    __sync_synchronize(); /* (sfence: the write-combined stores out) */
    if (rb)
        (void)*c->gpput;  /* (and landed: a read through the same BAR waits for them) */
    __sync_synchronize();
    if (d->own)
        own_bell(d->own, c->token);
    else
        d->mmio[0x90 / 4] = c->token;
}

#define kick(d, c) kick_l(d, c, __LINE__)
static void kick_l(struct nvrm_dev *d, struct chan *c, int line)
{
    u64 va = c->pbva + 4ull * c->pbstart, len = c->pbpos - c->pbstart;
    if (!len)
        return;
    if (c->put >= GPFIFO_ENTRIES - 2) /* (the ring is full: wait for the GPU to be done with the oldest entry) */
        wait_sem(d, c->sem, c->entval[(c->put - (GPFIFO_ENTRIES - 2)) % GPFIFO_ENTRIES], 600000);
    c->entval[c->put % GPFIFO_ENTRIES] = c->value + (c->relpos != c->pbpos);
    c->kh[c->put % 16].put = c->put, c->kh[c->put % 16].line = (u32)line, c->kh[c->put % 16].val = c->value,
    c->kh[c->put % 16].ev = c->entval[c->put % GPFIFO_ENTRIES];
    c->ring[c->put % GPFIFO_ENTRIES] = va | (len << 42) | (1ull << 41);
    c->put++;
    __sync_synchronize(); /* (the entry and the commands before GPPut; sfence for the write-combined ring) */
    *c->gpput = c->put % GPFIFO_ENTRIES;
    ring_doorbell(d, c);
    c->pbstart = c->pbpos;
}

/* room for n more dwords in the command buffer; wraps (waiting for the GPU to be past the start) */
static void pb_room(struct nvrm_dev *d, struct chan *c, u32 n)
{
    if (c->pbpos + n < PB_SIZE / 4)
        return;
    /* (simple: wait for all of this channel's work, then restart at 0) */
    kick(d, c);
    c->value++;
    sem_release(c, c->semva, c->value); /* (fits: the limit keeps slack) */
    kick(d, c);
    wait_sem(d, c->sem, c->value, 600000);
    c->pbpos = c->pbstart = 0;
    /* (the launches before are sent and done: the next is not chained to the last of them - dependent-QMD words
       written into a QMD the GPU has finished would never schedule it) */
    for (int i = 0; i < d->nln; i++)
        if (c == &d->ln[i].c)
            d->ln[i].prev_qmd = 0;
}

/* a channel's parameters as the driver of that major version takes them, into out (sizeof *p + 8 bytes): their size.
   610 on: hHandleVASpace (0) at 32, hUserdMemory at 36, userdOffset and the rest 8 bytes on */
static u32 chan_params(const NV_CHANNEL_ALLOC *p, int major, u8 *out)
{
    memset(out, 0, sizeof *p + 8);
    if (major < 610) {
        memcpy(out, p, sizeof *p);
        return sizeof *p;
    }
    memcpy(out, p, 32);
    memcpy(out + 36, p->hUserdMemory, sizeof p->hUserdMemory);
    memcpy(out + 72, (const u8 *)p + 64, sizeof *p - 64);
    return sizeof *p + 8;
}

static int chan_new_in(struct nvrm_dev *d, struct chan *c, u32 gpfifo_h, u64 gpfifo_va, u8 *gpfifo_cpu, u64 off,
                       u32 notifier, u32 engine_cls, u32 group, u32 ctxshare, u32 vas);
/* an error notifier of a channel's own (which channel the GPU stopped, and why): its handle, *cpu its mapping; 0 none */
static u32 note_new(struct nvrm_dev *d, volatile u32 **cpu)
{
    u32 h = alloc_obj(d, 1u << 20, 1, 4096, 0);
    u64 va;
    *cpu = 0;
    if (!h)
        return 0;
    va = va_take(d, 1u << 20, 4096, VA_LOW);
    if (gpu_map(d, h, 1u << 20, va) || !(*cpu = cpu_map(d, h, 1u << 20, va, 0, 1)))
        return *cpu = 0, 0;
    return h;
}
static int chan_new(struct nvrm_dev *d, struct chan *c, u32 gpfifo_h, u64 gpfifo_va, u8 *gpfifo_cpu, u64 off,
                    u32 notifier, u32 engine_cls)
{
    return chan_new_in(d, c, gpfifo_h, gpfifo_va, gpfifo_cpu, off, notifier, engine_cls, d->group, d->ctxshare, 0);
}
/* a compute channel's preemption modes (GR_GET_CTXSW_MODES) said under NVRM_VERBOSE; NVRM_PREEMPT=0|1|2 sets the
   compute mode (WFI, CTA, CILP; GR_SET_CTXSW_PREEMPTION_MODE) */
static void preempt_cfg(struct nvrm_dev *d, u32 hch, int after)
{
    const char *e = getenv("NVRM_PREEMPT");
    char save[256], mine[256] = "", *wb = why_buf;
    if (why_buf)
        snprintf(save, sizeof save, "%s", why_buf);
    why_buf = mine;
    if (e && *e && after != 2) {
        struct { u32 flags, hch, gfxp, cilp, rflags, rpad; u64 route; } sp;
        memset(&sp, 0, sizeof sp);
        sp.flags = 1 /* CILP_SET */, sp.hch = hch, sp.cilp = (u32)atoi(e);
        if (rm_control(d, d->subdevice, 0x20801210 /* GR_SET_CTXSW_PREEMPTION_MODE */, &sp, sizeof sp))
            fprintf(stderr, "nvrm: compute preemption mode %u refused (%s the object): %s\n", sp.cilp, after ? "after" : "before", mine);
        else if (getenv("NVRM_VERBOSE"))
            fprintf(stderr, "nvrm: compute preemption mode %u set (%s the object)\n", sp.cilp, after ? "after" : "before");
    }
    if (after && getenv("NVRM_VERBOSE")) {
        struct { u32 hch, zcull, pm, smpc, cilp, gfxp; } gm;
        memset(&gm, 0, sizeof gm);
        gm.hch = hch;
        if (rm_control(d, d->subdevice, 0x20801235 /* GR_GET_CTXSW_MODES */, &gm, sizeof gm))
            fprintf(stderr, "nvrm: channel 0x%x: ctxsw modes: %s\n", hch, mine);
        else
            fprintf(stderr, "nvrm: channel 0x%x: compute preemption %u (0 WFI 1 CTA 2 CILP), gfx %u\n", hch, gm.cilp, gm.gfxp);
    }
    why_buf = wb;
    if (why_buf)
        snprintf(why_buf, 256, "%s", save);
}

static int chan_new_in(struct nvrm_dev *d, struct chan *c, u32 gpfifo_h, u64 gpfifo_va, u8 *gpfifo_cpu, u64 off,
                       u32 notifier, u32 engine_cls, u32 group, u32 ctxshare, u32 vas)
{
    NV_CHANNEL_ALLOC p;
    u8 pk[sizeof p + 8];
    u32 pn;
    u32 tok[1];
    UVM_REGISTER_CHANNEL_PARAMS rc;
    u32 hpb;
    memset(&p, 0, sizeof p);
    p.hObjectError = notifier;
    p.hObjectBuffer = gpfifo_h;
    p.gpFifoOffset = gpfifo_va + off;
    p.gpFifoEntries = GPFIFO_ENTRIES;
    p.hContextShare = ctxshare;
    p.hVASpace = vas;
    p.hUserdMemory[0] = gpfifo_h;
    p.userdOffset[0] = off + GPFIFO_ENTRIES * 8;
    pn = chan_params(&p, client.major, pk);
    if (!(c->h = rm_alloc(d, group, d->gpfifo_class, pk, pn)))
        return -1;
    if (engine_cls == d->compute_class && !getenv("NVRM_PREEMPT_AT"))
        preempt_cfg(d, c->h, 0);
    if (!rm_alloc(d, c->h, engine_cls, 0, 0)) {
        NVOS00 o; /* (a channel without its engine's object would keep the group from being scheduled) */
        memset(&o, 0, sizeof o);
        o.hRoot = d->root, o.hObjectParent = group, o.hObjectOld = c->h;
        nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
        return -1;
    }
    if (engine_cls == d->compute_class)
        preempt_cfg(d, c->h, getenv("NVRM_PREEMPT_AT") ? 1 : 2);
    tok[0] = 0xffffffff;
    if (rm_control(d, c->h, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, tok, sizeof tok))
        return -1;
    c->token = tok[0];
    memset(&rc, 0, sizeof rc);
    rc.gpuUuid = d->uuid;
    rc.rmCtrlFd = d->fd_ctl;
    rc.hClient = d->root;
    rc.hChannel = c->h;
    rc.base = va_take(d, 0x4000000, 4096, VA_LOW);
    rc.length = 0x4000000;
    if (uvm(d, d->fd_uvm, UVM_REGISTER_CHANNEL, &rc, &rc.rmStatus))
        return -1;
    c->ring = (volatile u64 *)(gpfifo_cpu + off);
    c->gpput = (volatile u32 *)(gpfifo_cpu + off + GPFIFO_ENTRIES * 8 + 0x8c);
    c->gpget = (volatile u32 *)(gpfifo_cpu + off + GPFIFO_ENTRIES * 8 + 0x88);
    if (!(c->pb = alloc_h(d, PB_SIZE + 4096, NVRM_HOST, &c->pbva, &hpb, 0)))
        return -1;
    if (!(c->sem = alloc_h(d, 4096, NVRM_HOST, &c->semva, &hpb, 0)))
        return -1;
    return 0;
}

/* the same on a card of our own: what: GSP_KERNELS, GSP_COPIES, GSP_COPY0 + n. c->h: the engine, for own_stopped */
static int chan_own(struct nvrm_dev *d, struct chan *c, int what)
{
    struct gsp_ring r;
    char w[256];
    u32 h;
    if (own_ring(d->own, what, &r, w))
        return fail("%s", w);
    c->h = r.engine, c->token = r.token, c->ring = r.ring, c->gpput = r.put, c->gpget = r.put - 1;
    if (!(c->pb = alloc_h(d, PB_SIZE + 4096, NVRM_HOST, &c->pbva, &h, 0)) || !(c->sem = alloc_h(d, 4096, NVRM_HOST, &c->semva, &h, 0)))
        return -1;
    return 0;
}

static int query_gr(struct nvrm_dev *d)
{
    struct { u32 index, data; } info[5] = {{0xc, 0}, {0x14, 0}, {0x17, 0}, {0x20, 0}, {0xd, 0}};
    struct { u32 n, pad; u64 list; u32 rflags, rpad; u64 route; } p;
    memset(&p, 0, sizeof p);
    p.n = 5;
    p.list = (u64)(size_t)info;
    if (rm_control(d, d->subdevice, NV2080_CTRL_CMD_GR_GET_INFO, &p, sizeof p))
        return -1;
    d->sm_version = info[0].data;
    d->gpcs = info[1].data;
    d->tpc_per_gpc = info[2].data;
    d->sm_per_tpc = info[3].data;
    d->warps_per_sm = info[4].data;
    {
        /* (the map's SMs: 240 to 595, 512 from 610; the count, then a route, after it) */
        static u32 sm[2 * 512 + 6];
        const u32 maxsm = client.major >= 610 ? 512 : 240;
        memset(sm, 0, sizeof sm);
        if (!rm_control(d, d->subdevice, 0x2080120f /* GR_GET_SM_TO_GPC_TPC_MAPPINGS */, sm, (2 * maxsm + 6) * 4))
            d->sms = sm[2 * maxsm];
    }
    {
        struct { u32 n; u32 l[2 * 128]; } fb;
        memset(&fb, 0, sizeof fb);
        fb.n = 2;
        fb.l[0] = 0xb;  /* BUS_WIDTH */
        fb.l[2] = 0x1b; /* L2CACHE_SIZE */
        if (!rm_control(d, d->subdevice, 0x20801303 /* FB_GET_INFO_V2 */, &fb, sizeof fb))
            d->buswidth = fb.l[1], d->l2 = fb.l[3];
    }
    {
        struct { u32 flags; char name[128]; } nm; /* (580, 590: the name a union with 64 UTF-16 units) */
        memset(&nm, 0, sizeof nm);
        if (!rm_control(d, d->subdevice, 0x20800110 /* GPU_GET_NAME_STRING, ASCII */, &nm, client.major < 595 ? 132 : 68))
            memcpy(d->name, nm.name, 63);
    }
    return 0;
}

int nvrm_mem_info(struct nvrm_dev *d, nvrm_u64 *total, nvrm_u64 *free_)
{
    struct { u32 n; u32 l[2 * 128]; } fb;
    if (d->own)
        return own_left(d->own, total, free_), *total ? 0 : -1;
    memset(&fb, 0, sizeof fb);
    fb.n = 2;
    fb.l[0] = 0x9;  /* HEAP_SIZE (KiB): the usable part, as libcuda counts the total (TOTAL_RAM_SIZE, 0x8, has the reserved too) */
    fb.l[2] = 0x16; /* HEAP_FREE (KiB) */
    if (rm_control(d, d->subdevice, 0x20801303, &fb, sizeof fb))
        return -1;
    *total = (u64)fb.l[1] << 10;
    *free_ = (u64)fb.l[3] << 10;
    return 0;
}

/* the performance state the GPU is in: 0 for P0, 2 for P2 ..., -1 */
int nvrm_pstate(struct nvrm_dev *d)
{
    u32 ps = 0;
    int i;
    if (d->own)
        return own_pstate(d->own);
    if (rm_control(d, d->subdevice, 0x20802068 /* PERF_GET_CURRENT_PSTATE */, &ps, sizeof ps))
        return -1;
    for (i = 0; i < 16; i++)
        if (ps == 1u << i)
            return i;
    return -1;
}

int nvrm_props(struct nvrm_dev *d, int *sms, int *bus, int *devno, int *domain, int *buswidth, int *l2)
{
    *sms = (int)d->sms, *bus = (int)d->pci_bus, *devno = (int)d->pci_slot, *domain = (int)d->pci_domain;
    *buswidth = (int)d->buswidth, *l2 = (int)d->l2;
    return 0;
}

void nvrm_uuid(struct nvrm_dev *d, unsigned char uuid[16]) { memcpy(uuid, &d->uuid, 16); }
const char *nvrm_name(struct nvrm_dev *d) { return d->name; }

const char *nvrm_desc(struct nvrm_dev *d) { return d->desc; }

/* MIG: the GPU instance and compute instance this process may use, from the capability nodes it can open
   (/dev/nvidia-caps/nvidia-capN, as a container is given them) and where procfs says each one's minor is:
   /proc/driver/nvidia/capabilities/gpuG/mig/giS/access (S, the swizzle id) and .../giS/ciC/access (C). Subscribes
   the client to them (AMPERE_SMC_PARTITION_REF C637, AMPERE_SMC_EXEC_PARTITION_REF C638, each with the node's fd).
   Nothing when there are no such nodes. NVRM_MIG=0: not tried. */
static int minor_in(const char *path)
{
    char b[256];
    int fd = open(path, O_RDONLY | O_CLOEXEC), n, m = -1;
    char *p;
    if (fd < 0)
        return -1;
    n = (int)read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0)
        return -1;
    b[n] = 0;
    if ((p = strstr(b, "DeviceFileMinor:")))
        m = atoi(p + 16);
    return m;
}

static int mig_attach(struct nvrm_dev *d)
{
    const char *base = "/proc/driver/nvidia/capabilities";
    char path[512], node[64];
    DIR *g, *gi, *ci;
    struct dirent *e, *f, *h;
    int swz = -1, cid = -1, gmin = -1, cmin = -1, gfd, cfd;
    if (getenv("NVRM_MIG") && !atoi(getenv("NVRM_MIG")))
        return 0;
    if (!(g = opendir(base)))
        return 0;
    while ((e = readdir(g)) && swz < 0) {
        if (strncmp(e->d_name, "gpu", 3))
            continue;
        snprintf(path, sizeof path, "%s/%s/mig", base, e->d_name);
        if (!(gi = opendir(path)))
            continue;
        while ((f = readdir(gi)) && swz < 0) {
            int m;
            if (strncmp(f->d_name, "gi", 2))
                continue;
            snprintf(path, sizeof path, "%s/%s/mig/%s/access", base, e->d_name, f->d_name);
            m = minor_in(path);
            snprintf(node, sizeof node, "/dev/nvidia-caps/nvidia-cap%d", m);
            if (m < 0 || access(node, R_OK))
                continue;
            snprintf(path, sizeof path, "%s/%s/mig/%s", base, e->d_name, f->d_name);
            if (!(ci = opendir(path)))
                continue;
            while ((h = readdir(ci))) {
                char p2[600];
                int c;
                if (strncmp(h->d_name, "ci", 2))
                    continue;
                snprintf(p2, sizeof p2, "%s/%s/access", path, h->d_name);
                c = minor_in(p2);
                snprintf(node, sizeof node, "/dev/nvidia-caps/nvidia-cap%d", c);
                if (c >= 0 && !access(node, R_OK)) {
                    swz = atoi(f->d_name + 2), cid = atoi(h->d_name + 2), gmin = m, cmin = c;
                    break;
                }
            }
            closedir(ci);
        }
        closedir(gi);
    }
    closedir(g);
    if (swz < 0)
        return 0;
    snprintf(node, sizeof node, "/dev/nvidia-caps/nvidia-cap%d", gmin);
    if ((gfd = open(node, O_RDONLY | O_CLOEXEC)) < 0)
        return fail("%s: %s", node, strerror(errno));
    snprintf(node, sizeof node, "/dev/nvidia-caps/nvidia-cap%d", cmin);
    if ((cfd = open(node, O_RDONLY | O_CLOEXEC)) < 0)
        return fail("%s: %s", node, strerror(errno));
    {
        struct { u64 cap; u32 id, pad; } p;
        memset(&p, 0, sizeof p);
        p.cap = (u64)gfd, p.id = (u32)swz;
        if (!(d->smc = rm_alloc(d, d->subdevice, 0xc637, &p, sizeof p)))
            return -1;
        memset(&p, 0, sizeof p);
        p.cap = (u64)cfd, p.id = (u32)cid;
        if (!(d->smcexec = rm_alloc(d, d->smc, 0xc638, &p, sizeof p)))
            return -1;
    }
    close(gfd), close(cfd);
    snprintf(d->mig, sizeof d->mig, "MIG gi%d ci%d", swz, cid);
    return 0;
}

void nvrm_forget(void)
{
    /* (a child of fork: the parent's client, devices and allocations are not this process's; the address bump
       allocators go on, the parent's mappings are still here) */
    memset(&client, 0, sizeof client);
    nallocs = 0;
    own_forget();
}

int nvrm_count(void)
{
    static nv_card_info cards[64];
    char node[32];
    if (own_wanted())
        return own_count();
    int fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC), i, n = 0;
    if (fd < 0)
        return 0;
    memset(cards, 0, sizeof cards);
    if (nv_ioctl(fd, NV_ESC_CARD_INFO, cards, sizeof cards) < 0)
        n = 0;
    else
        for (i = 0; i < 64; i++) {
            snprintf(node, sizeof node, "/dev/nvidia%u", cards[i].minor_number);
            n += cards[i].valid && access(node, R_OK | W_OK) == 0;
        }
    close(fd);
    return n;
}

void nvrm_cc(struct nvrm_dev *d, int *major, int *minor)
{
    /* by the compute class: Ampere C6C0 8.0 (C7C0 8.6), Ada C9C0 8.9, Hopper CBC0 9.0, GB10x CDC0 10.0, GB20x CEC0 12.0 */
    switch (d->compute_class) {
    case 0xc6c0: *major = 8, *minor = 0; break;
    case 0xc7c0: *major = 8, *minor = 6; break;
    case 0xc9c0: *major = 8, *minor = 9; break;
    case 0xcbc0: *major = 9, *minor = 0; break;
    case 0xcdc0: *major = 10, *minor = 0; break;
    default: *major = 12, *minor = 0; break;
    }
}

int nvrm_mapped(struct nvrm_dev *d, nvrm_u64 p, nvrm_u64 n)
{
    int i;
    for (i = nallocs - 1; i >= 0; i--)
        if (allocs[i].d == d && p >= allocs[i].va && p + n <= allocs[i].va + allocs[i].size)
            return 1;
    return 0;
}

/* the loaded kernel driver's version from sysfs (or /proc/driver/nvidia/version), no RM client: 1 when nvrm knows it
   (580 to 621, or NVRM_ANY_DRIVER=1), else 0 and why (what a caller says when it takes libcuda instead) */
int nvrm_driver_ok(char *why, int n)
{
    char b[512] = "";
    int major = 0, minor = 0, k;
    const char *any = getenv("NVRM_ANY_DRIVER");
    if (own_wanted()) {
        if (own_count() > 0)
            return 1;
        if (why && n > 0)
            snprintf(why, n, "NVRM_GSP: vfio has no NVIDIA GPU");
        return 0;
    }
    FILE *f = fopen("/sys/module/nvidia/version", "r");
    if (f) {
        if (fgets(b, sizeof b, f))
            sscanf(b, "%d.%d", &major, &minor);
        fclose(f);
    }
    if (!major && (f = fopen("/proc/driver/nvidia/version", "r"))) {
        if (fgets(b, sizeof b, f)) /* "NVRM version: NVIDIA UNIX Open Kernel Module for x86_64  595.99.02  Release Build ..." */
            for (k = 0; b[k] && !major; k++) {
                int a, c;
                if (b[k] >= '0' && b[k] <= '9' && k && b[k - 1] == ' ' && sscanf(b + k, "%d.%d", &a, &c) == 2 && a >= 100)
                    major = a, minor = c;
            }
        fclose(f);
    }
    if (any && atoi(any))
        return 1;
    if (major >= NVRM_DRV_MIN && major <= NVRM_DRV_MAX)
        return 1;
    if (why && n > 0) {
        if (major)
            snprintf(why, n, "kernel driver %d.%02d: nvrm knows %d to %d", major, minor, NVRM_DRV_MIN, NVRM_DRV_MAX);
        else
            snprintf(why, n, "no NVIDIA kernel driver version (/sys/module/nvidia/version)");
    }
    return 0;
}

/* GPU ordinal identified: its client, device and subdevice, classes, the GR's shape, name and UUID, but no address space
   or channels (nvrm_start's): what the device's attributes and memory need, at a few RM calls. 0 or -1 (why). */
static int ident_own(struct nvrm_dev *d, int ordinal)
{
    struct own_card c;
    char w[256];
    if (!(d->own = own_open(ordinal, w)))
        return fail("GPU %d without the kernel's driver: %s", ordinal, w);
    own_card(d->own, &c);
    d->fd_ctl = d->fd_uvm = d->fd_uvm2 = d->fd_dev = d->minor = -1;
    d->compute_class = GSP_COMPUTE_B, d->gpfifo_class = GSP_GPFIFO_B, d->dma_class = GSP_COPY_B, d->qmdver = 5;
    d->sm_version = c.shape.sm_version, d->gpcs = c.shape.gpcs, d->tpc_per_gpc = c.shape.tpc_per_gpc, d->sm_per_tpc = c.shape.sm_per_tpc;
    d->warps_per_sm = c.shape.warps_per_sm, d->sms = c.shape.sms;
    d->pci_domain = c.domain, d->pci_bus = c.bus, d->pci_slot = c.dev, d->buswidth = c.bus_width, d->l2 = c.l2;
    d->bar1 = c.seen ? c.seen : 1;
    memcpy(d->uuid.uuid, c.uuid, 16);
    snprintf(d->name, sizeof d->name, "%s", c.name), snprintf(d->drv, sizeof d->drv, "%s", c.version);
    snprintf(d->desc, sizeof d->desc,
             "%s, sm_version 0x%x, %u GPCs x %u TPCs x %u SMs, %u warps/SM; compute 0x%x, gpfifo 0x%x, copy 0x%x; its firmware %s, started by nvrm",
             c.chip, d->sm_version, d->gpcs, d->tpc_per_gpc, d->sm_per_tpc, d->warps_per_sm, d->compute_class, d->gpfifo_class, d->dma_class, d->drv);
    return 0;
}

int nvrm_ident(int ordinal, struct nvrm_dev **out, char *why)
{
    static nv_card_info cards[64];
    struct nvrm_dev *d = calloc(1, sizeof *d);
    int i, n = 0, idx = -1;
    u32 *classes, ncls;
    why_buf = why;
    *out = 0;
    if (!d)
        return fail("out of memory");
    d->L = d->ln, d->nln = 1;
    if (own_wanted()) {
        if (ident_own(d, ordinal))
            return free(d), -1;
        *out = d;
        return 0;
    }
    if (client.refs) { /* (one client, one UVM address space for the process: every GPU's objects in it) */
        d->fd_ctl = client.fd_ctl, d->fd_uvm = client.fd_uvm, d->fd_uvm2 = client.fd_uvm2, d->root = client.root;
        snprintf(d->drv, sizeof d->drv, "%s", client.drv);
        goto cards;
    }
    if ((d->fd_ctl = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC)) < 0)
        return fail("/dev/nvidiactl: %s", strerror(errno));
    if ((d->fd_uvm = open("/dev/nvidia-uvm", O_RDWR | O_CLOEXEC)) < 0 || (d->fd_uvm2 = open("/dev/nvidia-uvm", O_RDWR | O_CLOEXEC)) < 0)
        return fail("/dev/nvidia-uvm: %s", strerror(errno));
    {
        NVOS21 a;
        memset(&a, 0, sizeof a);
        a.hClass = NV01_ROOT_CLIENT;
        if (nv_ioctl(d->fd_ctl, NV_ESC_RM_ALLOC, &a, sizeof a) < 0 || a.status)
            return fail("root client: status 0x%x errno %d", a.status, errno);
        d->root = a.hObjectNew;
    }
    {
        static struct { char drv[256], ver[256], branch[256], title[256]; u32 cl, ocl; } bv;
        if (!rm_control(d, d->root, NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION_V2, &bv, sizeof bv))
            snprintf(d->drv, sizeof d->drv, "%s", bv.drv);
        const char *any = getenv("NVRM_ANY_DRIVER");
        if (sscanf(d->drv, "%d.%d", &client.major, &client.minor) < 1)
            client.major = 0;
        if ((client.major < NVRM_DRV_MIN || client.major > NVRM_DRV_MAX) && !(any && atoi(any)))
            return fail("kernel driver %s: nvrm knows %d to %d (NVRM_ANY_DRIVER=1: try it anyway)", d->drv[0] ? d->drv : "of unknown version",
                            NVRM_DRV_MIN, NVRM_DRV_MAX);
    }
    {
        UVM_INITIALIZE_PARAMS u;
        UVM_MM_INITIALIZE_PARAMS m;
        memset(&u, 0, sizeof u);
        if (uvm(d, d->fd_uvm, UVM_INITIALIZE, &u, &u.rmStatus))
            return -1;
        memset(&m, 0, sizeof m);
        m.uvmFd = d->fd_uvm;
        ioctl(d->fd_uvm2, UVM_MM_INITIALIZE, &m); /* (fails as it does for libcuda: no matter) */
    }
    client.fd_ctl = d->fd_ctl, client.fd_uvm = d->fd_uvm, client.fd_uvm2 = d->fd_uvm2, client.root = d->root;
    snprintf(client.drv, sizeof client.drv, "%s", d->drv);
cards:
    client.refs++;
    memset(cards, 0, sizeof cards);
    if (nv_ioctl(d->fd_ctl, NV_ESC_CARD_INFO, cards, sizeof cards) < 0)
        return fail("card info: %s", strerror(errno));
    for (i = 0; i < 64; i++) {
        char node[32];
        /* (a container shows every card of the host here, but only its own /dev/nvidiaN nodes) */
        snprintf(node, sizeof node, "/dev/nvidia%u", cards[i].minor_number);
        if (cards[i].valid && access(node, R_OK | W_OK) == 0 && n++ == ordinal)
            idx = i;
    }
    if (idx < 0)
        return fail("no GPU %d (%d of them)", ordinal, n);
    d->minor = cards[idx].minor_number;
    d->pci_domain = cards[idx].pci.domain, d->pci_bus = cards[idx].pci.bus, d->pci_slot = cards[idx].pci.slot;
    d->bar1 = cards[idx].fb_size;
    if ((d->fd_dev = gpu_fd(d)) < 0)
        return -1;
    {
        u32 id[8];
        NV0080_ALLOC dp;
        NV2080_ALLOC sp;
        NV_MEMORY_VIRTUAL_ALLOC vp;
        memset(id, 0, sizeof id);
        id[0] = cards[idx].gpu_id;
        if (rm_control(d, d->root, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, id, sizeof id))
            return -1;
        memset(&dp, 0, sizeof dp);
        dp.deviceId = id[2];
        dp.hClientShare = d->root;
        dp.vaMode = 0; /* OPTIONAL_MULTIPLE_VASPACES */
        if (!(d->device = rm_alloc(d, d->root, NV01_DEVICE_0, &dp, sizeof dp)))
            return -1;
        memset(&sp, 0, sizeof sp);
        if (!(d->subdevice = rm_alloc(d, d->device, NV20_SUBDEVICE_0, &sp, sizeof sp)))
            return -1;
        if (mig_attach(d))
            return -1;
        if (getenv("NVRM_CUDALIMIT")) { /* (as libcuda: NV0080_CTRL_CMD_PERF_CUDA_LIMIT_SET_CONTROL, the P2 memory clock) */
            u8 on = (u8)atoi(getenv("NVRM_CUDALIMIT"));
            rm_control(d, d->device, 0x801909, &on, 1);
        }
        memset(&vp, 0, sizeof vp);
        vp.limit = 0x1ffffffffffffull;
        if (!(d->virtmem = rm_alloc(d, d->device, NV01_MEMORY_VIRTUAL, &vp, sizeof vp)))
            return -1;
    }
    {
        struct { u32 n, pad; u64 list; } cl;
        memset(&cl, 0, sizeof cl);
        if (rm_control(d, d->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &cl, sizeof cl))
            return -1;
        ncls = cl.n;
        classes = calloc(ncls, 4);
        cl.list = (u64)(size_t)classes;
        if (rm_control(d, d->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &cl, sizeof cl))
            return -1;
        for (i = 0; i < (int)ncls; i++) {
            u32 c = classes[i];
            /* compute: Ampere C6C0/C7C0, Ada C9C0, Hopper CBC0, Blackwell CDC0 (GB10x) / CEC0 (GB20x) */
            if ((c & 0xff) == 0xc0 && c >= 0xc6c0 && c > d->compute_class)
                d->compute_class = c;
            if ((c & 0xff) == 0x6f && c >= 0xc56f && c > d->gpfifo_class)
                d->gpfifo_class = c;
            if ((c & 0xff) == 0xb5 && c >= 0xc6b5 && c > d->dma_class)
                d->dma_class = c;
            if ((c == HOPPER_USERMODE_A || c == TURING_USERMODE_A) && c > d->usermode_class)
                d->usermode_class = c;
        }
        free(classes);
        if (!d->compute_class || !d->gpfifo_class || !d->dma_class || !d->usermode_class)
            return fail("no compute / gpfifo / copy / usermode class (an older GPU than Ampere?)");
        if (d->compute_class == 0xcbc0)
            return fail("Hopper (compute class 0xcbc0, QMD V04): not done yet");
        d->qmdver = d->compute_class >= 0xcdc0 ? 5 : 3;
    }
    if (!(d->usermode = rm_alloc(d, d->subdevice, d->usermode_class, 0, 0)))
        return -1;
    if (!(d->mmio = cpu_map(d, d->usermode, 0x10000, 0, 0, 0)))
        return -1;
    if (query_gr(d))
        return -1;
    {
        static struct { u32 index, flags, length; u8 data[256]; } gid;
        memset(&gid, 0, sizeof gid);
        gid.flags = 2; /* FORMAT_BINARY */
        gid.length = 16;
        if (rm_control(d, d->subdevice, NV2080_CTRL_CMD_GPU_GET_GID_INFO, &gid, sizeof gid))
            return -1;
        memcpy(d->uuid.uuid, gid.data, 16);
    }
    snprintf(d->desc, sizeof d->desc,
             "sm_version 0x%x, %u GPCs x %u TPCs x %u SMs, %u warps/SM; compute 0x%x, gpfifo 0x%x, copy 0x%x, usermode 0x%x; "
             "driver %s; /dev/nvidia%d%s%s",
             d->sm_version, d->gpcs, d->tpc_per_gpc, d->sm_per_tpc, d->warps_per_sm, d->compute_class, d->gpfifo_class,
             d->dma_class, d->usermode_class, d->drv, d->minor, d->mig[0] ? "; " : "", d->mig);
    *out = d;
    return 0;
}

/* The device started (nvrm_ident's): its address space, the channels, local memory, the QMD ring. 0 or -1 (why). */
int nvrm_start(struct nvrm_dev *d, char *why)
{
    if (d->started)
        return 0;
    d->started = 1; /* (before its own allocations, which would start it again) */
    why_buf = why;
    if (d->own) {
        char w[256];
        if (chan_own(d, &d->L->c, GSP_KERNELS) || chan_own(d, &d->dc, GSP_COPIES))
            return -1;
        if (own_run(d->own, w))
            return fail("%s", w);
        goto lmem;
    }
    {
        NV_VASPACE_ALLOC vp;
        UVM_REGISTER_GPU_PARAMS rg;
        UVM_REGISTER_GPU_VASPACE_PARAMS rv;
        memset(&vp, 0, sizeof vp);
        vp.vaBase = 0x1000;
        vp.vaSize = 0x1fffffb000000ull;
        vp.flags = (1u << 6) /* ENABLE_PAGE_FAULTING */ | (1u << 3) /* IS_EXTERNALLY_OWNED */;
        if (!(d->vaspace = rm_alloc(d, d->device, FERMI_VASPACE_A, &vp, sizeof vp)))
            return -1;
        memset(&rg, 0, sizeof rg);
        rg.gpu_uuid = d->uuid;
        rg.rmCtrlFd = -1;
        if (d->smc) { /* (UVM takes the partition from the client's reference; from now on the GPU is the instance's UUID) */
            struct { u8 uuid[16]; char str[41]; } mu;
            rg.rmCtrlFd = d->fd_ctl, rg.hClient = d->root, rg.hSmcPartRef = d->smc;
            memset(&mu, 0, sizeof mu);
            if (uvm(d, d->fd_uvm, UVM_REGISTER_GPU, &rg, &rg.rmStatus))
                return -1;
            if (rm_control(d, d->smc, 0xc63701aa /* NVC637_CTRL_CMD_GET_UUID */, &mu, sizeof mu))
                return -1;
            memcpy(d->uuid.uuid, mu.uuid, 16);
        } else if (uvm(d, d->fd_uvm, UVM_REGISTER_GPU, &rg, &rg.rmStatus))
            return -1;
        memset(&rv, 0, sizeof rv);
        rv.gpuUuid = d->uuid;
        rv.rmCtrlFd = d->fd_ctl;
        rv.hClient = d->root;
        rv.hVaSpace = d->vaspace;
        if (uvm(d, d->fd_uvm, UVM_REGISTER_GPU_VASPACE, &rv, &rv.rmStatus))
            return -1;
    }
    {
        NV_CHANNEL_GROUP_ALLOC gp;
        NV_CTXSHARE_ALLOC cp;
        u32 hfifo, hnote;
        u64 fifova, noteva;
        u8 *fifocpu;
        struct { u8 enable, skip_submit, skip_enable; } sch;
        memset(&gp, 0, sizeof gp);
        gp.engineType = 1; /* GRAPHICS */
        if (!(d->group = rm_alloc(d, d->device, KEPLER_CHANNEL_GROUP_A, &gp, sizeof gp)))
            return -1;
        memset(&cp, 0, sizeof cp);
        cp.hVASpace = d->vaspace;
        cp.flags = 1; /* SUBCONTEXT_ASYNC */
        if (!(d->ctxshare = rm_alloc(d, d->group, FERMI_CONTEXT_SHARE_A, &cp, sizeof cp)))
            return -1;
        /* the rings and USERD of both channels: 2 MB of VRAM, contiguous, the CPU's write-combined */
        if (!(fifocpu = alloc_h(d, 2u << 20, NVRM_VRAM_MAPPED, &fifova, &hfifo, 2u << 23)))
            return -1;
        if (!(hnote = alloc_obj(d, 1u << 20, 1, 4096, 0)))
            return -1;
        noteva = va_take(d, 1u << 20, 4096, VA_LOW);
        if (gpu_map(d, hnote, 1u << 20, noteva))
            return -1;
        d->note = cpu_map(d, hnote, 1u << 20, noteva, 0, 1); /* (none: faults are not seen, a wait times out) */
        if (chan_new(d, &d->L->c, hfifo, fifova, fifocpu, 0, hnote, d->compute_class))
            return -1;
        d->hfifo = hfifo, d->fifova = fifova, d->fifocpu = fifocpu, d->hnote = hnote;
        if (chan_new(d, &d->dc, hfifo, fifova, fifocpu, 0x10000, hnote, d->dma_class))
            memset(&d->dc, 0, sizeof d->dc); /* (none: a MIG compute instance has no copy engine of the graphics TSG's) */
        memset(&sch, 0, sizeof sch);
        sch.enable = 1;
        if (rm_control(d, d->group, NVA06C_CTRL_CMD_GPFIFO_SCHEDULE, &sch, sizeof sch))
            return -1;
        /* the TSG's timeslice beside other contexts: libcuda's 2048 us (RM's default is shorter: more context switches
           when another process shares the GPU); refused, the default stays (said only when NVRM_TIMESLICE_US asked) */
        {
            u64 us = getenv("NVRM_TIMESLICE_US") ? strtoull(getenv("NVRM_TIMESLICE_US"), 0, 0) : 2048;
            if (us && rm_control(d, d->group, NVA06C_CTRL_CMD_SET_TIMESLICE, &us, sizeof us) && getenv("NVRM_TIMESLICE_US"))
                fprintf(stderr, "mcuda: nvrm: the timeslice of %llu us refused (%s)\n", (unsigned long long)us, why_buf ? why_buf : "");
        }
    }
lmem:
    /* local memory (the stack): 0x400 bytes a thread for every warp the GPU holds */
    {
        u64 slm = 0x400;
        d->lmem_slm = slm;
        d->lmem_per_tpc = ((slm * 32 + 0x1ff) & ~0x1ffull) * d->warps_per_sm * d->sm_per_tpc;
        d->lmem_per_tpc = (d->lmem_per_tpc + 0x7fff) & ~0x7fffull;
        d->lmem_size = d->lmem_per_tpc * lmem_tpcs(d);
        /* (refused: the card can be full for a moment - a process that just ended, its memory not yet back, while the next
           ones start: nwc's mode suites, 8 tests at once, had 4 refused at start-up with 50 MB free in one gate - so wait
           for it, up to NVRM_OOM_WAIT_MS (15000), before the device fails to open) */
        {
            static long wait_ms = -1;
            long waited = 0;
            if (wait_ms < 0)
                wait_ms = getenv("NVRM_OOM_WAIT_MS") ? atol(getenv("NVRM_OOM_WAIT_MS")) : 15000;
            const long most = d->own && !own_shared(d->own) ? 0 : wait_ms; /* (0: nobody else is there who could give some back) */
            alloc_quiet = 1;
            while (!nvrm_alloc(d, d->lmem_size, NVRM_VRAM, &d->lmem_va) && !d->lmem_va) {
                if (waited == 0 && most) {
                    char who[700];
                    gpu_holders(d, who, sizeof who);
                    fprintf(stderr, "mcuda: nvrm: the device is full (its processes, pid and memory: %s); waiting up to %ld ms for its memory\n",
                            who[0] ? who : "?", most);
                }
                if (waited >= most) {
                    alloc_quiet = 0;
                    return fail("%llu bytes of device memory for local memory refused for %ld ms (the device full)",
                                (unsigned long long)d->lmem_size, waited);
                }
                usleep(200000), waited += 200;
            }
            alloc_quiet = 0;
        }
    }
    /* QMDs and constant banks in VRAM (written through the CPU's write-combined mapping): the GPU fetches a chained
       QMD after the previous one is done, and from host memory that is a PCIe round trip a launch (measured: 1.86
       against 0.67 us an empty kernel); NVRM_QMDHOST=1 puts them in host memory */
    /* (a BAR1 of 256 MB - a host without resizable BAR - is every process's CPU-mapped VRAM together: 64 MB of QMDs each
       left room for three processes, the fourth's map failing with status 0x51. There they go to host memory) */
    /* (So: on a small BAR1 the ring is a quarter, 16 MB (2048 launches in flight), still in VRAM - in host memory the
       chained launches were 4.1-4.4 us a kernel against libcuda's 2.6-3.0 and a graph's 3.4-3.7 against 0.7 (5060 Ti
       pods, 256 MB BAR1); in VRAM 2.2 and 0.8 - and host memory only where even that map is refused. The modules' code
       stays out of the small BAR1 (smallbar, below) */
    {
        const char *qh = getenv("NVRM_QMDHOST");
        d->smallbar = d->bar1 && d->bar1 < (4ull << 30);
        d->qring = d->smallbar ? QMD_RING / 4 : QMD_RING;
        d->qhost = qh && qh[0] && atoi(qh) != 0;
    }
    if (!d->qhost && !(d->qmd = nvrm_alloc(d, d->qring, NVRM_VRAM_MAPPED, &d->qmdva)))
        d->qhost = 1; /* (the map refused: host memory) */
    if (d->qhost && !(d->qmd = nvrm_alloc(d, d->qring, NVRM_HOST, &d->qmdva)))
        return -1;
    {
        struct chan *c = &d->L->c;
        cc_setup(d, c);
        c->value++;
        sem_release(c, c->semva, c->value);
        kick(d, c);
        if (d->dc.sem) {
            mth(&d->dc, SUBC_COPY, NVC6C0_SET_OBJECT, 1);
            pb_put(&d->dc, d->dma_class);
            d->dc.value++;
            sem_release(&d->dc, d->dc.semva, d->dc.value);
            kick(d, &d->dc);
        }
        if (nvrm_wait(d, d->L->c.value, 2000) || (d->dc.sem && nvrm_copy_wait(d, d->dc.value, 2000)))
            return fail("the channels' set-up did not complete (compute sem %llu copy sem %llu)", *d->L->c.sem, *d->dc.sem);
    }
    return 0;
}

/* a compute channel's state: the class, its windows and local memory, exceptions */
static void cc_setup(struct nvrm_dev *d, struct chan *c)
{
    {
        mth(c, SUBC_COMPUTE, NVC6C0_SET_OBJECT, 1);
        pb_put(c, d->compute_class);
        mth(c, SUBC_COMPUTE, NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI, 1); /* (nothing of another context's at our addresses) */
        pb_put(c, 1 | (1u << 4) | (1u << 12));
        mth(c, SUBC_COMPUTE, NVC6C0_SET_SHADER_LOCAL_MEMORY_WINDOW_A, 2);
        pb_put(c, (u32)(LOCAL_WINDOW >> 32));
        pb_put(c, (u32)LOCAL_WINDOW);
        mth(c, SUBC_COMPUTE, NVC6C0_SET_SHADER_SHARED_MEMORY_WINDOW_A, 2);
        pb_put(c, (u32)(SHARED_WINDOW >> 32));
        pb_put(c, (u32)SHARED_WINDOW);
        mth(c, SUBC_COMPUTE, NVC6C0_SET_SHADER_LOCAL_MEMORY_A, 2);
        pb_put(c, (u32)(d->lmem_va >> 32));
        pb_put(c, (u32)d->lmem_va);
        mth(c, SUBC_COMPUTE, NVC6C0_SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A, 3);
        pb_put(c, (u32)(d->lmem_per_tpc >> 32));
        pb_put(c, (u32)d->lmem_per_tpc);
        pb_put(c, 0xff);
        mth(c, SUBC_COMPUTE, 0x1528 /* SET_SHADER_EXCEPTIONS */, 1);
        pb_put(c, getenv("NVRM_EXC") ? (u32)atoi(getenv("NVRM_EXC")) : 1); /* (a trap or a fault stops the channel) */
    }
}

/* Lane i (1..NVRM_LANES-1): a compute channel of its own in the device's channel group, for a non-blocking stream - its
   kernels run beside the other lanes', each lane's submissions ordered only among themselves (as libcuda's streams on
   channels of their own). Made at the first use; NVRM_LANES=0 (or a lane refused): everything on lane 0. */
int nvrm_set_lane(struct nvrm_dev *d, int i)
{
    static int on = -1;
    if (on < 0)
        on = !(getenv("NVRM_LANES") && !atoi(getenv("NVRM_LANES"))) && !getenv("NVRM_PROF");
    if (i <= 0 || !on || d->cap || i >= NVRM_LANES || d->qmdver != 5 || live(d)) {
        d->L = d->ln;
        return i <= 0 ? 0 : -1;
    }
    int want = d->nln == 1 ? NVRM_LANES - 1 : i; /* (all of them at the first: making a channel stalls the group's work) */
    while (d->nln <= want) {
        struct lane *l = &d->ln[d->nln];
        u32 cs = d->ctxshare, hn;
        volatile u32 *nt;
        if (!d->own && !(getenv("NVRM_LANESC") && !atoi(getenv("NVRM_LANESC")))) { /* (a subcontext of its own: channels of one
                                     subcontext run one at a time; NVRM_LANESC=0, measuring: the device's) */
            NV_CTXSHARE_ALLOC cp;
            memset(&cp, 0, sizeof cp);
            cp.hVASpace = d->vaspace;
            cp.flags = 1; /* SUBCONTEXT_ASYNC */
            if (!(cs = rm_alloc(d, d->group, FERMI_CONTEXT_SHARE_A, &cp, sizeof cp)))
                cs = d->ctxshare;
        }
        hn = 0, nt = 0;
        if (d->own ? chan_own(d, &l->c, GSP_KERNELS) :
            d->nln == 1 + (int)(0x1c0000 / 0x10000) ||
            chan_new_in(d, &l->c, d->hfifo, d->fifova, d->fifocpu, 0x40000 + 0x10000ull * (u64)(d->nln - 1),
                        (hn = note_new(d, &nt)) ? hn : d->hnote,
                        d->compute_class, d->group, cs, 0)) {
            if (getenv("NVRM_VERBOSE"))
                fprintf(stderr, "nvrm: lane %d refused: %s\n", d->nln, why_buf ? why_buf : "");
            memset(l, 0, sizeof *l);
            on = d->nln > 1; /* (the lanes made stay) */
            if (d->nln > i)
                break;
            d->L = d->ln;
            return -1;
        }
        l->c.note = hn ? nt : 0;
        cc_setup(d, &l->c);
        l->c.value++;
        sem_release(&l->c, l->c.semva, l->c.value);
        kick(d, &l->c);
        if (wait_sem(d, l->c.sem, l->c.value, 2000)) {
            on = 0;
            d->L = d->ln;
            return fail("lane %d: set-up did not complete", d->nln);
        }
        d->nln++;
    }
    d->L = &d->ln[i];
    return 0;
}

int nvrm_open(int ordinal, struct nvrm_dev **out, char *why)
{
    struct nvrm_dev *d;
    *out = 0;
    if (nvrm_ident(ordinal, &d, why))
        return -1;
    if (getenv("NVRM_LAZY") && !atoi(getenv("NVRM_LAZY")) && nvrm_start(d, why))
        return -1;
    *out = d;
    return 0;
}

void nvrm_close(struct nvrm_dev *d)
{
    if (d->own) {
        int i, n = 0;
        own_close(d->own); /* (and all of its memory) */
        for (i = 0; i < nallocs; i++)
            if (allocs[i].d != d)
                allocs[n++] = allocs[i];
        nallocs = n, d->own = 0, d->started = 0;
        return;
    }
    /* (the client's objects go with the fds: when the last device is closed) */
    close(d->fd_dev);
    if (--client.refs == 0) {
        close(d->fd_uvm2);
        close(d->fd_uvm);
        close(d->fd_ctl);
    }
}

/* ---- kernels ---- */
/* A module: the cubin's allocated sections (code, constant banks, global variables: .nv.global is NOBITS and gets zeroed
   space) laid out in one VRAM image, each 128-aligned, its relocations applied. */
struct nvrm_module *nvrm_module_load(struct nvrm_dev *d, const void *img, size_t len, char *why)
{
    why_buf = why;
    if (live(d))
        return 0;
    struct nvrm_module *m = calloc(1, sizeof *m);
    char err[256];
    int i, symtab = -1;
    u64 size = 0;
    why_buf = why;
    if (!m)
        return fail("out of memory"), (struct nvrm_module *)0;
    m->d = d;
    if (cubin_read(img, len, &m->c, err))
        return fail("cubin: %s", err), free(m), (struct nvrm_module *)0;
    m->secoff = calloc(m->c.nsec, sizeof *m->secoff);
    for (i = 0; i < m->c.nsec; i++) {
        struct cu_sec *sc = &m->c.sec[i];
        u64 al = sc->align > 128 ? sc->align : 128;
        m->secoff[i] = ~0ull;
        if (sc->type == CU_SHT_SYMTAB)
            symtab = i;
        if (!(sc->flags & CU_SHF_ALLOC) || !sc->size)
            continue;
        if (sc->type == CU_SHT_NOBITS && (!sc->name || strncmp(sc->name, ".nv.global", 10)))
            continue; /* (shared memory: no place in the image) */
        size = (size + al - 1) & ~(al - 1);
        m->secoff[i] = size;
        size += sc->size;
    }
    size = ((size + 4095) & ~4095ull) + 4096; /* (prefetch past the end must not fault) */
    /* (a small BAR1 - 256 MB for every process together - keeps the image out of it: VRAM the CPU does not map, filled by
       the copy engine from host memory) */
    va_code = 1;
    if ((d->qhost || d->smallbar) && d->dc.sem)
        nvrm_alloc(d, size, NVRM_VRAM, &m->va), m->cpu = 0;
    else
        m->cpu = nvrm_alloc(d, size, NVRM_VRAM_MAPPED, &m->va);
    va_code = 0;
    if (!m->va) /* (out of memory: the caller says so - not a bad image, whose cached copy would be thrown away) */
        return fail("out of memory: %llu bytes of VRAM for the module's code", (unsigned long long)size), (struct nvrm_module *)0;
    for (i = 0; i < d->nln; i++)
        d->ln[i].inv = 1; /* (the next launch of each lane heads a submission: the shader caches invalidated before it) */
    m->size = size;
    {
        /* (built in CPU memory and copied: the mapping is write-combined) */
        u8 *b = calloc(1, size);
        for (i = 0; i < m->c.nsec; i++)
            if (m->secoff[i] != ~0ull && m->c.sec[i].type != CU_SHT_NOBITS)
                memcpy(b + m->secoff[i], m->c.sec[i].data, m->c.sec[i].size);
        if (symtab >= 0) {
            m->syms = calloc(65536, sizeof *m->syms);
            m->nsym = cubin_syms(&m->c, symtab, m->syms, 65536);
            m->k = calloc(m->nsym ? m->nsym : 1, sizeof *m->k);
            for (i = 0; i < m->c.nsec; i++) {
                static struct cu_rela r[65536];
                int nr, t;
                struct cu_sec *sc = &m->c.sec[i];
                if ((sc->type != CU_SHT_RELA && sc->type != CU_SHT_REL) || m->secoff[sc->info] == ~0ull)
                    continue;
                nr = cubin_relas(sc, r, 65536);
                for (t = 0; t < nr; t++) {
                    const struct cu_sym *y = &m->syms[r[t].sym];
                    u64 a = y->value + r[t].addend, v;
                    u8 *at = b + m->secoff[sc->info] + r[t].off;
                    if (y->shndx && y->shndx < m->c.nsec && m->secoff[y->shndx] != ~0ull)
                        a += m->va + m->secoff[y->shndx];
                    if (r[t].type == 2) /* R_CUDA_64 */
                        memcpy(at, &a, 8);
                    else if (r[t].type == 1) { /* R_CUDA_32 */
                        u32 w = (u32)a;
                        memcpy(at, &w, 4);
                    } else if (r[t].type == 0x38 || r[t].type == 0x39) { /* the low / high word of an absolute address */
                        v = r[t].type == 0x38 ? (u32)a : (u32)(a >> 32);
                        memcpy(at + 4, &v, 4);
                    } else {
                        free(b);
                        return fail("relocation type 0x%x not done", r[t].type), (struct nvrm_module *)0;
                    }
                }
            }
        }
        if (m->cpu)
            memcpy(m->cpu, b, size);
        else {
            nvrm_u64 hva, v;
            void *h = nvrm_alloc(d, size, NVRM_HOST, &hva);
            if (!h) {
                free(b);
                return fail("module image: no host memory to stage %llu bytes", (unsigned long long)size), (struct nvrm_module *)0;
            }
            memcpy(h, b, size);
            v = nvrm_copy(d, m->va, hva, size);
            if (nvrm_copy_wait(d, v, 60000)) {
                free(b);
                return fail("module image: the copy to VRAM did not finish"), (struct nvrm_module *)0;
            }
            nvrm_free(d, hva);
        }
        for (i = 0; i < m->c.nsec; i++) /* (relocated: bank 0's bytes are copied into each launch's from here) */
            if (m->secoff[i] != ~0ull && m->c.sec[i].data)
                memcpy(m->c.sec[i].data, b + m->secoff[i], m->c.sec[i].size);
        free(b);
    }
    /* (the code and the relocations are in VRAM now: their host copies go - every module kept its whole cubin, mega's
       process 2.36 GB resident against libcuda's 1.84. Kept: names, symbols, .nv.info, the constant banks) */
    for (i = 0; i < m->c.nsec; i++) {
        struct cu_sec *sc = &m->c.sec[i];
        const char *sn = sc->name ? sc->name : "";
        if (sc->data && (!strncmp(sn, ".text", 5) || sc->type == CU_SHT_RELA || sc->type == CU_SHT_REL || !strncmp(sn, ".debug", 6) ||
                         !strncmp(sn, ".nv_debug", 9))) {
            free(sc->data);
            sc->data = 0;
        }
    }
    if (m->syms && m->nsym < 65536) {
        struct cu_sym *ys = realloc(m->syms, (size_t)(m->nsym ? m->nsym : 1) * sizeof *m->syms);
        if (ys)
            m->syms = ys;
    }
    return m;
}

static int sym_of(const struct nvrm_module *m, const char *name)
{
    int j;
    for (j = 0; j < m->nsym; j++)
        if (m->syms[j].name && !strcmp(m->syms[j].name, name))
            return j;
    return -1;
}

int nvrm_module_global(struct nvrm_module *m, const char *name, nvrm_u64 *va, nvrm_u64 *size)
{
    int j = sym_of(m, name);
    const struct cu_sym *y;
    if (j < 0)
        return -1;
    y = &m->syms[j];
    if (!y->shndx || y->shndx >= m->c.nsec || m->secoff[y->shndx] == ~0ull)
        return -1;
    *va = m->va + m->secoff[y->shndx] + y->value;
    *size = y->size;
    return 0;
}

/* the parameters' places from EIATTR_KPARAM_INFO: ordinal, offset (16 bits each), size in bits 18.. of the third word */
static void kparams(struct nvrm_kernel *k, const struct cu_attr *a)
{
    u32 w1, w2;
    unsigned ord, off, sz;
    if (a->val < 12)
        return;
    memcpy(&w1, a->payload + 4, 4);
    memcpy(&w2, a->payload + 8, 4);
    ord = w1 & 0xffff, off = w1 >> 16, sz = w2 >> 18;
    if (ord >= NVRM_MAXPARAMS)
        return;
    k->info.poff[ord] = off;
    k->info.psz[ord] = sz;
    if (ord + 1 > (unsigned)k->info.nparams)
        k->info.nparams = (int)ord + 1;
    if (off + sz > k->info.psize)
        k->info.psize = off + sz;
}

struct nvrm_kernel *nvrm_module_kernel(struct nvrm_module *m, const char *name, char *why)
{
    struct nvrm_kernel *k;
    char nm[300];
    int i, text, kidx = sym_of(m, name);
    why_buf = why;
    if (kidx >= 0 && m->k[kidx])
        return m->k[kidx];
    snprintf(nm, sizeof nm, ".text.%s", name);
    text = cubin_find(&m->c, nm);
    if (text < 0 || kidx < 0)
        return fail("no kernel %s in the module", name), (struct nvrm_kernel *)0;
    k = calloc(1, sizeof *k);
    if (k)
        snprintf(k->name, sizeof k->name, "%s", name);
    k->image_va = m->va;
    k->image = m->cpu;
    k->prog_off = m->secoff[text];
    k->info.code = k->image_va + k->prog_off;
    k->prog_size = m->c.sec[text].size;
    k->regs = (m->c.sec[text].info >> 24) & 0xff; /* sh_info's top byte: the register count */
    k->barriers = (m->c.sec[text].flags >> 20) & 0x1f;
    k->shmem = 0x400;
    k->slm = 0;
    k->cb0size = 0x380;
    for (i = 0; i < m->c.nsec; i++) {
        struct cu_sec *sc = &m->c.sec[i];
        const char *sn = sc->name ? sc->name : "";
        if (!strncmp(sn, ".nv.shared.", 11) && !strcmp(sn + 11, name)) {
            k->info.static_shared = (u32)sc->size;
            k->shmem = (0x400 + sc->size + 127) & ~127u;
        } else if (!strncmp(sn, ".nv.constant", 12)) {
            char *e;
            int idx = (int)strtol(sn + 12, &e, 10);
            if (*e == '.' && strcmp(e + 1, name))
                continue; /* (another kernel's bank) */
            if (idx == 0 && *e == '.') {
                k->cb0size = sc->size > k->cb0size ? (u32)sc->size : k->cb0size;
                if (sc->data)
                    memcpy(k->cb0init, sc->data, sc->size < sizeof k->cb0init ? sc->size : sizeof k->cb0init);
            } else if (idx && k->ncb < 8 && m->secoff[i] != ~0ull) {
                k->cb[k->ncb].idx = idx;
                k->cb[k->ncb].off = m->secoff[i];
                k->cb[k->ncb].size = sc->size;
                k->ncb++;
            }
        } else if (!strcmp(sn, ".nv.info") || (!strncmp(sn, ".nv.info.", 9) && !strcmp(sn + 9, name))) {
            static struct cu_attr a[4096];
            int na = cubin_attrs(sc, a, 4096), t;
            for (t = 0; t < na; t++) {
                u32 w0 = 0, w1 = 0;
                if (a[t].fmt == 4 && a[t].val >= 8) {
                    memcpy(&w0, a[t].payload, 4);
                    memcpy(&w1, a[t].payload + 4, 4);
                }
                if (a[t].attr == 0x2f && (int)w0 == kidx)
                    k->regs = w1;
                else if ((a[t].attr == 0x12 || a[t].attr == 0x11) && (int)w0 == kidx && w1 > k->slm)
                    k->slm = w1;
                else if (a[t].attr == 0x17 && a[t].fmt == 4 && sn[8] == '.') /* EIATTR_KPARAM_INFO */
                    kparams(k, &a[t]);
            }
        }
    }
    k->slm = (k->slm + 15) & ~15u;
    /* (the stack starts 0x240 below the top of a thread's local memory: c[0x0][0x37c] = 0xfffdc0) */
    if (k->slm + 0x240 > m->d->lmem_slm) {
        u64 was = m->d->lmem_size;
        long waited = 0;
        /* (refused: memory another process is about to give back, or this one's own - wait, quietly, up to NVRM_OOM_WAIT_MS
           as at start-up; then a clear refusal, which mcuda reports as out of memory) */
        static long wait_ms = -1;
        if (wait_ms < 0)
            wait_ms = getenv("NVRM_OOM_WAIT_MS") ? atol(getenv("NVRM_OOM_WAIT_MS")) : 15000;
        alloc_quiet = 1;
        while (lmem_grow(m->d, k->slm + 0x240) && waited < (m->d->own && !own_shared(m->d->own) ? 0 : wait_ms))
            usleep(200000), waited += 200;
        alloc_quiet = 0;
        if (k->slm + 0x240 > m->d->lmem_slm)
            return fail("local memory for %s (%u bytes a thread, for every warp the GPU holds: %.1f MB) refused: out of device memory", name,
                        k->slm + 0x240, (double)((k->slm + 0x240 + 0x3ff) & ~0x3ffu) * 32 * m->d->warps_per_sm * m->d->sm_per_tpc *
                        lmem_tpcs(m->d) / 1e6), (struct nvrm_kernel *)0;
        if (getenv("NVRM_LMEM_LOG") || m->d->lmem_size >= (1ull << 30))
            fprintf(stderr, "mcuda: nvrm: local memory %.0f -> %.0f MB for %s (%u bytes a thread, %u registers)\n", was / 1e6,
                    m->d->lmem_size / 1e6, name, k->slm + 0x240, k->regs);
    }
    if (!k->regs)
        k->regs = 32;
    k->regs = (k->regs + 7) & ~7u; /* (as libcuda's QMDs: in eights) */
    k->info.regs = k->regs;
    k->info.local = k->slm;
    k->info.max_threads = 65536 / (k->regs * 32 > 256 ? ((k->regs * 32 + 255) & ~255u) : 256) / 4 * 4 * 32;
    if (k->info.max_threads > 1024)
        k->info.max_threads = 1024;
    k->info.max_dynamic = 48 * 1024 - k->info.static_shared;
    m->k[kidx] = k;
    return k;
}

const struct nvrm_kinfo *nvrm_kernel_info(struct nvrm_kernel *k) { return &k->info; }
void nvrm_kernel_set_max_dynamic(struct nvrm_kernel *k, unsigned bytes) { k->info.max_dynamic = bytes; }

/* more local memory: slm bytes a thread (rounded up to KiB), once all work so far is done */
static int lmem_grow(struct nvrm_dev *d, u64 slm)
{
    struct nvrm_graph *g = nvrm_graph_pause(d);
    struct chan *c = &d->L->c;
    u64 old = d->lmem_va, per, size, va = 0;
    slm = (slm + 0x3ff) & ~0x3ffull;
    per = ((slm * 32 + 0x1ff) & ~0x1ffull) * d->warps_per_sm * d->sm_per_tpc;
    per = (per + 0x7fff) & ~0x7fffull;
    size = per * lmem_tpcs(d);
    nvrm_sync(d);
    if (!nvrm_alloc(d, size, NVRM_VRAM, &va) && !va) {
        if (g)
            nvrm_graph_resume(d, g);
        return -1;
    }
    nvrm_free(d, old);
    d->lmem_va = va, d->lmem_per_tpc = per, d->lmem_size = size, d->lmem_slm = slm;
    struct lane *sv = d->L;
    for (int i = 0; i < d->nln; i++) { /* (every lane's: they may hold it each) */
        d->L = &d->ln[i], c = &d->L->c;
        pb_room(d, c, 16);
        mth(c, SUBC_COMPUTE, NVC6C0_SET_SHADER_LOCAL_MEMORY_A, 2);
        pb_put(c, (u32)(va >> 32));
        pb_put(c, (u32)va);
        mth(c, SUBC_COMPUTE, NVC6C0_SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A, 3);
        pb_put(c, (u32)(per >> 32));
        pb_put(c, (u32)per);
        pb_put(c, 0xff);
        nvrm_submit(d);
    }
    d->L = sv;
    if (g)
        nvrm_graph_resume(d, g);
    return 0;
}

/* (the spike's: a module of the cubin, and its kernel) */
struct nvrm_kernel *nvrm_load(struct nvrm_dev *d, const void *img, size_t len, const char *name, char *why)
{
    struct nvrm_module *m = nvrm_module_load(d, img, len, why);
    return m ? nvrm_module_kernel(m, name, why) : 0;
}

/* the QMD (V05_00): fields by bit range */
static void qf(u8 *q, int hi, int lo, u64 v)
{
    int b;
    for (b = lo; b <= hi; b++, v >>= 1)
        if (v & 1)
            q[b >> 3] |= (u8)(1u << (b & 7));
        else
            q[b >> 3] &= (u8)~(1u << (b & 7));
}

int nvrm_launch(struct nvrm_dev *d, struct nvrm_kernel *k, const unsigned grid[3], const unsigned block[3],
                const void *params, unsigned psize)
{
    return nvrm_launch_dyn(d, k, grid, block, 0, params, psize);
}

/* the shared-memory configuration (in the QMD's units: KiB / 4 + 1) a launch needs: MIN for one block, TARGET for as many
   blocks as the SM holds by its threads and registers (as libcuda chooses it). TARGET was MIN: a direct conv of 48000
   bytes a block, two to an SM, got the 64 KiB configuration and ran one block an SM - nwc's convs and GEMMs 1.5x slower
   than on libcuda (winding train 192^3: 2.70 against 2.13 s a step) */
static unsigned smem_kib(u64 b) { return (b <= 32768 ? 32 : b <= 65536 ? 64 : 100) * 1024 / 4096 + 1; }
static void smem_cfgs(struct nvrm_dev *d, struct nvrm_kernel *k, const unsigned block[3], u32 shmem, unsigned *min, unsigned *target)
{
    u64 threads = (u64)block[0] * block[1] * block[2], warps = (threads + 31) / 32, nb, rw, nr;
    *min = smem_kib(shmem);
    *target = *min;
    if (!shmem || !warps)
        return;
    nb = (d->warps_per_sm ? d->warps_per_sm : 48) / warps;
    rw = ((u64)(k->regs ? k->regs : 1) * 32 + 255) & ~255ull; /* (registers a warp, allocated 256 at a time) */
    nr = 65536 / (rw * warps);
    if (nr < nb)
        nb = nr;
    if (nb > 32)
        nb = 32;
    if (nb > 1)
        *target = smem_kib(nb * ((u64)shmem + 1024)); /* (1 KiB a block the hardware keeps) */
}

/* QMD V03_00 (Ampere, Ada: compute C6C0..C9C0) and its bank 0 (sm_8x: ntid at 0x0, nctaid 0xc, the shared and local
   windows at 0x18 and 0x20, the stack pointer at 0x28, dynamic shared bytes at 0x2c, bank 3's base at 0x50, the
   parameters from 0x160): the bank's size */
static u64 build_v03(struct nvrm_dev *d, struct nvrm_kernel *k, u8 *q, u32 *cb, u64 cbva, u64 prog, const unsigned grid[3],
                     const unsigned block[3], unsigned dyn, u32 shmem, const void *params, unsigned psize)
{
    u64 cbsize;
    unsigned smem_cfg, smem_tgt;
    int i;
    smem_cfgs(d, k, block, shmem, &smem_cfg, &smem_tgt);
    memcpy(cb, k->cb0init, k->cb0size > 0x160 && k->cb0size <= QMD_SLOT - 512 ? k->cb0size : 0x160);
    cb[0] = block[0], cb[1] = block[1], cb[2] = block[2];
    cb[3] = grid[0], cb[4] = grid[1], cb[5] = grid[2];
    cb[6] = (u32)SHARED_WINDOW, cb[7] = (u32)(SHARED_WINDOW >> 32);
    cb[8] = (u32)LOCAL_WINDOW, cb[9] = (u32)(LOCAL_WINDOW >> 32);
    cb[10] = 0xfffdc0, cb[11] = dyn;
    for (i = 0; i < k->ncb; i++)
        if (k->cb[i].idx == 3) {
            u64 a = k->image_va + k->cb[i].off;
            cb[0x50 / 4] = (u32)a, cb[0x54 / 4] = (u32)(a >> 32);
        }
    memcpy((u8 *)cb + 0x160, params, psize);
    cbsize = (0x160 + psize + 15) & ~15u;
    if (cbsize < k->cb0size)
        cbsize = (k->cb0size + 15) & ~15u;
    qf(q, 583, 580, 3);              /* QMD_MAJOR_VERSION */
    qf(q, 133, 128, 0x3f);           /* QMD_GROUP_ID */
    qf(q, 134, 134, 1);              /* SM_GLOBAL_CACHING_ENABLE */
    qf(q, 186, 186, 1), qf(q, 187, 187, 1), qf(q, 188, 188, 1), qf(q, 189, 189, 1); /* INVALIDATE_TEXTURE_*, SHADER_DATA */
    qf(q, 369, 368, 1);              /* CWD_MEMBAR_TYPE L1_SYSMEMBAR (as tinygrad) */
    qf(q, 378, 378, 1);              /* API_VISIBLE_CALL_LIMIT NO_CHECK */
    qf(q, 382, 382, 1);              /* SAMPLER_INDEX VIA_HEADER_INDEX */
    qf(q, 415, 384, grid[0]);        /* CTA_RASTER_WIDTH */
    qf(q, 431, 416, grid[1]);
    qf(q, 463, 448, grid[2]);
    qf(q, 561, 544, shmem);          /* SHARED_MEMORY_SIZE */
    qf(q, 567, 562, smem_cfg);       /* MIN_SM_CONFIG_SHARED_MEM_SIZE */
    qf(q, 574, 569, 0x1a);           /* MAX_.. */
    qf(q, 662, 657, smem_tgt);       /* TARGET_.. */
    qf(q, 607, 592, block[0]);       /* CTA_THREAD_DIMENSION0 */
    qf(q, 623, 608, block[1]);
    qf(q, 639, 624, block[2]);
    qf(q, 656, 648, k->regs);        /* REGISTER_COUNT_V */
    qf(q, 767, 763, k->barriers ? k->barriers : 1); /* BARRIER_COUNT */
    qf(q, 1623, 1600, d->lmem_slm);  /* SHADER_LOCAL_MEMORY_HIGH_SIZE */
    qf(q, 1567, 1536, (u32)prog);    /* PROGRAM_ADDRESS */
    qf(q, 1584, 1568, prog >> 32);
    qf(q, 287, 256, (u32)(prog >> 8)); /* PROGRAM_PREFETCH_ADDR_LOWER_SHIFTED */
    qf(q, 1640, 1632, prog >> 40);
    qf(q, 1649, 1641, k->prog_size >> 8 < 0x1ff ? k->prog_size >> 8 : 0x1ff); /* PROGRAM_PREFETCH_SIZE */
    qf(q, 1663, 1656, ((d->sm_version & 0xf00) >> 4) | (d->sm_version & 0xf)); /* SASS_VERSION */
    qf(q, 1055, 1024, (u32)cbva);    /* CONSTANT_BUFFER_ADDR 0 */
    qf(q, 1072, 1056, cbva >> 32);
    qf(q, 1087, 1075, cbsize >> 4);  /* CONSTANT_BUFFER_SIZE_SHIFTED4 */
    qf(q, 1074, 1074, 1);            /* CONSTANT_BUFFER_INVALIDATE 0 */
    qf(q, 640, 640, 1);              /* CONSTANT_BUFFER_VALID 0 */
    for (i = 0; i < k->ncb; i++) {
        int j = k->cb[i].idx;
        u64 a = k->image_va + k->cb[i].off;
        qf(q, 1055 + j * 64, 1024 + j * 64, (u32)a);
        qf(q, 1072 + j * 64, 1056 + j * 64, a >> 32);
        qf(q, 1087 + j * 64, 1075 + j * 64, (k->cb[i].size + 15) >> 4);
        qf(q, 1074 + j * 64, 1074 + j * 64, 1);
        qf(q, 640 + j, 640 + j, 1);
    }
    return cbsize;
}

static int launch_dyn(struct nvrm_dev *d, struct nvrm_kernel *k, const unsigned grid[3], const unsigned block[3],
                      unsigned dyn, const void *params, unsigned psize)
{
    u32 shmem = (k->shmem + dyn + 127) & ~127u;
    struct chan *c = &d->L->c;
    u8 *q;
    u32 *cb;
    u64 qva, cbva, prog = k->image_va + k->prog_off, cbsize;
    unsigned smem_cfg, smem_tgt;
    int i;
    if (0x380 + psize > QMD_SLOT - 512 || k->cb0size > QMD_SLOT - 512)
        return fail("parameters of %u bytes (bank 0 of %u)", psize, k->cb0size);
    u8 *slot;
    struct chan *pc = c; /* where the commands go: the channel's buffer, or a graph's being captured */
    if (d->L->inv && d->L->prev_qmd && !d->cap) /* (a module loaded since: this launch heads a submission, which invalidates) */
        nvrm_submit(d);
    q = d->build;
    if (d->cap) {
        struct nvrm_graph *g = d->cap;
        if (g->qpos + QMD_SLOT > g->qcap) {
            u32 h;
            g->qmd = 0;
            if (g->nchunk < 4096 && !d->qhost)
                g->qmd = nvrm_alloc(d, GRAPH_CHUNK, NVRM_VRAM_MAPPED, &g->qmdva); /* (no room in BAR1: host memory) */
            if (g->nchunk == 4096 || (!g->qmd && !(g->qmd = nvrm_alloc(d, GRAPH_CHUNK, NVRM_HOST, &g->qmdva))))
                return fail("graph of %d launches: no more room", g->n);
            g->chunk[g->nchunk++] = g->qmdva;
            g->qpos = 0, g->qcap = GRAPH_CHUNK;
            (void)h;
        }
        if (g->ch.pbpos + 64 > 65536 / 4)
            return fail("graph of %d launches: its command buffer is full", g->n);
        g->ln0++;
        slot = g->qmd + g->qpos;
        qva = g->qmdva + g->qpos;
        g->qpos += QMD_SLOT;
        g->n++;
        pc = &g->ch;
    } else {
        static unsigned stride;
        if (!stride)
            stride = getenv("NVRM_QSTRIDE") ? (unsigned)atoi(getenv("NVRM_QSTRIDE")) : QMD_SLOT;
        if (d->qmdpos + 65536 > d->qring) { /* (round the ring: all of it done first - every lane's launches, not only this
                                                lane's: a lane behind, waiting for a copy engine, had its QMDs and
                                                parameters overwritten by the next round - its launches never released
                                                its semaphore, or ran with another's parameters: 16 threads' streams
                                                copying on the copy engines hung, read wrong values or faulted) */
            struct lane *sv = d->L;
            for (int i = 0; i < d->nln; i++) {
                d->L = &d->ln[i];
                if (d->L->prev_qmd || d->L->c.pbpos != d->L->c.pbstart)
                    nvrm_submit(d);
            }
            d->L = sv;
            for (int i = 0; i < d->nln; i++)
                wait_sem(d, d->ln[i].c.sem, d->ln[i].c.value, 600000);
            d->qmdpos = 0;
        }
        slot = d->qmd + d->qmdpos;
        qva = d->qmdva + d->qmdpos;
        d->qmdpos += stride;
    }
    cb = (u32 *)(q + 512);
    cbva = qva + 512;
    memset(q, 0, 384);
    if (d->qmdver == 3) {
        cbsize = build_v03(d, k, q, cb, cbva, prog, grid, block, dyn, shmem, params, psize);
        goto chain;
    }
    memcpy(cb, k->cb0init, k->cb0size > 0x380 && k->cb0size <= QMD_SLOT - 512 ? k->cb0size : 0x380);
    cb[188] = (u32)SHARED_WINDOW, cb[189] = (u32)(SHARED_WINDOW >> 32);
    cb[190] = (u32)LOCAL_WINDOW, cb[191] = (u32)(LOCAL_WINDOW >> 32);
    cb[0x360 / 4] = block[0], cb[0x364 / 4] = block[1], cb[0x368 / 4] = block[2];
    cb[0x370 / 4] = grid[0], cb[0x374 / 4] = grid[1], cb[0x378 / 4] = grid[2];
    cb[223] = 0xfffdc0;
    for (i = 0; i < k->ncb; i++)
        if (k->cb[i].idx == 3) { /* (the base of bank 3, the constants: cvta.const adds it) */
            u64 a = k->image_va + k->cb[i].off;
            cb[0x120 / 4] = (u32)a, cb[0x124 / 4] = (u32)(a >> 32);
        }
    memcpy((u8 *)cb + 0x380, params, psize);
    cbsize = (0x380 + psize + 15) & ~15u; /* (as libcuda: the bank as long as it is, in 16-byte units) */
    if (cbsize < k->cb0size)
        cbsize = (k->cb0size + 15) & ~15u;
    smem_cfgs(d, k, block, shmem, &smem_cfg, &smem_tgt);
    qf(q, 471, 468, 5);            /* QMD_MAJOR_VERSION */
    qf(q, 153, 151, 2);            /* QMD_TYPE GRID_CTA */
    qf(q, 149, 144, 0x3f);         /* QMD_GROUP_ID */
    qf(q, 1136, 1128, k->regs);    /* REGISTER_COUNT */
    qf(q, 1141, 1137, k->barriers ? k->barriers : 1); /* BARRIER_COUNT */
    qf(q, 1162, 1152, shmem >> 7); /* SHARED_MEMORY_SIZE_SHIFTED7 */
    qf(q, 1215, 1200, d->lmem_slm >> 4); /* SHADER_LOCAL_MEMORY_HIGH_SIZE_SHIFTED4 (what lmem is sized for) */
    {
        static int inv = -1, mb = -1;
        if (inv < 0)
            inv = getenv("NVRM_INV") ? atoi(getenv("NVRM_INV")) : 1, mb = getenv("NVRM_MEMBAR") ? atoi(getenv("NVRM_MEMBAR")) : 3;
        if (inv) {
            qf(q, 472, 472, 1);            /* INVALIDATE_TEXTURE_HEADER_CACHE */
            qf(q, 473, 473, 1);            /* .._SAMPLER_CACHE */
            qf(q, 474, 474, 1);            /* .._TEXTURE_DATA_CACHE */
            qf(q, 475, 475, 1);            /* .._SHADER_DATA_CACHE */
        }
        qf(q, 625, 624, mb);               /* CWD_MEMBAR_TYPE: 0 none, 1 L1_SYSMEMBAR, 3 L1_MEMBAR */
    }
    qf(q, 456, 456, 1);            /* API_VISIBLE_CALL_LIMIT NO_CHECK */
    qf(q, 457, 457, 1);            /* SAMPLER_INDEX VIA_HEADER_INDEX */
    qf(q, 1168, 1163, smem_cfg);   /* MIN_SM_CONFIG_SHARED_MEM_SIZE */
    qf(q, 1180, 1175, smem_tgt);   /* TARGET_.. */
    qf(q, 1174, 1169, 0x1a);       /* MAX_.. */
    qf(q, 1085, 1077, k->prog_size >> 8 < 0x1ff ? k->prog_size >> 8 : 0x1ff); /* PROGRAM_PREFETCH_SIZE */
    qf(q, 455, 448, ((d->sm_version & 0xf00) >> 4) | (d->sm_version & 0xf)); /* SASS_VERSION */
    qf(q, 1279, 1248, grid[0]);
    qf(q, 1295, 1280, grid[1]);
    qf(q, 1327, 1312, grid[2]);
    qf(q, 1103, 1088, block[0]);
    qf(q, 1119, 1104, block[1]);
    qf(q, 1127, 1120, block[2]);
    qf(q, 1055, 1024, (u32)(prog >> 4));
    qf(q, 1076, 1056, prog >> 36);
    qf(q, 1919, 1888, (u32)(prog >> 8));
    qf(q, 1936, 1920, prog >> 40);
    /* constant bank 0, and the module's banks */
    qf(q, 1375, 1344, (u32)(cbva >> 6));
    qf(q, 1394, 1376, cbva >> 38);
    qf(q, 1407, 1395, cbsize >> 4); /* CONSTANT_BUFFER_SIZE_SHIFTED4 (libcuda: 0x39 for 0x390 bytes) */
    qf(q, 1856, 1856, 1);          /* CONSTANT_BUFFER_VALID 0 */
    {
        static int cbinv = -1;
        if (cbinv < 0)
            cbinv = getenv("NVRM_CBINV") ? atoi(getenv("NVRM_CBINV")) : 1;
        qf(q, 1859, 1859, cbinv);  /* CONSTANT_BUFFER_INVALIDATE 0 (the ring reuses bank-0 addresses) */
    }
    {
        /* what libcuda 595's graph QMDs set besides (dumped by ioctlspy_dump_qmds): NVRM_LIKE=0 leaves them out */
        static int like = -1;
        if (like < 0)
            like = getenv("NVRM_LIKE") ? atoi(getenv("NVRM_LIKE")) : 1;
        if (like & 1) {
            qf(q, 350, 350, 1);    /* CWD_MEMBAR_TASK_CHASING_ENABLE */
            qf(q, 341, 341, 1);    /* SELF_COPY_ON_COMPLETION */
            qf(q, 158, 158, 1);    /* REQUIRE_SCHEDULING_PCAS */
        }
        if (like & 2) {
            qf(q, 635, 628, 0x18); /* FREE_CTA_SLOTS_EMPTY_SM */
            qf(q, 1087, 1086, 1);  /* PROGRAM_PREFETCH_TYPE PREFTECH_POST */
        }
    }
    for (i = 0; i < k->ncb; i++) {
        int j = k->cb[i].idx;
        u64 a = k->image_va + k->cb[i].off;
        qf(q, 1375 + j * 64, 1344 + j * 64, (u32)(a >> 6));
        qf(q, 1394 + j * 64, 1376 + j * 64, a >> 38);
        qf(q, 1407 + j * 64, 1395 + j * 64, (k->cb[i].size + 15) >> 4);
        qf(q, 1856 + j * 4, 1856 + j * 4, 1);
        qf(q, 1859 + j * 4, 1859 + j * 4, 1); /* INVALIDATE (__constant__ data written between launches) */
    }
    if (getenv("NVRM_QF")) { /* (experiments: NVRM_QF=hi:lo:value,... set QMD fields last) */
        const char *e = getenv("NVRM_QF");
        unsigned hi, lo;
        unsigned long long val;
        int used;
        while (sscanf(e, "%u:%u:%lli%n", &hi, &lo, &val, &used) == 3) {
            qf(q, (int)hi, (int)lo, val);
            e += used;
            if (*e == ',')
                e++;
        }
    }
chain:;
    static int chain = -1;
    if (chain < 0) /* NVRM_CHAIN (measuring): 1 dependent QMDs, 0 WAIT_FOR_IDLE between launches, 2 nothing (unordered) */
        chain = getenv("NVRM_CHAIN") ? atoi(getenv("NVRM_CHAIN")) : 1;
    /* A lane's launch (not lane 0's): its QMD releases the lane's semaphore with its number when the grid is done - no
       wait for idle anywhere, which would wait for the other lanes' kernels too. The first of a submission waits (the host
       acquires, the channel alone) for the lane's launches before it. */
    int lane = d->L != d->ln && !d->cap;
    if (!d->cap && d->L->prev_qmd && d->L->prev_put != c->put) {
        /* (the launch before was submitted since - a QMD chained to it now would never be scheduled: this one heads a
           submission of its own) */
        static int said;
        if (!said++ && getenv("NVRM_VERBOSE"))
            fprintf(stderr, "nvrm: lane %d: a launch chained to a submitted one (entry %u, from line %u)\n", (int)(d->L - d->ln),
                    d->L->prev_put, c->kh[d->L->prev_put % 16].line);
        d->L->prev_qmd = 0;
        if (!lane) { /* (lane 0: after the launches before, as a submission's release would have it) */
            pb_room(d, c, 64);
            mth(c, SUBC_COMPUTE, 0x110 /* WAIT_FOR_IDLE */, 1);
            pb_put(c, 0);
        }
    }
    if (lane) {
        if (!d->L->prev_qmd && *c->sem < c->value) {
            pb_room(d, c, 64);
            sem_acquire(c, c->semva, c->value, 1, 0);
        }
        c->value++;
        qf(q, 288, 288, 1);                     /* RELEASE0_ENABLE */
        qf(q, 290, 289, 2);                     /* RELEASE0_STRUCTURE_SIZE SEMAPHORE_TWO_WORDS (a 64-bit payload) */
        qf(q, 291, 291, 1);                     /* RELEASE0_MEMBAR_TYPE FE_SYSMEMBAR */
        qf(q, 511, 480, (u32)c->semva);         /* RELEASE_SEMAPHORE0_ADDR */
        qf(q, 536, 512, c->semva >> 32);
        qf(q, 575, 544, (u32)c->value);         /* RELEASE_SEMAPHORE0_PAYLOAD */
        qf(q, 607, 576, c->value >> 32);
    }
    if (d->L->prev_qmd && chain != 1) {
        if (pc == c)
            pb_room(d, c, 64);
        if (chain == 0) {
            mth(pc, SUBC_COMPUTE, 0x110 /* WAIT_FOR_IDLE */, 1);
            pb_put(pc, 0);
        }
        mth(pc, SUBC_COMPUTE, NVC6C0_SEND_PCAS_A, 1);
        pb_put(pc, (u32)(qva >> 8));
        mth(pc, SUBC_COMPUTE, NVC6C0_SEND_SIGNALING_PCAS2_B, 1);
        pb_put(pc, 9);
    } else if (d->L->prev_qmd && d->qmdver == 3) {
        qf(d->L->prev_shadow, 511, 480, qva >> 8); /* V03: DEPENDENT_QMD0_POINTER */
        qf(d->L->prev_shadow, 515, 513, 1);        /* ACTION QMD_SCHEDULE */
        qf(d->L->prev_shadow, 516, 516, 1);        /* PREFETCH */
        qf(d->L->prev_shadow, 512, 512, 1);        /* ENABLE */
    } else if (d->L->prev_qmd) { /* after the previous launch of this submission: it schedules this one when done */
        qf(d->L->prev_shadow, 415, 384, qva >> 8); /* DEPENDENT_QMD0_POINTER */
        qf(d->L->prev_shadow, 339, 337, 1);        /* DEPENDENT_QMD0_ACTION QMD_SCHEDULE */
        qf(d->L->prev_shadow, 340, 340, 1);        /* DEPENDENT_QMD0_PREFETCH */
        qf(d->L->prev_shadow, 336, 336, 1);        /* DEPENDENT_QMD0_ENABLE */
    } else {
        if (pc == c)
            pb_room(d, c, 64);
        mth(pc, SUBC_COMPUTE, NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI, 1);
        pb_put(pc, 1 | (1u << 4) | (1u << 12)); /* (instruction, global data, constant) */
        d->L->inv = 0;
        mth(pc, SUBC_COMPUTE, NVC6C0_SEND_PCAS_A, 1);
        pb_put(pc, (u32)(qva >> 8));
        mth(pc, SUBC_COMPUTE, NVC6C0_SEND_SIGNALING_PCAS2_B, 1);
        pb_put(pc, 9); /* PREFETCH_SCHEDULE */
    }
    if (d->L->prev_qmd && chain == 1) {
        if (d->qmdver == 3)
            memcpy(d->L->prev_qmd + 56, d->L->prev_shadow + 56, 16); /* (V03: bits 448..575) */
        else
            memcpy(d->L->prev_qmd + 32, d->L->prev_shadow + 32, 32); /* (the dependent-QMD words: bits 256..511) */
    }
    if (lane) {
        int hi = (int)(c->value % 64);
        d->L->hist[hi].v = c->value, d->L->hist[hi].slot = slot, d->L->hist[hi].k = k, d->L->hist[hi].head = !d->L->prev_qmd, d->L->hist[hi].put = c->put;
    }
    memcpy(slot, q, 512 + cbsize);
    memcpy(d->L->prev_shadow, q, 384);
    d->L->prev_qmd = slot;
    d->L->prev_put = c->put;
    if (lane)
        c->relpos = c->pbpos; /* (a GPFIFO entry ending here is done at this launch's value) */
    /* eager (mcuda): submitted now when the GPU has nothing else to do, else with those that come while it works */
    if (!d->cap && d->eager && (++d->L->pending >= 64 || *c->sem >= c->value - (lane ? (u64)d->L->pending : 0)))
        nvrm_submit(d);
    return 0;
}

nvrm_u64 nvrm_submit(struct nvrm_dev *d)
{
    if (!d->started)
        return 0;
    struct chan *c = &d->L->c;
    d->L->pending = 0;
    if (d->L != d->ln && !d->cap) { /* (a lane's: its launches release its semaphore themselves) */
        kick(d, c);
        d->L->prev_qmd = 0;
        return c->value;
    }
    pb_room(d, c, 16);
    c->value++;
    sem_release(c, c->semva, c->value);
    kick(d, c);
    d->L->prev_qmd = 0;
    return c->value;
}

/* ---- graphs: launches captured once into QMDs of their own (chained) and a command buffer of their own; a replay
   patches the semaphore value and sends that buffer as one GPFIFO entry with one doorbell, nothing else ---- */
/* the compute commands of graph g wait for its copy-engine nodes so far on the engines of mask (bit e: ac[e]); 1 if any */
static int graph_join(struct nvrm_dev *d, struct nvrm_graph *g, int mask)
{
    int r = 0;
    for (int e = 0; e < 2; e++)
        if ((mask >> e & 1) && g->kc[e] > g->kj[e]) {
            sem_acquire(&g->ch, g->gsemva + 8 * (2 + e), g->kc[e], 0, 0);
            g->kj[e] = g->kc[e];
            d->L->prev_qmd = 0; /* (the next launch heads a chain of its own, after the acquire) */
            r = 1;
        }
    return r;
}

int nvrm_graph_join(struct nvrm_dev *d, int mask)
{
    if (!d->cap || d->cap->ch.pbpos + 64 > 65536 / 4)
        return -1;
    graph_join(d, d->cap, mask);
    return 0;
}

static int ac_make(struct nvrm_dev *d);
static struct chan *chan_of(struct nvrm_dev *d, int ch);
int nvrm_graph_copy(struct nvrm_dev *d, int ch, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n, int wait)
{
    struct nvrm_graph *g = d->cap;
    if (!g || ch < 1 || ch > 2 || ac_make(d))
        return fail("graph copy: no graph being captured or no copy engine"), -1;
    struct chan *c = chan_of(d, ch);
    int e = c == &d->ac[0] ? 0 : 1;
    struct chan *b = &g->cb[e];
    u64 off, step = 1ull << 31, nst = (n + step - 1) / step;
    if (!g->gsem && !(g->gsem = nvrm_alloc(d, 4096, NVRM_HOST, &g->gsemva)))
        return -1;
    if (!b->pb && !(b->pb = nvrm_alloc(d, 65536, NVRM_HOST, &b->pbva)))
        return -1;
    if (b->pbpos + 32 + 16 * nst > 65536 / 4 - 16 || g->ch.pbpos + 64 > 65536 / 4)
        return fail("graph copy: its command buffer is full"), -1;
    if (graph_join(d, g, wait & ~(1 << e)) || g->ln0 || !g->k0) { /* (the compute commands before it: done first) */
        sem_release_w(&g->ch, g->gsemva, ++g->k0, 1);
        d->L->prev_qmd = 0;
        g->ln0 = 0;
    }
    sem_acquire(b, g->gsemva, g->k0, 1, 1);
    for (off = 0; off < n; off += step) {
        u64 len = n - off < step ? n - off : step;
        mth(b, SUBC_COPY, NVC6B5_OFFSET_IN_UPPER, 4);
        pb_put(b, (u32)((src + off) >> 32));
        pb_put(b, (u32)(src + off));
        pb_put(b, (u32)((dst + off) >> 32));
        pb_put(b, (u32)(dst + off));
        mth(b, SUBC_COPY, NVC6B5_LINE_LENGTH_IN, 1);
        pb_put(b, (u32)len);
        mth(b, SUBC_COPY, NVC6B5_LAUNCH_DMA, 1);
        pb_put(b, 2 /* NON_PIPELINED */ | (1u << 7) | (1u << 8) /* pitch, pitch */);
    }
    mth(b, SUBC_COPY, NVC6B5_SET_SEMAPHORE_A, 3);
    pb_put(b, (u32)((g->gsemva + 8 * (2 + e)) >> 32));
    pb_put(b, (u32)(g->gsemva + 8 * (2 + e)));
    pb_put(b, ++g->kc[e]);
    mth(b, SUBC_COPY, NVC6B5_LAUNCH_DMA, 1);
    pb_put(b, (1u << 2) /* FLUSH */ | (1u << 3) /* RELEASE_ONE_WORD_SEMAPHORE */);
    return e;
}

struct nvrm_graph *nvrm_graph_begin(struct nvrm_dev *d, int max_launches)
{
    d->L = d->ln; /* (graphs: lane 0's) */
    if (live(d))
        return 0;
    struct nvrm_graph *g = calloc(1, sizeof *g);
    if (!g)
        return 0;
    if (d->L->prev_qmd) /* (what was launched before goes first, on its own) */
        nvrm_submit(d);
    (void)max_launches;
    if (!(g->ch.pb = nvrm_alloc(d, 65536, NVRM_HOST, &g->ch.pbva)))
        return free(g), (struct nvrm_graph *)0;
    d->cap = g;
    return g;
}

int nvrm_graph_end(struct nvrm_dev *d, struct nvrm_graph *g)
{
    struct chan *c = &d->L->c;
    graph_join(d, g, 3);
    if (d->L->prev_qmd) /* (the last QMD's chain words: written when the next launch came, there is none) */
        d->L->prev_qmd = 0;
    for (int e = 0; e < 2; e++)
        if (g->cb[e].pb) { /* (the engine's own semaphore, its value set at each replay) */
            struct chan *b = &g->cb[e];
            mth(b, SUBC_COPY, NVC6B5_SET_SEMAPHORE_A, 3);
            pb_put(b, (u32)(d->ac[e].semva >> 32));
            pb_put(b, (u32)d->ac[e].semva);
            g->cvpos[e] = b->pbpos;
            pb_put(b, 0);
            mth(b, SUBC_COPY, NVC6B5_LAUNCH_DMA, 1);
            pb_put(b, (1u << 2) /* FLUSH */ | (1u << 3) /* RELEASE_ONE_WORD_SEMAPHORE */);
        }
    g->vpos = g->ch.pbpos + 3;
    sem_release(&g->ch, c->semva, 0);
    d->cap = 0;
    return 0;
}

static nvrm_u64 graph_launch(struct nvrm_dev *d, struct nvrm_graph *g)
{
    struct chan *c = &d->L->c;
    if (d->L->prev_qmd)
        nvrm_submit(d);
    if (c->pbpos != c->pbstart)
        kick(d, c);
    wait_sem(d, c->sem, g->last, 600000); /* (its commands are about to change: the last replay must have been read) */
    if (g->gsem) { /* (its copy-engine nodes: done with the last replay, which waited for them) */
        memset(g->gsem, 0, 32);
        __sync_synchronize();
        for (int e = 0; e < 2; e++) {
            struct chan *a = &d->ac[e], *b = &g->cb[e];
            if (!b->pb)
                continue;
            if (a->pbpos != a->pbstart)
                kick(d, a);
            a->value++;
            b->pb[g->cvpos[e]] = (u32)a->value;
            if (a->put >= GPFIFO_ENTRIES - 2)
                wait_sem(d, a->sem, a->entval[(a->put - (GPFIFO_ENTRIES - 2)) % GPFIFO_ENTRIES], 600000);
            a->entval[a->put % GPFIFO_ENTRIES] = a->value;
            a->ring[a->put % GPFIFO_ENTRIES] = b->pbva | ((u64)b->pbpos << 42) | (1ull << 41);
            a->put++;
            __sync_synchronize();
            *a->gpput = a->put % GPFIFO_ENTRIES;
            ring_doorbell(d, a);
        }
    }
    c->value++;
    g->ch.pb[g->vpos] = (u32)c->value;
    g->ch.pb[g->vpos + 1] = (u32)(c->value >> 32);
    if (c->put >= GPFIFO_ENTRIES - 2)
        wait_sem(d, c->sem, c->entval[(c->put - (GPFIFO_ENTRIES - 2)) % GPFIFO_ENTRIES], 600000);
    c->entval[c->put % GPFIFO_ENTRIES] = c->value;
    c->ring[c->put % GPFIFO_ENTRIES] = g->ch.pbva | ((u64)g->ch.pbpos << 42) | (1ull << 41);
    c->put++;
    __sync_synchronize();
    *c->gpput = c->put % GPFIFO_ENTRIES;
    ring_doorbell(d, c);
    g->last = c->value;
    return c->value;
}

void nvrm_graph_free(struct nvrm_dev *d, struct nvrm_graph *g)
{
    int i;
    if (d->cap == g)
        d->cap = 0;
    if (g->last)
        wait_sem(d, d->L->c.sem, g->last, 600000);
    for (i = 0; i < g->nchunk; i++)
        nvrm_free(d, g->chunk[i]);
    if (g->ch.pb)
        nvrm_free(d, g->ch.pbva);
    for (i = 0; i < 2; i++)
        if (g->cb[i].pb)
            nvrm_free(d, g->cb[i].pbva);
    if (g->gsem)
        nvrm_free(d, g->gsemva);
    free(g);
}

void nvrm_set_eager(struct nvrm_dev *d, int on) { d->eager = on; }

int nvrm_busy(struct nvrm_dev *d)
{
    if (!d->started)
        return 0;
    struct lane *sv = d->L;
    int busy = 0;
    for (int i = 0; i < d->nln; i++) {
        d->L = &d->ln[i];
        if (!d->cap && (d->L->prev_qmd || d->L->c.pbpos != d->L->c.pbstart))
            nvrm_submit(d);
        busy |= *d->L->c.sem < d->L->c.value;
    }
    d->L = sv;
    return busy;
}

static nvrm_u64 record_cur(struct nvrm_dev *d, nvrm_u64 tsva);
nvrm_u64 nvrm_record(struct nvrm_dev *d, nvrm_u64 tsva) /* (lane 0's) */
{
    struct lane *sv = d->L;
    d->L = d->ln;
    nvrm_u64 r = record_cur(d, tsva);
    d->L = sv;
    return r;
}

static nvrm_u64 record_cur(struct nvrm_dev *d, nvrm_u64 tsva)
{
    if (live(d))
        return 0;
    if (d->L != d->ln && !d->cap) { /* a lane's: the value of its last launch; the time as that is done */
        struct chan *c = &d->L->c;
        if (tsva && d->L->prev_qmd) { /* (that launch not yet submitted: its QMD's second release writes it) */
            u8 *sh = d->L->prev_shadow;
            qf(sh, 304, 304, 1);                /* RELEASE1_ENABLE */
            qf(sh, 291 + 16, 291 + 16, 1);      /* RELEASE1_MEMBAR_TYPE FE_SYSMEMBAR (STRUCTURE_SIZE 0: four words, the time) */
            qf(sh, 799, 768, (u32)tsva);        /* RELEASE_SEMAPHORE1_ADDR */
            qf(sh, 824, 800, tsva >> 32);
            qf(sh, 863, 832, 1);                /* RELEASE_SEMAPHORE1_PAYLOAD */
            memcpy(d->L->prev_qmd + 32, sh + 32, 32);
            memcpy(d->L->prev_qmd + 96, sh + 96, 16);
        } else if (tsva) { /* (the host's release after the lane's launches are done) */
            pb_room(d, c, 32);
            if (*c->sem < c->value)
                sem_acquire(c, c->semva, c->value, 1, 0);
            mth(c, 0, NVC56F_SEM_ADDR_LO, 5);
            pb_put(c, (u32)tsva);
            pb_put(c, (u32)(tsva >> 32));
            pb_put(c, 1);
            pb_put(c, 0);
            pb_put(c, 1 | (1u << 24) | (1u << 25) /* RELEASE_TIMESTAMP, no WFI */);
            d->L->prev_qmd = 0; /* (after it: the next launch acquires) */
        }
        return nvrm_submit(d);
    }
    struct chan *c = d->cap ? &d->cap->ch : &d->L->c;
    /* (nothing since the last release - no launch pending or unsubmitted, no method after it: its value says all is done,
       no new release and doorbell. A synchronous pageable copy recorded the idle compute channel before and after its
       copy, each a submission the GPU took its time over: a 760 KB upload at 3.45 GB/s vs libcuda's 5.9) */
    static int always = -1;
    if (always < 0)
        always = getenv("NVRM_RECORD_ALWAYS") ? atoi(getenv("NVRM_RECORD_ALWAYS")) : 0;
    if (!tsva && !d->cap && !always && c->value && !d->L->pending && !d->L->prev_qmd && c->relpos == c->pbpos &&
        c->pbstart == c->pbpos)
        return c->value;
    if (!d->cap)
        pb_room(d, c, 32);
    if (tsva) { /* (the payload and the time it is written: 16 bytes) */
        mth(c, 0, NVC56F_SEM_ADDR_LO, 5);
        pb_put(c, (u32)tsva);
        pb_put(c, (u32)(tsva >> 32));
        pb_put(c, 1);
        pb_put(c, 0);
        pb_put(c, 1 | (1u << 20) | (1u << 24) | (1u << 25) /* RELEASE_TIMESTAMP */);
    }
    if (d->cap) {
        /* With a timestamp, its release waits for idle and the next launch starts a chain of its own after it. Without
           one nothing went into the graph's commands: the chain goes on (a fresh launch here would not wait for the
           QMDs before it, and ran beside them: nwc's plan_budget under NWC_MEM_OVERLAP, its events recorded mid-graph,
           read offloaded buffers before their uploads were done) */
        if (tsva)
            d->L->prev_qmd = 0;
        return 0;
    }
    return nvrm_submit(d);
}

/* ---- NVRM_PROF=FILE: each launch's GPU time ----
   A launch outside a graph is bracketed by two semaphore releases that write the GPU's ns timer (RELEASE_TIMESTAMP, after
   WFI: the work before is done), so it runs alone, in a submission of its own - as a profiler's kernels do. A replayed
   graph is one record (its launches are not split). Lines of FILE ("%p": the pid), tab-separated: device, kernel, grid,
   block, dynamic shared bytes, registers, static shared bytes, start (ns from the process's first), duration (ns).
   nvrmtool prof FILE sums them by kernel. */
enum { PROF_SLOTS = 65536 };
struct prof_rec {
    struct nvrm_kernel *k;
    const char *what; /* (a record that is not a kernel: "graph") */
    unsigned g[3], b[3], dyn;
};
static struct {
    int on; /* -1 not looked at yet */
    FILE *f;
    u64 t0;
    int ndev;
    struct nvrm_dev *devs[16];
} prof = {-1};
static void prof_flush(struct nvrm_dev *d)
{
    unsigned i;
    if (!d->pslot)
        return;
    if (d->plast)
        wait_sem(d, d->L->c.sem, d->plast, 600000);
    for (i = 0; i + 1 < d->pslot; i += 2) {
        struct prof_rec *r = &d->prec[i / 2];
        u64 a, b;
        memcpy(&a, d->pts + 16 * i + 8, 8);
        memcpy(&b, d->pts + 16 * (i + 1) + 8, 8);
        if (!prof.t0 || a < prof.t0)
            prof.t0 = a;
        fprintf(prof.f, "%d\t%s\t%u,%u,%u\t%u,%u,%u\t%u\t%u\t%u\t%llu\t%llu\n", d->minor, r->k ? r->k->name : r->what, r->g[0], r->g[1],
                r->g[2], r->b[0], r->b[1], r->b[2], r->dyn, r->k ? r->k->regs : 0, r->k ? r->k->shmem : 0,
                (unsigned long long)(a - prof.t0), (unsigned long long)(b > a ? b - a : 0));
    }
    fflush(prof.f);
    d->pslot = 0;
}
static void prof_exit(void)
{
    int i;
    for (i = 0; i < prof.ndev; i++)
        prof_flush(prof.devs[i]);
    if (prof.f)
        fclose(prof.f), prof.f = 0;
}
static int prof_on(struct nvrm_dev *d)
{
    if (prof.on < 0) {
        const char *e = getenv("NVRM_PROF");
        prof.on = 0;
        if (e && e[0]) {
            char path[600], *p;
            snprintf(path, sizeof path, "%s", e);
            if ((p = strstr(path, "%p")) && strlen(path) < 560) {
                char rest[600];
                snprintf(rest, sizeof rest, "%s", p + 2);
                snprintf(p, sizeof path - (p - path), "%d%s", (int)getpid(), rest);
            }
            if ((prof.f = fopen(path, "w"))) {
                fprintf(prof.f, "dev\tkernel\tgrid\tblock\tdyn_shared\tregs\tshared\tstart_ns\tns\n");
                prof.on = 1;
                atexit(prof_exit);
            } else
                fprintf(stderr, "nvrm: NVRM_PROF=%s: %s\n", path, strerror(errno));
        }
    }
    if (!prof.on || d->cap)
        return 0;
    if (!d->pts) {
        if (!(d->pts = nvrm_alloc(d, 16 * PROF_SLOTS, NVRM_HOST, &d->ptsva)) || !(d->prec = calloc(PROF_SLOTS / 2, sizeof *d->prec)))
            return 0;
        if (prof.ndev < 16)
            prof.devs[prof.ndev++] = d;
    }
    if (d->pslot + 2 > PROF_SLOTS)
        prof_flush(d);
    return 1;
}
static void prof_mark(struct nvrm_dev *d, struct nvrm_kernel *k, const char *what, const unsigned *grid, const unsigned *block, unsigned dyn,
                      int end)
{
    struct prof_rec *r = &d->prec[d->pslot / 2];
    if (!end) {
        memset(r, 0, sizeof *r);
        r->k = k, r->what = what, r->dyn = dyn;
        if (grid)
            memcpy(r->g, grid, sizeof r->g), memcpy(r->b, block, sizeof r->b);
    }
    d->plast = nvrm_record(d, d->ptsva + 16ull * d->pslot);
    d->pslot++;
}

int nvrm_launch_dyn(struct nvrm_dev *d, struct nvrm_kernel *k, const unsigned grid[3], const unsigned block[3],
                    unsigned dyn, const void *params, unsigned psize)
{
    if (live(d))
        return -1;
    int r;
    if (!prof_on(d))
        return launch_dyn(d, k, grid, block, dyn, params, psize);
    prof_mark(d, k, 0, grid, block, dyn, 0);
    r = launch_dyn(d, k, grid, block, dyn, params, psize);
    prof_mark(d, k, 0, grid, block, dyn, 1);
    return r;
}

nvrm_u64 nvrm_graph_launch(struct nvrm_dev *d, struct nvrm_graph *g)
{
    d->L = d->ln;
    if (live(d))
        return 0;
    nvrm_u64 v;
    if (!prof_on(d))
        return graph_launch(d, g);
    prof_mark(d, 0, "graph", 0, 0, 0, 0);
    v = graph_launch(d, g);
    prof_mark(d, 0, "graph", 0, 0, 0, 1);
    return d->plast > v ? d->plast : v;
}

struct nvrm_graph *nvrm_graph_pause(struct nvrm_dev *d)
{
    struct nvrm_graph *g = d->cap;
    if (!g)
        return 0;
    g->sprev = d->L->prev_qmd;
    memcpy(g->sshadow, d->L->prev_shadow, 384);
    d->L->prev_qmd = 0;
    d->cap = 0;
    return g;
}

void nvrm_graph_resume(struct nvrm_dev *d, struct nvrm_graph *g)
{
    if (d->L->prev_qmd)
        nvrm_submit(d);
    d->L->prev_qmd = g->sprev;
    memcpy(d->L->prev_shadow, g->sshadow, 384);
    d->cap = g;
}

int nvrm_sync(struct nvrm_dev *d)
{
    if (!d->started)
        return 0;
    struct nvrm_graph *g = nvrm_graph_pause(d);
    struct lane *sv = d->L;
    int r = 0;
    for (int i = 0; i < d->nln; i++) { /* (each lane's launches submitted, then waited for) */
        d->L = &d->ln[i];
        if (d->L->prev_qmd || d->L->c.pbpos != d->L->c.pbstart)
            nvrm_submit(d);
    }
    d->L = sv;
    for (int i = 0; i < d->nln && !r; i++)
        if (wait_sem(d, d->ln[i].c.sem, d->ln[i].c.value, 600000))
            r = d->fault ? -1 : fail("compute channel %d: not done (%llu of %llu)", i, *d->ln[i].c.sem, d->ln[i].c.value);
    if (r)
        ;
    else if (d->dc.sem && wait_sem(d, d->dc.sem, d->dc.value, 600000))
        r = d->fault ? -1 : fail("copy channel: not done");
    for (int k = 0; k < 2 && !r; k++)
        if (d->ac[k].h && wait_sem(d, d->ac[k].sem, d->ac[k].value, 600000))
            r = d->fault ? -1 : fail("async copy channel %d: not done", k);
    if (g)
        nvrm_graph_resume(d, g);
    return r;
}

/* the channels' error notifier: what RM writes when one of them faults (NvNotification: time, info32, info16, status) */
static int faulted_own(struct nvrm_dev *d)
{
    struct gsp_rc r;
    char w[256], wb[32];
    const char *who = "copy";
    if (d->fault)
        return 1;
    if (!own_stopped(d->own, &r, w))
        return 0;
    d->fault = 1;
    if (!r.type)
        return fail("%s", w), 1;
    for (int i = 0; i < d->nln; i++)
        if (r.engine == d->ln[i].c.h && r.channel == (d->ln[i].c.token & 0xffff))
            snprintf(wb, sizeof wb, "lane %d", i), who = wb;
    for (int k = 0; k < 2; k++)
        if (d->ac[k].h && r.engine == d->ac[k].h && r.channel == (d->ac[k].token & 0xffff))
            snprintf(wb, sizeof wb, "async copy %d", k), who = wb;
    fail("the GPU stopped the channel (%s): %s", who, w);
    return 1;
}
static int faulted(struct nvrm_dev *d)
{
    if (d->own)
        return faulted_own(d);
    volatile u32 *n = d->note;
    const char *who = "compute (lane 0) or copy";
    char wb[32];
    if (!n || !(n[2] | n[3])) {
        n = 0;
        for (int i = 1; i < d->nln && !n; i++)
            if (d->ln[i].c.note && (d->ln[i].c.note[2] | d->ln[i].c.note[3]))
                n = d->ln[i].c.note, snprintf(wb, sizeof wb, "lane %d", i), who = wb;
        for (int k = 0; k < 2 && !n; k++)
            if (d->ac[k].note && (d->ac[k].note[2] | d->ac[k].note[3]))
                n = d->ac[k].note, snprintf(wb, sizeof wb, "async copy %d", k), who = wb;
        if (!n)
            return 0;
    }
    if (!d->fault)
        d->fault = 1, fail("the GPU stopped the channel (%s): error 0x%x (info16 0x%x, status 0x%x)", who, n[2], n[3] & 0xffff,
                           n[3] >> 16);
    return 1;
}

int nvrm_fault(struct nvrm_dev *d) { return d->started ? faulted(d) : 0; }

/* (a wait that timed out: every channel's semaphore against its last value, and the acquires of the first GPFIFO entry
   each has not finished - what it waits for; once a process) */
static const char *chan_name(struct nvrm_dev *d, u64 va, char *b)
{
    for (int i = 0; i < d->nln; i++)
        if (d->ln[i].c.semva == va)
            return sprintf(b, "lane %d", i), b;
    for (int k = 0; k < 2; k++)
        if (d->ac[k].sem && d->ac[k].semva == va)
            return sprintf(b, "ce %d", k), b;
    if (d->dc.sem && d->dc.semva == va)
        return "dc";
    return sprintf(b, "0x%llx", (unsigned long long)va), b;
}
static void hang_dump(struct nvrm_dev *d)
{
    static int once;
    if (once++)
        return;
    struct chan *cs[NVRM_NLANES + 3];
    const char *nm[NVRM_NLANES + 3];
    char nb[NVRM_NLANES + 3][16];
    int n = 0;
    for (int i = 0; i < d->nln; i++)
        sprintf(nb[n], "lane %d", i), nm[n] = nb[n], cs[n++] = &d->ln[i].c;
    for (int k = 0; k < 2; k++)
        if (d->ac[k].sem)
            sprintf(nb[n], "ce %d", k), nm[n] = nb[n], cs[n++] = &d->ac[k];
    for (int j = 0; j < n; j++) {
        struct chan *c = cs[j];
        u64 now = *c->sem;
        u32 e, first = c->put;
        for (e = c->put > GPFIFO_ENTRIES ? c->put - GPFIFO_ENTRIES : 0; e < c->put; e++)
            if (c->entval[e % GPFIFO_ENTRIES] > now) {
                first = e;
                break;
            }
        fprintf(stderr, "nvrm: hang: %s: semaphore %llu of %llu, %u entries, first not done %d", nm[j], (unsigned long long)now,
                (unsigned long long)c->value, c->put, first < c->put ? (int)first : -1);
        if (first < c->put) {
            u64 ent = c->ring[first % GPFIFO_ENTRIES], va = ent & ((1ull << 40) - 1);
            u32 len = (u32)((ent >> 42) & 0x1fffff), o = (u32)((va - c->pbva) / 4), w;
            fprintf(stderr, " (entry val %llu, %u words)", (unsigned long long)c->entval[first % GPFIFO_ENTRIES], len);
            for (w = 0; va >= c->pbva && w + 5 < len && o + w + 5 < PB_SIZE / 4; w++) {
                u32 h = c->pb[o + w];
                if (h >> 28 == 2 && ((h >> 16) & 0xfff) == 5 && ((h >> 13) & 7) == 0 && (h & 0x1fff) == (NVC56F_SEM_ADDR_LO >> 2) &&
                    (c->pb[o + w + 5] & 7) == 2) {
                    char b[32];
                    u64 a = c->pb[o + w + 1] | (u64)c->pb[o + w + 2] << 32, val = c->pb[o + w + 3] | (u64)c->pb[o + w + 4] << 32;
                    fprintf(stderr, " | acquire %s >= %llu", chan_name(d, a, b), (unsigned long long)val);
                    w += 5;
                }
            }
        }
        fputc('\n', stderr);
        if (now < c->value)
            for (u32 e = c->put > 8 ? c->put - 8 : 0; e < c->put; e++)
                if (c->kh[e % 16].put == e)
                    fprintf(stderr, "nvrm: hang:   entry %u: from line %u, value %llu, done at %llu\n", e, c->kh[e % 16].line,
                            (unsigned long long)c->kh[e % 16].val, (unsigned long long)c->kh[e % 16].ev);
        if (j < d->nln && now < c->value)
            for (u64 v = now ? now - 1 : 0; v <= now + 3 && v <= c->value; v++) {
                int hi = (int)(v % 64);
                struct lane *l = &d->ln[j];
                if (l->hist[hi].v != v || !l->hist[hi].slot) /* (nothing yet: before the first launch) */
                    continue;
                u8 *sl = l->hist[hi].slot;
                u32 pl = sl[68] | sl[69] << 8 | sl[70] << 16 | (u32)sl[71] << 24; /* (RELEASE_SEMAPHORE0_PAYLOAD, bits 544..) */
                fprintf(stderr, "nvrm: hang:   launch %llu (entries then %u): %s, %s, slot +0x%llx: its QMD's release payload %u%s\n", (unsigned long long)v, l->hist[hi].put,
                        l->hist[hi].k ? l->hist[hi].k->name : "?", l->hist[hi].head ? "heads a submission" : "chained",
                        (unsigned long long)(sl - d->qmd), pl, pl == (u32)v ? "" : " (OVERWRITTEN)");
            }
    }
}

static int wait_sem(struct nvrm_dev *d, volatile u64 *s, u64 v, unsigned ms)
{
    struct timespec t0, t;
    unsigned spins = 0;
    static int cap = -1; /* NVRM_WAIT_MS (debugging a hang): no wait longer */
    if (cap < 0)
        cap = getenv("NVRM_WAIT_MS") ? atoi(getenv("NVRM_WAIT_MS")) : 0;
    if (cap > 0 && ms > (unsigned)cap)
        ms = (unsigned)cap;
    if (*s >= v) /* (done already: no clock read - a system call where the C library has no vDSO, 1-2 us on a VM) */
        return 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (*s < v) {
        if (++spins % 4096 == 0) {
            if (faulted(d))
                return -1;
            clock_gettime(CLOCK_MONOTONIC, &t);
            if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 > ms) {
                hang_dump(d);
                fail("not done in %u ms: the semaphore at %llu, waited for %llu (released %llu; %u GPFIFO entries, the command buffer at %u)",
                     ms, (unsigned long long)*s, (unsigned long long)v, (unsigned long long)d->L->c.value, d->L->c.put, d->L->c.pbpos);
                return -1;
            }
        }
    }
    return 0;
}

int nvrm_wait(struct nvrm_dev *d, nvrm_u64 v, unsigned ms) { return d->started ? wait_sem(d, d->ln[0].c.sem, v, ms) : 0; }
nvrm_u64 nvrm_done(struct nvrm_dev *d) { return d->started ? *d->ln[0].c.sem : 0; }
int nvrm_copy_wait(struct nvrm_dev *d, nvrm_u64 v, unsigned ms) { return d->dc.sem ? wait_sem(d, d->dc.sem, v, ms) : -1; }

/* a channel waits (on the GPU) for the semaphore at va to reach v: the host methods' ACQ_STRICT_GEQ, the channel's TSG
   free to switch out while it waits */
static void sem_acquire(struct chan *c, u64 va, u64 v, int wide, int sw)
{
    mth(c, 0, NVC56F_SEM_ADDR_LO, 5);
    pb_put(c, (u32)va);
    pb_put(c, (u32)(va >> 32));
    pb_put(c, (u32)v);
    pb_put(c, (u32)(v >> 32));
    pb_put(c, 2 /* ACQ_STRICT_GEQ */ | (sw ? 1u << 12 : 0) /* ACQUIRE_SWITCH_TSG */ | (wide ? 1u << 24 : 0));
}

/* The async copy engines: a TSG of its own for each (engine type COPYn, no context share: the channel takes the VA
   space itself), so a copy runs beside the kernels and the other direction's copies, as libcuda's do - the graphics
   TSG's copy engine (dc) shares the kernels' timeslice. Made at the first use; the engines tried in order (COPY0..9,
   NVRM_ACE="a,b": those), the first two that take a TSG kept. None: -1 (the caller copies otherwise). */
static int ac_make(struct nvrm_dev *d)
{
    int n, k = 0, want[10], nw = 0;
    char *e = getenv("NVRM_ACE");
    if (d->ac_tried)
        return d->ac[0].h ? 0 : -1;
    d->ac_tried = 1;
    if (e && !strcmp(e, "0"))
        return -1;
    if (e)
        for (char *x = e; *x && nw < 10;) {
            want[nw++] = (int)strtol(x, &x, 10);
            if (*x == ',')
                x++;
            else
                break;
        }
    else
        for (n = 0; n < 10; n++)
            want[nw++] = n;
    if (getenv("NVRM_VERBOSE") && !d->own)
        for (n = 0; n < 10; n++) {
            struct { u32 type; u8 caps[2]; u8 pad[2]; } cp;
            struct { u32 type, mask; } pm;
            char *wb = why_buf, mine[256];
            why_buf = mine;
            memset(&cp, 0, sizeof cp), cp.type = 9 + (u32)n;
            memset(&pm, 0, sizeof pm), pm.type = 9 + (u32)n;
            int a = rm_control(d, d->subdevice, 0x20802a03 /* CE_GET_CAPS_V2 */, &cp, sizeof cp);
            int b = rm_control(d, d->subdevice, 0x20802a02 /* CE_GET_CE_PCE_MASK */, &pm, sizeof pm);
            why_buf = wb;
            if (!a || !b)
                fprintf(stderr, "nvrm: COPY%d caps %s%02x %02x (1 GRCE 2 shared) pce mask %s0x%x\n", n, a ? "?" : "", cp.caps[0],
                        cp.caps[1], b ? "?" : "", pm.mask);
        }
    for (n = 0; n < nw && k < 2; n++) {
        NV_CHANNEL_GROUP_ALLOC gp;
        struct { u8 enable, skip_submit, skip_enable; } sch;
        u32 g;
        char save[256], mine[256] = "", *wb = why_buf;
        if (why_buf)
            snprintf(save, sizeof save, "%s", why_buf);
        why_buf = mine;
        /* (how the TSG and its channel take the VA space: NVRM_ACMODE, else each tried in turn - bit 0 the TSG's
           hVASpace, bit 1 a context share of its own (SUBCONTEXT_ASYNC) for the channel, bit 2 the channel's hVASpace) */
        static const int modes[] = {1, 2, 3, 0, 4, 5, 6, 7}; /* (1 took on a 5060 Ti, 595.x: COPY4 and COPY7) */
        int mi, ok = 0, mode = 0;
        const char *am = getenv("NVRM_ACMODE");
        g = 0;
        if (d->own) {
            ok = !chan_own(d, &d->ac[k], GSP_COPY0 + want[n]);
            why_buf = wb;
            if (ok)
                goto made;
            if (getenv("NVRM_VERBOSE"))
                fprintf(stderr, "nvrm: COPY%d: %s\n", want[n], mine);
            memset(&d->ac[k], 0, sizeof d->ac[k]);
            continue;
        }
        for (mi = 0; mi < 8 && !ok; mi++) {
            u32 cs = 0, hn;
            volatile u32 *nt;
            mode = am ? atoi(am) : modes[mi];
            if (am && mi)
                break;
            memset(&gp, 0, sizeof gp);
            gp.engineType = 9 + (u32)want[n]; /* NV2080_ENGINE_TYPE_COPY0 + n */
            if (mode & 1)
                gp.hVASpace = d->vaspace;
            mine[0] = 0;
            if (!(g = rm_alloc(d, d->device, KEPLER_CHANNEL_GROUP_A, &gp, sizeof gp))) {
                if (getenv("NVRM_VERBOSE"))
                    fprintf(stderr, "nvrm: COPY%d mode %d: no TSG: %s\n", want[n], mode, mine);
                break; /* (no such engine) */
            }
            if (mode & 2) {
                NV_CTXSHARE_ALLOC cp;
                memset(&cp, 0, sizeof cp);
                cp.hVASpace = d->vaspace;
                cp.flags = 1;
                if (!(cs = rm_alloc(d, g, FERMI_CONTEXT_SHARE_A, &cp, sizeof cp)) && getenv("NVRM_VERBOSE"))
                    fprintf(stderr, "nvrm: COPY%d mode %d: no context share: %s\n", want[n], mode, mine);
            }
            if ((!(mode & 2) || cs) && !chan_new_in(d, &d->ac[k], d->hfifo, d->fifova, d->fifocpu, 0x20000 + 0x10000ull * (u64)k,
                                                   (hn = note_new(d, &nt)) ? hn : d->hnote, d->dma_class, g, cs,
                                                   (mode & 4) ? d->vaspace : 0))
                ok = 1, d->ac[k].note = hn ? nt : 0;
            else {
                NVOS00 o;
                if (getenv("NVRM_VERBOSE"))
                    fprintf(stderr, "nvrm: COPY%d mode %d: no channel: %s\n", want[n], mode, mine);
                memset(&d->ac[k], 0, sizeof d->ac[k]);
                memset(&o, 0, sizeof o);
                o.hRoot = d->root, o.hObjectParent = d->device, o.hObjectOld = g;
                nv_ioctl(d->fd_ctl, NV_ESC_RM_FREE, &o, sizeof o);
                g = 0;
            }
        }
        why_buf = wb;
        if (!ok) {
            if (why_buf)
                snprintf(why_buf, 256, "%s", save);
            continue;
        }
        if (getenv("NVRM_VERBOSE"))
            fprintf(stderr, "nvrm: COPY%d: a channel in mode %d\n", want[n], mode);
        why_buf = mine;
        memset(&sch, 0, sizeof sch);
        sch.enable = 1;
        if (rm_control(d, g, NVA06C_CTRL_CMD_GPFIFO_SCHEDULE, &sch, sizeof sch)) {
            why_buf = wb;
            if (getenv("NVRM_VERBOSE"))
                fprintf(stderr, "nvrm: COPY%d: not scheduled: %s\n", want[n], mine);
            memset(&d->ac[k], 0, sizeof d->ac[k]);
            continue;
        }
        why_buf = wb;
made:
        mth(&d->ac[k], SUBC_COPY, NVC6C0_SET_OBJECT, 1);
        pb_put(&d->ac[k], d->dma_class);
        d->ac[k].value++;
        sem_release(&d->ac[k], d->ac[k].semva, d->ac[k].value);
        kick(d, &d->ac[k]);
        if (wait_sem(d, d->ac[k].sem, d->ac[k].value, 2000)) {
            if (getenv("NVRM_VERBOSE"))
                fprintf(stderr, "nvrm: COPY%d: its first semaphore release not seen\n", want[n]);
            memset(&d->ac[k], 0, sizeof d->ac[k]);
            continue;
        }
        if (getenv("NVRM_VERBOSE"))
            fprintf(stderr, "nvrm: async copy channel %d on COPY%d\n", k, want[n]);
        k++;
    }
    return k ? 0 : -1; /* (one engine: both directions on it, chan_of) */
}

/* channel ch: 0 compute, 1 host to device, 2 device to host (1 and 2 the same when there is one engine) */
static struct chan *chan_of(struct nvrm_dev *d, int ch)
{
    if (ch == 0)
        return &d->ln[0].c;
    if (ch >= 3)
        return &d->ln[ch - 2].c;
    if (ch == 2 && !d->ac[1].sem)
        return &d->ac[0];
    return &d->ac[ch - 1];
}

int nvrm_async_copy(struct nvrm_dev *d)
{
    if (live(d))
        return 0;
    return ac_make(d) ? 0 : (d->ac[1].sem ? 2 : 1);
}

nvrm_u64 nvrm_chan_done(struct nvrm_dev *d, int ch)
{
    if (!d->started)
        return 0;
    struct chan *c = chan_of(d, ch);
    return c->sem ? *c->sem : 0;
}

int nvrm_chan_wait(struct nvrm_dev *d, int ch, nvrm_u64 v, unsigned ms)
{
    if (!d->started || !v)
        return 0;
    struct chan *c = chan_of(d, ch);
    return c->sem ? wait_sem(d, c->sem, v, ms) : -1;
}

int nvrm_chan_acquire(struct nvrm_dev *d, int ch, int on, nvrm_u64 v)
{
    if (live(d))
        return -1;
    int cc = ch == 0 || ch >= 3; /* (a compute channel waits: lane ch, after its launches so far) */
    if ((ch >= 3 && ch - 2 >= d->nln) || (on >= 3 && on - 2 >= d->nln))
        return -1;
    struct chan *c = chan_of(d, ch), *o = chan_of(d, on);
    if (!c->sem || !o->sem || (cc && d->cap))
        return -1;
    if (*o->sem >= v)
        return 0;
    struct lane *sv = d->L;
    if (cc) {
        d->L = &d->ln[ch ? ch - 2 : 0];
        if (d->L->prev_qmd || d->L->c.pbpos != d->L->c.pbstart) /* (the launches before: on their own) */
            nvrm_submit(d);
    }
    pb_room(d, c, 16);
    /* (the copy engines' semaphores are one word. A compute channel's acquire does not switch its TSG out when it fails:
       that preempted the kernels running, and lost or replayed their work - wrong results and MMU / pushbuffer faults
       with 16 threads' streams copying on the copy engines; NVRM_ACQSW=1: as it was) */
    static int acqsw = -1;
    if (acqsw < 0)
        acqsw = getenv("NVRM_ACQSW") ? atoi(getenv("NVRM_ACQSW")) : 0;
    sem_acquire(c, o->semva, v, on == 0 || on >= 3, !cc || acqsw);
    if (cc)
        d->L->prev_qmd = 0, d->L = sv;
    else
        kick(d, c);
    return 0;
}

static void ce_release(struct nvrm_dev *d, struct chan *c)
{
    c->value++;
    mth(c, SUBC_COPY, NVC6B5_SET_SEMAPHORE_A, 3);
    pb_put(c, (u32)(c->semva >> 32));
    pb_put(c, (u32)c->semva);
    pb_put(c, (u32)c->value);
    mth(c, SUBC_COPY, NVC6B5_LAUNCH_DMA, 1);
    pb_put(c, (1u << 2) /* FLUSH */ | (1u << 3) /* RELEASE_ONE_WORD_SEMAPHORE */);
    c->relpos = c->pbpos;
    kick(d, c);
}

nvrm_u64 nvrm_chan_copy(struct nvrm_dev *d, int ch, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n)
{
    if (live(d))
        return 0;
    struct chan *c = chan_of(d, ch);
    u64 off, step = 1ull << 31;
    if (ch == 0 || !c->sem)
        return fail("no async copy channel"), 0;
    for (off = 0; off < n; off += step) {
        u64 len = n - off < step ? n - off : step;
        pb_room(d, c, 32);
        mth(c, SUBC_COPY, NVC6B5_OFFSET_IN_UPPER, 4);
        pb_put(c, (u32)((src + off) >> 32));
        pb_put(c, (u32)(src + off));
        pb_put(c, (u32)((dst + off) >> 32));
        pb_put(c, (u32)(dst + off));
        mth(c, SUBC_COPY, NVC6B5_LINE_LENGTH_IN, 1);
        pb_put(c, (u32)len);
        mth(c, SUBC_COPY, NVC6B5_LAUNCH_DMA, 1);
        pb_put(c, 2 /* NON_PIPELINED */ | (1u << 7) | (1u << 8) /* pitch, pitch */);
    }
    pb_room(d, c, 16);
    ce_release(d, c);
    return c->value;
}

nvrm_u64 nvrm_chan_record(struct nvrm_dev *d, int ch, nvrm_u64 tsva)
{
    if (ch == 0)
        return nvrm_record(d, tsva);
    if (ch >= 3) {
        if (ch - 2 >= d->nln) /* (not made: nothing on it) */
            return 0;
        struct lane *sv = d->L;
        d->L = &d->ln[ch - 2];
        nvrm_u64 r = record_cur(d, tsva);
        d->L = sv;
        return r;
    }
    if (live(d))
        return 0;
    struct chan *c = chan_of(d, ch);
    if (!c->sem)
        return fail("no async copy channel"), 0;
    pb_room(d, c, 32);
    if (tsva) {
        mth(c, 0, NVC56F_SEM_ADDR_LO, 5);
        pb_put(c, (u32)tsva);
        pb_put(c, (u32)(tsva >> 32));
        pb_put(c, 1);
        pb_put(c, 0);
        pb_put(c, 1 | (1u << 20) | (1u << 24) | (1u << 25));
    }
    ce_release(d, c);
    return c->value;
}

nvrm_u64 nvrm_copy(struct nvrm_dev *d, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n)
{
    if (live(d))
        return 0;
    struct chan *c = &d->dc;
    if (!c->sem)
        return fail("no copy channel"), 0;
    u64 off, step = 1ull << 31;
    for (off = 0; off < n; off += step) {
        u64 len = n - off < step ? n - off : step;
        pb_room(d, c, 32);
        mth(c, SUBC_COPY, NVC6B5_OFFSET_IN_UPPER, 4);
        pb_put(c, (u32)((src + off) >> 32));
        pb_put(c, (u32)(src + off));
        pb_put(c, (u32)((dst + off) >> 32));
        pb_put(c, (u32)(dst + off));
        mth(c, SUBC_COPY, NVC6B5_LINE_LENGTH_IN, 1);
        pb_put(c, (u32)len);
        mth(c, SUBC_COPY, NVC6B5_LAUNCH_DMA, 1);
        pb_put(c, 2 /* NON_PIPELINED */ | (1u << 7) | (1u << 8) /* pitch, pitch */);
    }
    c->value++;
    mth(c, SUBC_COPY, NVC6B5_SET_SEMAPHORE_A, 3);
    pb_put(c, (u32)(c->semva >> 32));
    pb_put(c, (u32)c->semva);
    pb_put(c, (u32)c->value);
    mth(c, SUBC_COPY, NVC6B5_LAUNCH_DMA, 1);
    pb_put(c, (1u << 2) /* FLUSH */ | (1u << 3) /* RELEASE_ONE_WORD_SEMAPHORE */);
    c->relpos = c->pbpos;
    kick(d, c);
    return c->value;
}
