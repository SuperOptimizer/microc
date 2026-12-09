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
#include "../../sass/cubin.h"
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
typedef struct { u32 hObjectError, hObjectEccError, hVASpace, engineType; u8 bIsCallingContextVgpuPlugin; } NV_CHANNEL_GROUP_ALLOC;
typedef struct { u32 hVASpace, flags, subctxId; } NV_CTXSHARE_ALLOC;
typedef struct { u64 base, size; u32 addressSpace, cacheAttrib; } NV_MEMORY_DESC;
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
#define QMD_SLOT 2048u       /* a launch's QMD (384 bytes, then constant bank 0 at +512) */
#define QMD_RING (64u << 20) /* launches in flight: 32768 */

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
};

struct nvrm_dev {
    int fd_ctl, fd_uvm, fd_uvm2, fd_dev, minor;
    u32 root, device, subdevice, virtmem, vaspace, usermode, group, ctxshare;
    u32 compute_class, gpfifo_class, dma_class, usermode_class;
    u32 sm_version, gpcs, tpc_per_gpc, sm_per_tpc, warps_per_sm;
    volatile u32 *mmio;
    nv_uuid uuid;
    u64 lmem_va, lmem_per_tpc, lmem_size;
    struct chan cc, dc;  /* compute, copy */
    u8 *qmd;             /* ring of QMD slots (host memory) */
    u64 qmdva;
    u32 qmdpos;
    u8 *prev_qmd;        /* the last launch of the submission being built: the next one chains to it */
    u8 prev_shadow[384], build[QMD_SLOT]; /* (QMDs are made in CPU memory and copied: the slots are write-combined VRAM,
                                             where a read costs a PCIe round trip) */
    struct nvrm_graph *cap; /* being captured into, or 0 */
    char desc[256], drv[64];
    u64 lo_next, hi_next; /* address bump allocators: below 2^40 (the CPU maps it), above */
};

struct nvrm_graph {
    u8 *qmd;           /* its QMDs and bank-0 blocks (VRAM, the CPU's write-combined mapping), kept for every replay */
    u64 qmdva;
    u32 qpos, qcap;
    struct chan ch;    /* (only the command-buffer fields: its own commands, sent whole at each replay) */
    u32 vpos;          /* the dword of the semaphore value in them */
    u64 last;          /* the value its last replay releases */
    int n;             /* launches */
};

struct nvrm_kernel {
    u64 image_va;
    u8 *image;
    u64 prog_off, prog_size;
    u32 regs, shmem, slm, cb0size, barriers;
    u8 cb0init[0x380];   /* .nv.constant0's bytes, if any (driver's part is set at launch) */
    int ncb;
    struct { int idx; u64 off, size; } cb[8]; /* other constant banks in the image */
};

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
static int gpu_map(struct nvrm_dev *d, u32 h, u64 size, u64 va)
{
    UVM_CREATE_EXTERNAL_RANGE_PARAMS r;
    NVOS46 m;
    static UVM_MAP_EXTERNAL_ALLOCATION_PARAMS x;
    memset(&r, 0, sizeof r);
    r.base = va;
    r.length = size;
    if (uvm(d, d->fd_uvm, UVM_CREATE_EXTERNAL_RANGE, &r, &r.rmStatus))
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

static u64 va_take(struct nvrm_dev *d, u64 size, u64 align, int low)
{
    u64 *n = low ? &d->lo_next : &d->hi_next, v = (*n + align - 1) & ~(align - 1);
    *n = v + size;
    return v;
}

static u32 alloc_obj(struct nvrm_dev *d, u64 size, int sysmem, u64 page, int contig)
{
    NV_MEMORY_ALLOCATION_PARAMS p;
    memset(&p, 0, sizeof p);
    p.owner = d->root;
    p.type = sysmem ? 13 /* NOTIFIER */ : 0 /* IMAGE */;
    p.flags = 0x8000 /* MAP_NOT_REQUIRED */ | 0x100 /* ALIGNMENT_FORCE */ | 0x1 /* IGNORE_BANK_PLACEMENT */ |
              (sysmem ? 0 : 0x10000 /* PERSISTENT_VIDMEM */);
    p.attr = ((contig ? 2u : 3u) << 27) /* PHYSICALITY */ | (page > 4096 ? 3u << 23 : 0) /* PAGE_SIZE_HUGE */ |
             (sysmem ? 1u << 25 : 0) /* LOCATION_PCI */;
    p.attr2 = ((sysmem ? 2u : 1u) << 2) /* GPU_CACHEABLE */ | (page > 4096 ? 1u << 20 : 0) /* HUGE_2MB */ | 1 /* PREFER_NO_ZBC */;
    p.format = 6;
    p.size = size;
    p.alignment = page;
    p.limit = size - 1;
    return rm_alloc(d, d->device, sysmem ? NV01_MEMORY_SYSTEM : NV1_MEMORY_USER, &p, sizeof p);
}

/* memory with its object handle (*h) */
static void *alloc_h(struct nvrm_dev *d, size_t size, int kind, u64 *va, u32 *h, u32 mapflags)
{
    u64 page = kind == NVRM_HOST ? 4096 : size >= (8u << 20) ? (2u << 20) : 4096;
    u64 sz = (size + page - 1) & ~(page - 1), v;
    void *cpu = 0;
    *va = 0;
    v = va_take(d, sz, page, kind != NVRM_VRAM);
    if (kind == NVRM_HOST) {
        static u32 next_h = 0xcf000000; /* (the handle of an OS descriptor is the client's choice) */
        NVOS02_FD m;
        cpu = mmap((void *)(size_t)v, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (cpu == MAP_FAILED || (u64)(size_t)cpu != v) {
            fail("host mmap at 0x%llx: %s", v, strerror(errno));
            return 0;
        }
        memset(&m, 0, sizeof m);
        m.p.hRoot = d->root;
        m.p.hObjectParent = d->device;
        m.p.hObjectNew = ++next_h;
        m.p.hClass = NV01_MEMORY_SYSTEM_OS_DESCRIPTOR;
        m.p.flags = (1u << 4) /* NONCONTIGUOUS */ | (1u << 12) /* COHERENCY_CACHED */ | (1u << 30) /* MAPPING_NO_MAP */;
        m.p.pMemory = v;
        m.p.limit = sz - 1;
        m.fd = -1;
        if (nv_ioctl(d->fd_dev, NV_ESC_RM_ALLOC_MEMORY, &m, sizeof m) < 0 || m.p.status) {
            fail("host memory descriptor: status 0x%x errno %d", m.p.status, errno);
            return 0;
        }
        *h = m.p.hObjectNew;
    } else {
        if (!(*h = alloc_obj(d, sz, 0, page, mapflags != 0)))
            return 0;
        if (kind == NVRM_VRAM_MAPPED && !(cpu = cpu_map(d, *h, sz, v, mapflags, 0)))
            return 0;
    }
    if (gpu_map(d, *h, sz, v))
        return 0;
    *va = v;
    return cpu;
}

void *nvrm_alloc(struct nvrm_dev *d, size_t size, int kind, nvrm_u64 *va)
{
    u32 h;
    return alloc_h(d, size, kind, va, &h, kind == NVRM_VRAM_MAPPED ? 2u << 23 /* WRITECOMBINED */ : 0);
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

static void sem_release(struct chan *c, u64 va, u64 v)
{
    mth(c, 0, NVC56F_SEM_ADDR_LO, 5);
    pb_put(c, (u32)va);
    pb_put(c, (u32)(va >> 32));
    pb_put(c, (u32)v);
    pb_put(c, (u32)(v >> 32));
    pb_put(c, 1 /* RELEASE */ | (1u << 20) /* RELEASE_WFI */ | (1u << 24) /* PAYLOAD 64 bit */);
    mth(c, 0, NVC56F_NON_STALL_INTERRUPT, 1);
    pb_put(c, 0);
    c->relpos = c->pbpos;
}

static void kick(struct nvrm_dev *d, struct chan *c)
{
    u64 va = c->pbva + 4ull * c->pbstart, len = c->pbpos - c->pbstart;
    if (!len)
        return;
    if (c->put >= GPFIFO_ENTRIES - 2) /* (the ring is full: wait for the GPU to be done with the oldest entry) */
        while (*c->sem < c->entval[(c->put - (GPFIFO_ENTRIES - 2)) % GPFIFO_ENTRIES])
            ;
    c->entval[c->put % GPFIFO_ENTRIES] = c->value + (c->relpos != c->pbpos);
    c->ring[c->put % GPFIFO_ENTRIES] = va | (len << 42) | (1ull << 41);
    c->put++;
    __sync_synchronize(); /* (the entry and the commands before GPPut; sfence for the write-combined ring) */
    *c->gpput = c->put % GPFIFO_ENTRIES;
    __sync_synchronize();
    d->mmio[0x90 / 4] = c->token;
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
    while (*c->sem < c->value)
        ;
    c->pbpos = c->pbstart = 0;
}

static int chan_new(struct nvrm_dev *d, struct chan *c, u32 gpfifo_h, u64 gpfifo_va, u8 *gpfifo_cpu, u64 off,
                    u32 notifier, u32 engine_cls)
{
    NV_CHANNEL_ALLOC p;
    u32 tok[1];
    UVM_REGISTER_CHANNEL_PARAMS rc;
    u32 hpb;
    memset(&p, 0, sizeof p);
    p.hObjectError = notifier;
    p.hObjectBuffer = gpfifo_h;
    p.gpFifoOffset = gpfifo_va + off;
    p.gpFifoEntries = GPFIFO_ENTRIES;
    p.hContextShare = d->ctxshare;
    p.hUserdMemory[0] = gpfifo_h;
    p.userdOffset[0] = off + GPFIFO_ENTRIES * 8;
    if (!(c->h = rm_alloc(d, d->group, d->gpfifo_class, &p, sizeof p)))
        return -1;
    if (!rm_alloc(d, c->h, engine_cls, 0, 0))
        return -1;
    tok[0] = 0xffffffff;
    if (rm_control(d, c->h, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, tok, sizeof tok))
        return -1;
    c->token = tok[0];
    memset(&rc, 0, sizeof rc);
    rc.gpuUuid = d->uuid;
    rc.rmCtrlFd = d->fd_ctl;
    rc.hClient = d->root;
    rc.hChannel = c->h;
    rc.base = va_take(d, 0x4000000, 4096, 1);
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
    return 0;
}

const char *nvrm_desc(struct nvrm_dev *d) { return d->desc; }

int nvrm_open(int ordinal, struct nvrm_dev **out, char *why)
{
    static nv_card_info cards[64];
    struct nvrm_dev *d = calloc(1, sizeof *d);
    int i, n = 0, idx = -1;
    u32 *classes, ncls;
    why_buf = why;
    *out = 0;
    if (!d)
        return fail("out of memory");
    d->lo_next = 0x1000000000ull;
    d->hi_next = 0x10000000000ull;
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
    }
    if (!(d->usermode = rm_alloc(d, d->subdevice, d->usermode_class, 0, 0)))
        return -1;
    if (!(d->mmio = cpu_map(d, d->usermode, 0x10000, 0, 0, 0)))
        return -1;
    if (query_gr(d))
        return -1;
    {
        NV_VASPACE_ALLOC vp;
        UVM_REGISTER_GPU_PARAMS rg;
        UVM_REGISTER_GPU_VASPACE_PARAMS rv;
        static struct { u32 index, flags, length; u8 data[256]; } gid;
        memset(&vp, 0, sizeof vp);
        vp.vaBase = 0x1000;
        vp.vaSize = 0x1fffffb000000ull;
        vp.flags = (1u << 6) /* ENABLE_PAGE_FAULTING */ | (1u << 3) /* IS_EXTERNALLY_OWNED */;
        if (!(d->vaspace = rm_alloc(d, d->device, FERMI_VASPACE_A, &vp, sizeof vp)))
            return -1;
        memset(&gid, 0, sizeof gid);
        gid.flags = 2; /* FORMAT_BINARY */
        gid.length = 16;
        if (rm_control(d, d->subdevice, NV2080_CTRL_CMD_GPU_GET_GID_INFO, &gid, sizeof gid))
            return -1;
        memcpy(d->uuid.uuid, gid.data, 16);
        memset(&rg, 0, sizeof rg);
        rg.gpu_uuid = d->uuid;
        rg.rmCtrlFd = -1;
        if (uvm(d, d->fd_uvm, UVM_REGISTER_GPU, &rg, &rg.rmStatus))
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
        noteva = va_take(d, 1u << 20, 4096, 0);
        if (gpu_map(d, hnote, 1u << 20, noteva))
            return -1;
        if (chan_new(d, &d->cc, hfifo, fifova, fifocpu, 0, hnote, d->compute_class) ||
            chan_new(d, &d->dc, hfifo, fifova, fifocpu, 0x10000, hnote, d->dma_class))
            return -1;
        memset(&sch, 0, sizeof sch);
        sch.enable = 1;
        if (rm_control(d, d->group, NVA06C_CTRL_CMD_GPFIFO_SCHEDULE, &sch, sizeof sch))
            return -1;
    }
    /* local memory (the stack): 0x400 bytes a thread for every warp the GPU holds */
    {
        u64 slm = 0x400;
        d->lmem_per_tpc = ((slm * 32 + 0x1ff) & ~0x1ffull) * d->warps_per_sm * d->sm_per_tpc;
        d->lmem_per_tpc = (d->lmem_per_tpc + 0x7fff) & ~0x7fffull;
        d->lmem_size = d->lmem_per_tpc * d->tpc_per_gpc * d->gpcs;
        if (!nvrm_alloc(d, d->lmem_size, NVRM_VRAM, &d->lmem_va) && !d->lmem_va)
            return -1;
    }
    /* QMDs and constant banks in VRAM (written through the CPU's write-combined mapping): the GPU fetches a chained
       QMD after the previous one is done, and from host memory that is a PCIe round trip a launch (measured: 1.86
       against 0.67 us an empty kernel); NVRM_QMDHOST=1 puts them in host memory */
    if (!(d->qmd = nvrm_alloc(d, QMD_RING, getenv("NVRM_QMDHOST") ? NVRM_HOST : NVRM_VRAM_MAPPED, &d->qmdva)))
        return -1;
    {
        struct chan *c = &d->cc;
        mth(c, SUBC_COMPUTE, NVC6C0_SET_OBJECT, 1);
        pb_put(c, d->compute_class);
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
        c->value++;
        sem_release(c, c->semva, c->value);
        kick(d, c);
        mth(&d->dc, SUBC_COPY, NVC6C0_SET_OBJECT, 1);
        pb_put(&d->dc, d->dma_class);
        d->dc.value++;
        sem_release(&d->dc, d->dc.semva, d->dc.value);
        kick(d, &d->dc);
        if (nvrm_wait(d, d->cc.value, 2000) || nvrm_copy_wait(d, d->dc.value, 2000))
            return fail("the channels' set-up did not complete (compute sem %llu copy sem %llu)", *d->cc.sem, *d->dc.sem);
    }
    snprintf(d->desc, sizeof d->desc,
             "sm_version 0x%x, %u GPCs x %u TPCs x %u SMs, %u warps/SM; compute 0x%x, gpfifo 0x%x, copy 0x%x, usermode 0x%x; "
             "driver %s; /dev/nvidia%d",
             d->sm_version, d->gpcs, d->tpc_per_gpc, d->sm_per_tpc, d->warps_per_sm, d->compute_class, d->gpfifo_class,
             d->dma_class, d->usermode_class, d->drv, d->minor);
    *out = d;
    return 0;
}

void nvrm_close(struct nvrm_dev *d)
{
    /* (the client's objects go with the fds) */
    close(d->fd_dev);
    close(d->fd_uvm2);
    close(d->fd_uvm);
    close(d->fd_ctl);
}

/* ---- kernels ---- */
struct nvrm_kernel *nvrm_load(struct nvrm_dev *d, const void *img, size_t len, const char *name, char *why)
{
    struct cubin c;
    struct nvrm_kernel *k = calloc(1, sizeof *k);
    char err[256], nm[300];
    int i, j, text = -1, symtab = -1, nsym;
    u64 *secoff, size = 0;
    struct cu_sym *syms = 0;
    int kidx = -1;
    why_buf = why;
    if (cubin_read(img, len, &c, err))
        return fail("cubin: %s", err), (struct nvrm_kernel *)0;
    secoff = calloc(c.nsec, sizeof *secoff);
    /* the image: the allocated sections with bytes, each 128-aligned */
    for (i = 0; i < c.nsec; i++) {
        struct cu_sec *s = &c.sec[i];
        secoff[i] = ~0ull;
        if (s->type == CU_SHT_SYMTAB)
            symtab = i;
        if (!(s->flags & CU_SHF_ALLOC) || s->type == CU_SHT_NOBITS || !s->size)
            continue;
        size = (size + 127) & ~127ull;
        secoff[i] = size;
        size += s->size;
    }
    size = ((size + 4095) & ~4095ull) + 4096; /* (prefetch past the end must not fault) */
    snprintf(nm, sizeof nm, ".text.%s", name);
    text = cubin_find(&c, nm);
    if (text < 0)
        return fail("no %s in the cubin", nm), (struct nvrm_kernel *)0;
    if (!(k->image = nvrm_alloc(d, size, NVRM_VRAM_MAPPED, &k->image_va)))
        return 0;
    for (i = 0; i < c.nsec; i++)
        if (secoff[i] != ~0ull)
            memcpy(k->image + secoff[i], c.sec[i].data, c.sec[i].size);
    k->prog_off = secoff[text];
    k->prog_size = c.sec[text].size;
    k->regs = (c.sec[text].info >> 24) & 0xff; /* sh_info's top byte: the register count */
    k->barriers = (c.sec[text].flags >> 20) & 0x1f;
    k->shmem = 0x400;
    k->slm = 0;
    k->cb0size = 0x380;
    if (symtab >= 0) {
        syms = calloc(4096, sizeof *syms);
        nsym = cubin_syms(&c, symtab, syms, 4096);
        for (j = 0; j < nsym; j++)
            if (syms[j].name && !strcmp(syms[j].name, name))
                kidx = j;
        /* relocations into the image: the absolute addresses of symbols */
        for (i = 0; i < c.nsec; i++) {
            struct cu_rela r[256];
            int nr, t;
            u8 *at;
            if ((c.sec[i].type != CU_SHT_RELA && c.sec[i].type != CU_SHT_REL) || secoff[c.sec[i].info] == ~0ull)
                continue;
            nr = cubin_relas(&c.sec[i], r, 256);
            for (t = 0; t < nr; t++) {
                u64 a = syms[r[t].sym].value + r[t].addend, v;
                if (syms[r[t].sym].shndx && secoff[syms[r[t].sym].shndx] != ~0ull)
                    a += k->image_va + secoff[syms[r[t].sym].shndx];
                at = k->image + secoff[c.sec[i].info] + r[t].off;
                if (r[t].type == 2)
                    memcpy(at, &a, 8);
                else if (r[t].type == 0x38 || r[t].type == 0x39) {
                    v = r[t].type == 0x38 ? (u32)a : (u32)(a >> 32);
                    memcpy(at + 4, &v, 4);
                } else
                    return fail("relocation type 0x%x not done", r[t].type), (struct nvrm_kernel *)0;
            }
        }
    }
    for (i = 0; i < c.nsec; i++) {
        struct cu_sec *s = &c.sec[i];
        const char *sn = s->name ? s->name : "";
        if (!strncmp(sn, ".nv.shared.", 11) && !strcmp(sn + 11, name))
            k->shmem = (0x400 + s->size + 127) & ~127u;
        else if (!strncmp(sn, ".nv.constant", 12)) {
            char *e;
            int idx = (int)strtol(sn + 12, &e, 10);
            if (*e != '.' || strcmp(e + 1, name))
                if (*e) /* (.nv.constantN without a kernel: the module's own bank) */
                    continue;
            if (idx == 0) {
                k->cb0size = s->size > k->cb0size ? (u32)s->size : k->cb0size;
                if (s->data)
                    memcpy(k->cb0init, s->data, s->size < 0x380 ? s->size : 0x380);
            } else if (k->ncb < 8 && secoff[i] != ~0ull) {
                k->cb[k->ncb].idx = idx;
                k->cb[k->ncb].off = secoff[i];
                k->cb[k->ncb].size = s->size;
                k->ncb++;
            }
        } else if (!strcmp(sn, ".nv.info") || (!strncmp(sn, ".nv.info.", 9) && !strcmp(sn + 9, name))) {
            struct cu_attr a[512];
            int na = cubin_attrs(s, a, 512), t;
            for (t = 0; t < na; t++) {
                u32 w0 = 0, w1 = 0;
                if (a[t].fmt == 4 && a[t].val >= 8) {
                    memcpy(&w0, a[t].payload, 4);
                    memcpy(&w1, a[t].payload + 4, 4);
                }
                if (a[t].attr == 0x2f && (int)w0 == kidx)
                    k->regs = w1;
                else if ((a[t].attr == 0x12 || a[t].attr == 0x11) && (int)w0 == kidx &&
                         w1 > k->slm)
                    k->slm = w1;
            }
        }
    }
    k->slm = (k->slm + 15) & ~15u;
    if (k->slm > 0x400)
        return fail("%s: %u bytes of stack a thread, the spike reserves 0x400", name, k->slm), (struct nvrm_kernel *)0;
    if (!k->regs)
        k->regs = 32;
    free(syms);
    free(secoff);
    cubin_free(&c);
    return k;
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
    struct chan *c = &d->cc;
    u8 *q;
    u32 *cb;
    u64 qva, cbva, prog = k->image_va + k->prog_off, cbsize;
    unsigned smem_cfg;
    int i;
    if (0x380 + psize > QMD_SLOT - 512)
        return fail("parameters of %u bytes", psize);
    u8 *slot;
    struct chan *pc = c; /* where the commands go: the channel's buffer, or a graph's being captured */
    q = d->build;
    if (d->cap) {
        struct nvrm_graph *g = d->cap;
        if (g->qpos + QMD_SLOT > g->qcap)
            return fail("graph full: %d launches", g->n);
        slot = g->qmd + g->qpos;
        qva = g->qmdva + g->qpos;
        g->qpos += QMD_SLOT;
        g->n++;
        pc = &g->ch;
    } else {
        static unsigned stride;
        if (!stride)
            stride = getenv("NVRM_QSTRIDE") ? (unsigned)atoi(getenv("NVRM_QSTRIDE")) : QMD_SLOT;
        if (d->qmdpos + 65536 > QMD_RING)
            d->qmdpos = 0; /* (the spike: launches in flight stay under QMD_RING / QMD_SLOT) */
        slot = d->qmd + d->qmdpos;
        qva = d->qmdva + d->qmdpos;
        d->qmdpos += stride;
    }
    cb = (u32 *)(q + 512);
    cbva = qva + 512;
    memset(q, 0, 384);
    memcpy(cb, k->cb0init, 0x380);
    cb[188] = (u32)SHARED_WINDOW, cb[189] = (u32)(SHARED_WINDOW >> 32);
    cb[190] = (u32)LOCAL_WINDOW, cb[191] = (u32)(LOCAL_WINDOW >> 32);
    cb[0x360 / 4] = block[0], cb[0x364 / 4] = block[1], cb[0x368 / 4] = block[2];
    cb[0x370 / 4] = grid[0], cb[0x374 / 4] = grid[1], cb[0x378 / 4] = grid[2];
    cb[223] = 0xfffdc0;
    memcpy((u8 *)cb + 0x380, params, psize);
    cbsize = (0x380 + psize + 255) & ~255u;
    if (cbsize < k->cb0size)
        cbsize = (k->cb0size + 255) & ~255u;
    smem_cfg = (k->shmem <= 32768 ? 32 : k->shmem <= 65536 ? 64 : 100) * 1024 / 4096 + 1;
    qf(q, 471, 468, 5);            /* QMD_MAJOR_VERSION */
    qf(q, 153, 151, 2);            /* QMD_TYPE GRID_CTA */
    qf(q, 149, 144, 0x3f);         /* QMD_GROUP_ID */
    qf(q, 1136, 1128, k->regs);    /* REGISTER_COUNT */
    qf(q, 1141, 1137, k->barriers ? k->barriers : 1); /* BARRIER_COUNT */
    qf(q, 1162, 1152, k->shmem >> 7); /* SHARED_MEMORY_SIZE_SHIFTED7 */
    qf(q, 1215, 1200, 0x400 >> 4); /* SHADER_LOCAL_MEMORY_HIGH_SIZE_SHIFTED4 (what lmem was sized for) */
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
    qf(q, 1180, 1175, smem_cfg);   /* TARGET_.. */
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
    static int chain = -1;
    if (chain < 0) /* NVRM_CHAIN (measuring): 1 dependent QMDs, 0 WAIT_FOR_IDLE between launches, 2 nothing (unordered) */
        chain = getenv("NVRM_CHAIN") ? atoi(getenv("NVRM_CHAIN")) : 1;
    if (d->prev_qmd && chain != 1) {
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
    } else if (d->prev_qmd) { /* after the previous launch of this submission: it schedules this one when done */
        qf(d->prev_shadow, 415, 384, qva >> 8); /* DEPENDENT_QMD0_POINTER */
        qf(d->prev_shadow, 339, 337, 1);        /* DEPENDENT_QMD0_ACTION QMD_SCHEDULE */
        qf(d->prev_shadow, 340, 340, 1);        /* DEPENDENT_QMD0_PREFETCH */
        qf(d->prev_shadow, 336, 336, 1);        /* DEPENDENT_QMD0_ENABLE */
    } else {
        if (pc == c)
            pb_room(d, c, 64);
        mth(pc, SUBC_COMPUTE, NVC6C0_INVALIDATE_SHADER_CACHES_NO_WFI, 1);
        pb_put(pc, 1 | (1u << 4) | (1u << 12));
        mth(pc, SUBC_COMPUTE, NVC6C0_SEND_PCAS_A, 1);
        pb_put(pc, (u32)(qva >> 8));
        mth(pc, SUBC_COMPUTE, NVC6C0_SEND_SIGNALING_PCAS2_B, 1);
        pb_put(pc, 9); /* PREFETCH_SCHEDULE */
    }
    if (d->prev_qmd && chain == 1)
        memcpy(d->prev_qmd + 32, d->prev_shadow + 32, 32); /* (the dependent-QMD words: bits 256..511) */
    memcpy(slot, q, 512 + cbsize);
    memcpy(d->prev_shadow, q, 384);
    d->prev_qmd = slot;
    return 0;
}

nvrm_u64 nvrm_submit(struct nvrm_dev *d)
{
    struct chan *c = &d->cc;
    pb_room(d, c, 16);
    c->value++;
    sem_release(c, c->semva, c->value);
    kick(d, c);
    d->prev_qmd = 0;
    return c->value;
}

/* ---- graphs: launches captured once into QMDs of their own (chained) and a command buffer of their own; a replay
   patches the semaphore value and sends that buffer as one GPFIFO entry with one doorbell, nothing else ---- */
struct nvrm_graph *nvrm_graph_begin(struct nvrm_dev *d, int max_launches)
{
    struct nvrm_graph *g = calloc(1, sizeof *g);
    u32 h;
    if (!g)
        return 0;
    if (d->prev_qmd) /* (what was launched before goes first, on its own) */
        nvrm_submit(d);
    g->qcap = (u32)max_launches * QMD_SLOT;
    if (!(g->qmd = alloc_h(d, g->qcap, NVRM_VRAM_MAPPED, &g->qmdva, &h, 2u << 23)))
        return free(g), (struct nvrm_graph *)0;
    if (!(g->ch.pb = alloc_h(d, 65536, NVRM_HOST, &g->ch.pbva, &h, 0)))
        return free(g), (struct nvrm_graph *)0;
    d->cap = g;
    return g;
}

int nvrm_graph_end(struct nvrm_dev *d, struct nvrm_graph *g)
{
    struct chan *c = &d->cc;
    if (d->prev_qmd) /* (the last QMD's chain words: written when the next launch came, there is none) */
        d->prev_qmd = 0;
    g->vpos = g->ch.pbpos + 3;
    sem_release(&g->ch, c->semva, 0);
    d->cap = 0;
    return 0;
}

nvrm_u64 nvrm_graph_launch(struct nvrm_dev *d, struct nvrm_graph *g)
{
    struct chan *c = &d->cc;
    if (d->prev_qmd)
        nvrm_submit(d);
    if (c->pbpos != c->pbstart)
        kick(d, c);
    while (*c->sem < g->last) /* (its commands are about to change: the last replay must have been read) */
        ;
    c->value++;
    g->ch.pb[g->vpos] = (u32)c->value;
    g->ch.pb[g->vpos + 1] = (u32)(c->value >> 32);
    if (c->put >= GPFIFO_ENTRIES - 2)
        while (*c->sem < c->entval[(c->put - (GPFIFO_ENTRIES - 2)) % GPFIFO_ENTRIES])
            ;
    c->entval[c->put % GPFIFO_ENTRIES] = c->value;
    c->ring[c->put % GPFIFO_ENTRIES] = g->ch.pbva | ((u64)g->ch.pbpos << 42) | (1ull << 41);
    c->put++;
    __sync_synchronize();
    *c->gpput = c->put % GPFIFO_ENTRIES;
    __sync_synchronize();
    d->mmio[0x90 / 4] = c->token;
    g->last = c->value;
    return c->value;
}

static int wait_sem(volatile u64 *s, u64 v, unsigned ms)
{
    struct timespec t0, t;
    unsigned spins = 0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (*s < v) {
        if (++spins % 4096 == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t);
            if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 > ms)
                return -1;
        }
    }
    return 0;
}

int nvrm_wait(struct nvrm_dev *d, nvrm_u64 v, unsigned ms) { return wait_sem(d->cc.sem, v, ms); }
nvrm_u64 nvrm_done(struct nvrm_dev *d) { return *d->cc.sem; }
int nvrm_copy_wait(struct nvrm_dev *d, nvrm_u64 v, unsigned ms) { return wait_sem(d->dc.sem, v, ms); }

nvrm_u64 nvrm_copy(struct nvrm_dev *d, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n)
{
    struct chan *c = &d->dc;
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
