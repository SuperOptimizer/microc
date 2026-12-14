/* kfd.c - AMD GPUs through /dev/kfd (kfd.h). */
#include "kfd.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

typedef unsigned int u32;
typedef unsigned long long u64;

/* ---- linux/kfd_ioctl.h (uapi), the parts used ---- */
struct kfd_version { u32 major, minor; };
struct kfd_create_queue {
    u64 ring_base_address, write_pointer_address, read_pointer_address, doorbell_offset;
    u32 ring_size, gpu_id, queue_type, queue_percentage, queue_priority, queue_id;
    u64 eop_buffer_address, eop_buffer_size, ctx_save_restore_address;
    u32 ctx_save_restore_size, ctl_stack_size, sdma_engine_id, metadata_ring_size;
};
struct kfd_destroy_queue { u32 queue_id, pad; };
struct kfd_apertures { u64 lds_base, lds_limit, scratch_base, scratch_limit, gpuvm_base, gpuvm_limit; u32 gpu_id, pad; };
struct kfd_apertures_new { u64 ptr; u32 n, pad; };
struct kfd_acquire_vm { u32 drm_fd, gpu_id; };
struct kfd_alloc { u64 va_addr, size, handle, mmap_offset; u32 gpu_id, flags; };
struct kfd_free { u64 handle; };
struct kfd_map { u64 handle, devices; u32 n_devices, n_success; };
struct kfd_runtime_enable { u64 r_debug; u32 mode_mask, capabilities_mask; };
struct kfd_memory_policy { u64 alt_base, alt_size; u32 gpu_id, default_policy, alt_policy, misc; };

#define KIOC(dir, nr, sz) (((unsigned long)(dir) << 30) | ((unsigned long)(sz) << 16) | ('K' << 8) | (nr))
#define KR 2u
#define KW 1u
#define IOC_GET_VERSION KIOC(KR, 0x01, sizeof(struct kfd_version))
#define IOC_CREATE_QUEUE KIOC(KR | KW, 0x02, sizeof(struct kfd_create_queue))
#define IOC_DESTROY_QUEUE KIOC(KR | KW, 0x03, sizeof(struct kfd_destroy_queue))
#define IOC_APERTURES_NEW KIOC(KR | KW, 0x14, sizeof(struct kfd_apertures_new))
#define IOC_ACQUIRE_VM KIOC(KW, 0x15, sizeof(struct kfd_acquire_vm))
#define IOC_ALLOC KIOC(KR | KW, 0x16, sizeof(struct kfd_alloc))
#define IOC_FREE KIOC(KW, 0x17, sizeof(struct kfd_free))
#define IOC_MAP KIOC(KR | KW, 0x18, sizeof(struct kfd_map))
#define IOC_UNMAP KIOC(KR | KW, 0x19, sizeof(struct kfd_map))
#define IOC_SET_MEMORY_POLICY KIOC(KW, 0x04, sizeof(struct kfd_memory_policy))
#define IOC_RUNTIME_ENABLE KIOC(KR | KW, 0x25, sizeof(struct kfd_runtime_enable))
/* events: a memory event (HSA_EVENTTYPE_MEMORY) is signalled on the process's GPU page faults */
struct kfd_create_event { u64 page_offset; u32 trigger_data, type, auto_reset, node_id, event_id, slot_index; };
struct kfd_event_data { u32 not_present, read_only, no_execute, imprecise; u64 va; u32 gpu_id, error_type; u64 ext; u32 event_id, pad; };
struct kfd_wait_events { u64 events_ptr; u32 num_events, wait_for_all, timeout, wait_result; };
#define IOC_CREATE_EVENT KIOC(KR | KW, 0x08, sizeof(struct kfd_create_event))
#define IOC_WAIT_EVENTS KIOC(KR | KW, 0x0C, sizeof(struct kfd_wait_events))
static int faulted(struct amd_dev *d);
/* the kernel of each recent dispatch (amd.c sets it), for a fault's message */
const char *amd_dispatch_names[1024];
unsigned long long amd_dispatch_args[1024][16];   /* each dispatch's kernel arguments as given (amd.c) */
const void *amd_dispatch_ka[1024];
unsigned amd_dispatch_nka[1024], amd_dispatch_grid[1024][2];

#define MEM_VRAM (1u << 0)
#define MEM_GTT (1u << 1)
#define MEM_USERPTR (1u << 2)
#define MEM_WRITABLE (1u << 31)
#define MEM_EXECUTABLE (1u << 30)
#define MEM_PUBLIC (1u << 29)
#define MEM_NO_SUBSTITUTE (1u << 28)
#define MEM_COHERENT (1u << 26)
#define MEM_UNCACHED (1u << 25)

#define MMAP_TYPE_DOORBELL (3ull << 62)
#define MMAP_GPU_ID(id) ((u64)(id) << 46)

/* ---- the HSA runtime's queue and signal (amd_hsa_queue.h, amd_hsa_signal.h) ---- */
struct amd_queue_t { /* 256 bytes, 64-aligned */
    u32 type, features;
    u64 base_address, doorbell_signal;
    u32 size, reserved1;
    u64 id;
    u32 caps, reserved2[3];
    volatile u64 write_dispatch_id; /* 56 */
    u32 group_segment_aperture_base_hi, private_segment_aperture_base_hi, max_cu_id, max_wave_id;
    volatile u64 max_legacy_doorbell_dispatch_id_plus_1;
    volatile u32 legacy_doorbell_lock;
    u32 reserved3[9];
    volatile u64 read_dispatch_id; /* 128 */
    u32 read_dispatch_id_field_base_byte_offset, compute_tmpring_size, scratch_resource_descriptor[4];
    u64 scratch_backing_memory_location, scratch_backing_memory_byte_size;
    u32 scratch_wave64_lane_byte_size, queue_properties;
    u32 reserved4[18];
};

struct amd_signal_t { /* 64 bytes, 64-aligned */
    long long kind;          /* 1: user */
    volatile long long value;
    u64 event_mailbox_ptr;
    u32 event_id, reserved1;
    u64 start_ts, end_ts;
    u64 queue_ptr;
    u32 reserved3[2];
};

struct aql_dispatch { /* hsa_kernel_dispatch_packet_t */
    unsigned short header, setup, wgx, wgy, wgz, reserved0;
    u32 gx, gy, gz, private_segment_size, group_segment_size;
    u64 kernel_object, kernarg_address, reserved2, completion_signal;
};

struct amd_queue {
    struct amd_dev *d;
    u32 queue_id;
    struct amd_queue_t *aq; /* its own page */
    struct aql_dispatch *ring;
    u32 nslot;              /* packets in the ring, a power of 2 */
    volatile u64 *doorbell;
    struct amd_signal_t *sig; /* counts down from SIG0 by one per finished dispatch */
    u64 submitted;
    void *eop, *cwsr;
    pthread_mutex_t lock;
};
#define SIG0 (1ll << 62)

static int kfd = -1;
static struct amd_dev *devs;
static int ndev;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  /* the device list and the allocations */
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER; /* making queues */
static char why_buf[256];

/* the allocations, to find a pointer's (sorted by address) */
struct alloc {
    u64 va, size, handle;
    struct amd_dev *d;
};
static struct alloc *allocs;
static int nalloc, capalloc;
/* the last allocations freed, and the dispatch count then (for a fault's report: memory freed under a kernel) */
static struct freed { u64 va, size; long long done, sub; } freed[256];
static unsigned nfreed;

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do
        r = ioctl(fd, req, arg);
    while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}

static int read_props(unsigned node, const char *file, char *buf, int cap)
{
    char path[128];
    int fd, n;
    snprintf(path, sizeof path, "/sys/class/kfd/kfd/topology/nodes/%u/%s", node, file);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    n = (int)read(fd, buf, (size_t)cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = 0;
    return n;
}

static u64 prop(const char *text, const char *key)
{
    size_t k = strlen(key);
    const char *p = text;
    while (*p) {
        if (!strncmp(p, key, k) && p[k] == ' ')
            return strtoull(p + k + 1, 0, 10);
        p = strchr(p, '\n');
        if (!p)
            break;
        p++;
    }
    return 0;
}

/* the sizes kfd_queue_ctx_save_restore_size computes for a node */
static void cwsr_sizes(struct amd_dev *d)
{
    u32 g = d->gfxv, cu = d->simd_count / d->simd_per_cu / (d->num_xcc ? d->num_xcc : 1), waves = 0;
    u32 vgpr = 0x40000, sgpr = 0x4000, lds = 0x10000, hwreg = 0x1000, wg, ctl;
    if (g == 90402 || g == 90010 || g == 90008 || g == 90500)
        vgpr = 0x80000;
    else if (g == 110000 || g == 110001 || g == 110501 || g == 120000 || g == 120001)
        vgpr = 0x60000;
    else if (g == 120500 || g == 120501)
        vgpr = 0x80000, sgpr = 0x8000, hwreg = 0x8000;
    if (g == 90500 || g == 120500 || g == 120501)
        lds = d->lds_kb << 10;
    if (g < 100100) {
        u32 a = d->simd_arrays_per_engine ? d->array_count / d->simd_arrays_per_engine * 512 : cu * 40;
        waves = cu * 40 < a ? cu * 40 : a;
    } else if (g < 120500)
        waves = cu * 32;
    else
        waves = cu * 64;
    wg = (cu * (vgpr + sgpr + lds + hwreg) + 4095) & ~4095u;
    ctl = waves * (g >= 100100 ? 12 : 8) + 8;
    ctl = (40 + ctl + 4095) & ~4095u;
    if (g / 10000 * 10000 == 100000 && ctl > 0x7000)
        ctl = 0x7000;
    d->ctl_stack_size = ctl;
    d->debug_memory_size = (waves * 32 + 63) & ~63u;
    d->cwsr_size = (ctl + wg + 4095) & ~4095u;
    d->eop_size = g == 80002 ? 0x8000 : 4096;
}

static int open_all(void)
{
    struct kfd_version v;
    unsigned node;
    char buf[4096];
    if (kfd >= 0)
        return ndev;
    kfd = open("/dev/kfd", O_RDWR | O_CLOEXEC);
    if (kfd < 0) {
        snprintf(why_buf, sizeof why_buf, "/dev/kfd: %s", strerror(errno));
        return -1;
    }
    if (xioctl(kfd, IOC_GET_VERSION, &v) || v.major != 1) {
        snprintf(why_buf, sizeof why_buf, "/dev/kfd: no version 1 interface");
        return -1;
    }
    for (node = 0; node < 64; node++) {
        struct amd_dev d;
        u64 gfxv;
        char path[64];
        if (read_props(node, "properties", buf, sizeof buf) < 0)
            break;
        gfxv = prop(buf, "gfx_target_version");
        if (!gfxv)
            continue; /* a CPU */
        memset(&d, 0, sizeof d);
        d.node = node;
        d.gfxv = (u32)gfxv;
        d.simd_count = (u32)prop(buf, "simd_count");
        d.simd_per_cu = (u32)prop(buf, "simd_per_cu");
        d.max_waves_per_simd = (u32)prop(buf, "max_waves_per_simd");
        d.lds_kb = (u32)prop(buf, "lds_size_in_kb");
        d.wave_size = (u32)prop(buf, "wave_front_size");
        d.array_count = (u32)prop(buf, "array_count");
        d.simd_arrays_per_engine = (u32)prop(buf, "simd_arrays_per_engine");
        d.num_xcc = (u32)prop(buf, "num_xcc");
        d.drm_minor = (u32)prop(buf, "drm_render_minor");
        d.local_mem = prop(buf, "local_mem_size");
        d.max_engine_clk = (u32)prop(buf, "max_engine_clk_fcompute");
        if (!d.simd_per_cu)
            d.simd_per_cu = d.gfxv >= 100000 ? 2 : 4;
        if (!d.num_xcc)
            d.num_xcc = 1;
        d.cu_count = d.simd_count / d.simd_per_cu;
        snprintf(d.name, sizeof d.name, "gfx%u%u%x", d.gfxv / 10000, d.gfxv / 100 % 100, d.gfxv % 100);
        if (read_props(node, "gpu_id", buf, sizeof buf) < 0)
            continue;
        d.gpu_id = (u32)strtoul(buf, 0, 10);
        if (!d.gpu_id)
            continue;
        cwsr_sizes(&d);
        snprintf(path, sizeof path, "/dev/dri/renderD%u", d.drm_minor);
        d.drm = open(path, O_RDWR | O_CLOEXEC);
        if (d.drm < 0) {
            snprintf(why_buf, sizeof why_buf, "%s: %s", path, strerror(errno));
            continue;
        }
        /* Opening the render node makes a VM whose page directory an SDMA job clears, later: on a GPU that has
           been idle it landed after the first mappings and undid them (the command processor then faulted on
           the queue's pointers, gfx1036, kernel 7.0). Closing a duplicate runs the driver's flush, which waits
           for the VM to be idle. */
        close(dup(d.drm));
        {
            struct kfd_acquire_vm a;
            a.drm_fd = (u32)d.drm;
            a.gpu_id = d.gpu_id;
            if (xioctl(kfd, IOC_ACQUIRE_VM, &a)) {
                snprintf(why_buf, sizeof why_buf, "acquire VM of %s: %s", d.name, strerror(errno));
                close(d.drm);
                continue;
            }
            close(dup(d.drm));
        }
        d.index = ndev;
        devs = (struct amd_dev *)realloc(devs, (size_t)(ndev + 1) * sizeof *devs);
        devs[ndev++] = d;
    }
    if (ndev) {
        struct kfd_apertures ap[16];
        struct kfd_apertures_new a;
        int i, j, r;
        memset(ap, 0, sizeof ap);
        a.ptr = (u64)(size_t)ap;
        a.n = (u32)ndev;
        a.pad = 0;
        r = xioctl(kfd, IOC_APERTURES_NEW, &a);
        if (getenv("AMD_DEBUG"))
            fprintf(stderr, "amd: apertures: %d (%s), %u nodes\n", r, r ? strerror(errno) : "", a.n);
        if (!r)
            for (i = 0; i < (int)a.n && i < 16; i++)
                for (j = 0; j < ndev; j++)
                    if (devs[j].gpu_id == ap[i].gpu_id)
                        devs[j].gpuvm_base = ap[i].gpuvm_base, devs[j].gpuvm_limit = ap[i].gpuvm_limit;
        for (j = 0; j < ndev; j++) {
            /* as the HSA runtime sets it: non-coherent by default, coherent in the "alternate aperture" (all of it) */
            struct kfd_memory_policy mp;
            memset(&mp, 0, sizeof mp);
            mp.alt_base = 0x200000;
            mp.alt_size = 0x7fffffe00000ull;
            mp.gpu_id = devs[j].gpu_id;
            mp.default_policy = 1;
            mp.alt_policy = 0;
            r = xioctl(kfd, IOC_SET_MEMORY_POLICY, &mp);
            if (getenv("AMD_DEBUG"))
                fprintf(stderr, "amd: memory policy: %d\n", r);
        }
        {
            /* (the debugger's handshake; queues work without it on older kernels, so its failure is not fatal) */
            struct kfd_runtime_enable re;
            memset(&re, 0, sizeof re);
            re.mode_mask = 1; /* KFD_RUNTIME_ENABLE_MODE_ENABLE_MASK */
            xioctl(kfd, IOC_RUNTIME_ENABLE, &re);
        }
    } else if (!why_buf[0])
        snprintf(why_buf, sizeof why_buf, "no GPU in the KFD topology");
    return ndev;
}

int amd_open(struct amd_dev **d, int *n, const char **why)
{
    int r;
    pthread_mutex_lock(&lock);
    r = open_all();
    pthread_mutex_unlock(&lock);
    *d = devs;
    *n = r > 0 ? r : 0;
    if (why)
        *why = why_buf;
    return r > 0;
}

static void track(struct amd_dev *d, u64 va, u64 size, u64 handle)
{
    int i;
    if (nalloc == capalloc) {
        capalloc = capalloc ? 2 * capalloc : 64;
        allocs = (struct alloc *)realloc(allocs, (size_t)capalloc * sizeof *allocs);
    }
    for (i = nalloc; i > 0 && allocs[i - 1].va > va; i--)
        allocs[i] = allocs[i - 1];
    allocs[i].va = va;
    allocs[i].size = size;
    allocs[i].handle = handle;
    allocs[i].d = d;
    nalloc++;
}

static int find(u64 p)
{
    int lo = 0, hi = nalloc - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (p < allocs[m].va)
            hi = m - 1;
        else if (p >= allocs[m].va + allocs[m].size)
            lo = m + 1;
        else
            return m;
    }
    return -1;
}

void *amd_range(const void *p, size_t *size)
{
    int i;
    void *r = 0;
    pthread_mutex_lock(&lock);
    i = find((u64)(size_t)p);
    if (i >= 0) {
        r = (void *)(size_t)allocs[i].va;
        if (size)
            *size = (size_t)allocs[i].size;
    }
    pthread_mutex_unlock(&lock);
    return r;
}

void *amd_alloc(struct amd_dev *d, size_t size, int kind)
{
    struct kfd_alloc a;
    struct kfd_map m;
    u64 align = size >= (2u << 20) ? (2u << 20) : 4096, len, va;
    /* (a power of two is aligned to itself: an AQL ring must be) */
    if (size > 4096 && size < (2u << 20) && !(size & (size - 1)))
        align = size;
    char *res, *p;
    u32 flags;
    if (!size)
        size = 1;
    len = (size + 4095) & ~4095ull;
    /* an address for both: reserved in the CPU's space, aligned */
    res = (char *)mmap(0, len + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (res == MAP_FAILED)
        return 0;
    va = ((u64)(size_t)res + align - 1) & ~(align - 1);
    if (va > (u64)(size_t)res)
        munmap(res, (size_t)(va - (u64)(size_t)res));
    if ((u64)(size_t)res + len + align > va + len)
        munmap((void *)(size_t)(va + len), (size_t)((u64)(size_t)res + len + align - va - len));
    p = (char *)(size_t)va;
    if (d->gpuvm_limit && (va < d->gpuvm_base || va + len - 1 > d->gpuvm_limit)) {
        munmap(p, (size_t)len);
        return 0;
    }
    flags = MEM_WRITABLE | MEM_NO_SUBSTITUTE;
    if ((kind & 3) == AMD_MEM_DEVICE && (d->local_mem || (kind & AMD_MEM_VRAM)))
        flags |= MEM_VRAM | (kind & AMD_MEM_VRAM ? 0 : MEM_PUBLIC);
    else
        flags |= MEM_GTT;
    if ((kind & 3) == AMD_MEM_CODE || kind & AMD_MEM_EXEC)
        flags |= MEM_EXECUTABLE;
    if ((kind & 3) == AMD_MEM_HOST)
        flags |= MEM_COHERENT;
    if (kind & AMD_MEM_UNCACHED)
        flags |= MEM_UNCACHED | MEM_COHERENT;
    memset(&a, 0, sizeof a);
    a.va_addr = va;
    a.size = len;
    a.gpu_id = d->gpu_id;
    a.flags = flags;
    if (xioctl(kfd, IOC_ALLOC, &a)) {
        munmap(p, (size_t)len);
        return 0;
    }
    if (mmap(p, (size_t)len, (flags & MEM_VRAM) && !(flags & MEM_PUBLIC) ? PROT_NONE : PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, d->drm, (off_t)a.mmap_offset) == MAP_FAILED) {
        struct kfd_free f;
        f.handle = a.handle;
        xioctl(kfd, IOC_FREE, &f);
        munmap(p, (size_t)len);
        return 0;
    }
    /* (not into a child: nwc forks its compilers while kernels run, and a fork's copy of a GPU buffer's mapping is what
       ROCm's thunk keeps out of children too) */
    madvise(p, (size_t)len, MADV_DONTFORK);
    memset(&m, 0, sizeof m);
    m.handle = a.handle;
    m.devices = (u64)(size_t)&d->gpu_id;
    m.n_devices = 1;
    if (xioctl(kfd, IOC_MAP, &m)) {
        struct kfd_free f;
        f.handle = a.handle;
        munmap(p, (size_t)len);
        xioctl(kfd, IOC_FREE, &f);
        return 0;
    }
    if (getenv("AMD_DEBUG"))
        fprintf(stderr, "amd: alloc %p %#llx flags %#x handle %#llx offset %#llx mapped %u\n", (void *)p, len, flags, a.handle, a.mmap_offset, m.n_success);
    pthread_mutex_lock(&lock);
    track(d, va, len, a.handle);
    pthread_mutex_unlock(&lock);
    return p;
}

void amd_free(struct amd_dev *d, void *p)
{
    int i;
    struct alloc A;
    struct kfd_map m;
    struct kfd_free f;
    (void)d;
    pthread_mutex_lock(&lock);
    i = find((u64)(size_t)p);
    if (i < 0 || allocs[i].va != (u64)(size_t)p) {
        pthread_mutex_unlock(&lock);
        return;
    }
    A = allocs[i];
    {
        struct freed *F = &freed[nfreed++ & 255];
        F->va = A.va, F->size = A.size;
        F->sub = A.d && A.d->q ? (long long)A.d->q->submitted : -1;
        F->done = A.d && A.d->q ? (long long)(SIG0 - A.d->q->sig->value) : -1;
    }
    memmove(allocs + i, allocs + i + 1, (size_t)(nalloc - i - 1) * sizeof *allocs);
    nalloc--;
    pthread_mutex_unlock(&lock);
    memset(&m, 0, sizeof m);
    m.handle = A.handle;
    m.devices = (u64)(size_t)&A.d->gpu_id;
    m.n_devices = 1;
    xioctl(kfd, IOC_UNMAP, &m);
    munmap(p, (size_t)A.size);
    f.handle = A.handle;
    xioctl(kfd, IOC_FREE, &f);
}

static struct amd_queue *queue_try(struct amd_dev *d)
{
    struct amd_queue *q = (struct amd_queue *)calloc(1, sizeof *q);
    struct kfd_create_queue c;
    size_t ringbytes;
    u64 dbo;
    char *db;
    u32 *hdr;
    q->d = d;
    q->nslot = 1024;
    ringbytes = q->nslot * sizeof(struct aql_dispatch);
    q->aq = (struct amd_queue_t *)amd_alloc(d, 4096, AMD_MEM_HOST | AMD_MEM_UNCACHED);
    /* (the ring in coherent host memory the command processor may execute from: in AMD_MEM_CODE, GTT the CPU caches and the
       device does not snoop, a busy command processor polling the write index read packets whose lines had not all left the
       CPU's cache - a dispatch with another's grid or kernel arguments, a page fault far from any allocation, only with
       dispatches queued (MCUDA_AMD_SYNC=1 hid it): ink_v8in faulted in 5 of 6 runs, none of 6 since; uncached did as well,
       fences around the header did not help) */
    q->ring = (struct aql_dispatch *)amd_alloc(d, ringbytes, AMD_MEM_HOST | AMD_MEM_EXEC);
    q->sig = (struct amd_signal_t *)amd_alloc(d, 4096, AMD_MEM_HOST | AMD_MEM_UNCACHED);
    /* (the command processor faults on an end-of-pipe buffer it may not execute from) */
    q->eop = amd_alloc(d, d->eop_size, AMD_MEM_DEVICE | AMD_MEM_VRAM | AMD_MEM_EXEC);
    q->cwsr = amd_alloc(d, ((size_t)(d->cwsr_size + d->debug_memory_size) * d->num_xcc + 4095) & ~(size_t)4095, AMD_MEM_HOST);
    if (getenv("AMD_DEBUG"))
        fprintf(stderr, "amd: queue buffers %p %p %p %p %p\n", (void *)q->aq, (void *)q->ring, (void *)q->sig, q->eop, q->cwsr);
    if (!q->aq || !q->ring || !q->sig || !q->eop || !q->cwsr) {
        snprintf(why_buf, sizeof why_buf, "%s: no memory for a queue", d->name);
        return 0;
    }
    memset(q->aq, 0, 4096);
    memset(q->ring, 0, ringbytes);
    {
        u32 i;
        for (i = 0; i < q->nslot; i++)
            q->ring[i].header = 1; /* HSA_PACKET_TYPE_INVALID */
    }
    q->aq->type = 0; /* multiple producers */
    q->aq->features = 1; /* kernel dispatch */
    q->aq->base_address = (u64)(size_t)q->ring;
    q->aq->size = q->nslot;
    q->aq->read_dispatch_id_field_base_byte_offset = 128;
    q->aq->max_cu_id = d->cu_count - 1;
    q->aq->max_wave_id = d->max_waves_per_simd * d->simd_per_cu - 1;
    q->aq->queue_properties = 0x2 | 0x4; /* IS_PTR64, ENABLE_PROFILING off; (1: trap handler debug SGPRs no) */
    memset(q->sig, 0, 4096);
    q->sig->kind = 1;
    q->sig->value = SIG0;
    /* the save area's header (libhsakmt's HsaUserContextSaveAreaHeader): u32 ControlStackOffset,
       ControlStackSize, WaveStateOffset, WaveStateSize, DebugOffset, DebugSize; u64 ErrorReason (address);
       u32 ErrorEventId, reserved. The KFD fills in the control stack and wave state parts when it saves;
       the runtime gives only where the debugger's area is. */
    hdr = (u32 *)q->cwsr;
    memset(hdr, 0, 40);
    hdr[4] = d->cwsr_size;            /* DebugOffset (one XCC) */
    hdr[5] = d->debug_memory_size;    /* DebugSize */
    memset(&c, 0, sizeof c);
    c.ring_base_address = (u64)(size_t)q->ring;
    c.ring_size = (u32)ringbytes;
    c.write_pointer_address = (u64)(size_t)&q->aq->write_dispatch_id;
    c.read_pointer_address = (u64)(size_t)&q->aq->read_dispatch_id;
    c.gpu_id = d->gpu_id;
    c.queue_type = 2; /* compute AQL */
    c.queue_percentage = 100;
    c.queue_priority = 7;
    c.eop_buffer_address = (u64)(size_t)q->eop;
    c.eop_buffer_size = d->eop_size;
    c.ctx_save_restore_address = (u64)(size_t)q->cwsr;
    c.ctx_save_restore_size = d->cwsr_size;
    c.ctl_stack_size = d->ctl_stack_size;
    if (xioctl(kfd, IOC_CREATE_QUEUE, &c)) {
        snprintf(why_buf, sizeof why_buf, "%s: the KFD makes no queue: %s", d->name, strerror(errno));
        return 0;
    }
    q->queue_id = c.queue_id;
    if (getenv("AMD_DEBUG"))
        fprintf(stderr, "amd: %s: queue %u, doorbell offset %#llx, ring %p\n", d->name, c.queue_id, c.doorbell_offset, (void *)q->ring);
    dbo = c.doorbell_offset;
    /* the process's doorbell page (two pages on SOC15), mapped once */
    db = (char *)mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, kfd, (off_t)(dbo & ~8191ull));
    if (db == MAP_FAILED) {
        snprintf(why_buf, sizeof why_buf, "%s: doorbell: %s", d->name, strerror(errno));
        return 0;
    }
    q->doorbell = (volatile u64 *)(db + (dbo & 8191));
    q->aq->doorbell_signal = 0;
    pthread_mutex_init(&q->lock, 0);
    return q;
}

static void queue_drop(struct amd_queue *q)
{
    struct kfd_destroy_queue dq;
    dq.queue_id = q->queue_id;
    dq.pad = 0;
    xioctl(kfd, IOC_DESTROY_QUEUE, &dq);
    amd_free(q->d, q->aq);
    amd_free(q->d, q->ring);
    amd_free(q->d, q->sig);
    amd_free(q->d, q->eop);
    amd_free(q->d, q->cwsr);
    free(q);
}

/* Whether the queue runs: a barrier packet through it, done within 200 ms. */
static int queue_runs(struct amd_queue *q)
{
    struct aql_barrier { unsigned short header, reserved0; u32 reserved1; u64 dep[5], reserved2, completion_signal; } *b;
    int i;
    b = (struct aql_barrier *)&q->ring[0];
    memset((char *)b + 4, 0, sizeof *b - 4);
    b->completion_signal = (u64)(size_t)q->sig;
    __atomic_store_n(&b->header, (unsigned short)(3 | 1 << 8 | 2 << 9 | 2 << 11), __ATOMIC_RELEASE);
    q->submitted = 1;
    __atomic_store_n(&q->aq->write_dispatch_id, 1, __ATOMIC_RELEASE);
    __atomic_store_n(q->doorbell, 0, __ATOMIC_RELEASE);
    for (i = 0; i < 2000; i++) {
        if (SIG0 - __atomic_load_n(&q->sig->value, __ATOMIC_ACQUIRE) >= 1)
            return 1;
        usleep(100);
    }
    return 0;
}

/* A new queue, and a barrier packet through it to see that it runs. */
static struct amd_queue *queue_new(struct amd_dev *d)
{
    struct amd_queue *q = queue_try(d);
    if (q && !queue_runs(q)) {
        queue_drop(q);
        snprintf(why_buf, sizeof why_buf, "%s: the queue does not run", d->name);
        return 0;
    }
    return q;
}

/* destroys the queues and frees all memory */
static int sdma_qid = -1;
void amd_close(void)
{
    int i;
    for (i = 0; i < ndev; i++)
        if (devs[i].q) {
            struct kfd_destroy_queue dq;
            dq.queue_id = devs[i].q->queue_id;
            dq.pad = 0;
            xioctl(kfd, IOC_DESTROY_QUEUE, &dq);
            devs[i].q = 0;
        }
    if (sdma_qid >= 0) {
        struct kfd_destroy_queue dq;
        dq.queue_id = (u32)sdma_qid;
        dq.pad = 0;
        xioctl(kfd, IOC_DESTROY_QUEUE, &dq);
        sdma_qid = -1;
    }
    while (nalloc > 0)
        amd_free(allocs[nalloc - 1].d, (void *)(size_t)allocs[nalloc - 1].va);
}

/* a test: an SDMA queue copies n bytes from src to dst and writes 1 to fence (0 ok, -1 fails) */
int amd_sdma_test(struct amd_dev *d, void *dst, const void *src, unsigned n, volatile unsigned *fence)
{
    struct kfd_create_queue c;
    u64 *ptrs = (u64 *)amd_alloc(d, 4096, AMD_MEM_HOST);
    unsigned *ring = (unsigned *)amd_alloc(d, 4096, AMD_MEM_HOST), k = 0;
    char *db;
    volatile u64 *bell;
    int spin;
    if (!ptrs || !ring)
        return -1;
    memset(ptrs, 0, 4096);
    memset(ring, 0, 4096);
    memset(&c, 0, sizeof c);
    c.ring_base_address = (u64)(size_t)ring;
    c.ring_size = 4096;
    c.write_pointer_address = (u64)(size_t)&ptrs[0];
    c.read_pointer_address = (u64)(size_t)&ptrs[8];
    c.gpu_id = d->gpu_id;
    c.queue_type = 1; /* SDMA */
    c.queue_percentage = 100;
    c.queue_priority = 7;
    if (xioctl(kfd, IOC_CREATE_QUEUE, &c)) {
        fprintf(stderr, "amd: sdma queue: %s\n", strerror(errno));
        return -1;
    }
    sdma_qid = (int)c.queue_id;
    db = (char *)mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, kfd, (off_t)(c.doorbell_offset & ~8191ull));
    if (db == MAP_FAILED)
        return -1;
    bell = (volatile u64 *)(db + (c.doorbell_offset & 8191));
    ring[k++] = 1;               /* COPY_LINEAR */
    ring[k++] = n - 1;
    ring[k++] = 0;
    ring[k++] = (unsigned)(size_t)src;
    ring[k++] = (unsigned)((u64)(size_t)src >> 32);
    ring[k++] = (unsigned)(size_t)dst;
    ring[k++] = (unsigned)((u64)(size_t)dst >> 32);
    ring[k++] = 5;               /* FENCE */
    ring[k++] = (unsigned)(size_t)fence;
    ring[k++] = (unsigned)((u64)(size_t)fence >> 32);
    ring[k++] = 1;
    __atomic_store_n(&ptrs[0], (u64)k * 4, __ATOMIC_RELEASE);
    __atomic_store_n(bell, (u64)k * 4, __ATOMIC_RELEASE);
    for (spin = 0; spin < 2000 && !*fence; spin++)
        usleep(1000);
    fprintf(stderr, "amd: sdma: fence %u, rptr %llu\n", *fence, ptrs[8]);
    return *fence ? 0 : -1;
}

long long amd_submit(struct amd_dev *d, const struct amd_dispatch *k)
{
    struct amd_queue *q;
    struct aql_dispatch *p;
    u64 id;
    unsigned dims;
    pthread_mutex_lock(&qlock);
    if (!d->q) {
        d->q = queue_new(d);
        faulted(d); /* (the fault event made before the first dispatch: one made after a fault does not see it) */
    }
    q = d->q;
    pthread_mutex_unlock(&qlock);
    if (!q)
        return -1;
    pthread_mutex_lock(&q->lock);
    id = q->submitted;
    /* a free slot: the packet nslot before this one done */
    while (id - q->aq->read_dispatch_id >= q->nslot)
        sched_yield();
    p = &q->ring[id & (q->nslot - 1)];
    dims = k->grid[2] > 1 || k->block[2] > 1 ? 3 : k->grid[1] > 1 || k->block[1] > 1 ? 2 : 1;
    p->setup = (unsigned short)dims;
    p->wgx = (unsigned short)k->block[0];
    p->wgy = (unsigned short)k->block[1];
    p->wgz = (unsigned short)k->block[2];
    p->reserved0 = 0;
    p->gx = k->grid[0] * k->block[0];
    p->gy = k->grid[1] * k->block[1];
    p->gz = k->grid[2] * k->block[2];
    p->private_segment_size = k->scratch;
    p->group_segment_size = k->lds;
    p->kernel_object = (u64)(size_t)k->kd;
    p->kernarg_address = (u64)(size_t)k->kernarg;
    p->reserved2 = 0;
    p->completion_signal = (u64)(size_t)q->sig;
    /* header last: type 2 (kernel dispatch), barrier, acquire and release at system scope */
    __atomic_store_n(&p->header, (unsigned short)(2 | 1 << 8 | 2 << 9 | 2 << 11), __ATOMIC_RELEASE);
    q->submitted = id + 1;
    __atomic_store_n(&q->aq->write_dispatch_id, id + 1, __ATOMIC_RELEASE);
    __atomic_store_n(q->doorbell, id, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&q->lock);
    return (long long)id;
}

int amd_done(struct amd_dev *d, long long id)
{
    struct amd_queue *q = d->q;
    long long fin;
    if (!q)
        return id < 0 ? 1 : -1;
    fin = SIG0 - __atomic_load_n(&q->sig->value, __ATOMIC_ACQUIRE);
    return fin > id;
}

/* a GPU page fault of this process since the last call: 1 (and what it was, on stderr), else 0. (A faulting dispatch never
   signals its completion: without this a wait for it is forever.) */
static int faulted(struct amd_dev *d)
{
    static int ev = -1;
    struct kfd_event_data e;
    struct kfd_wait_events w;
    if (ev == -1) {
        struct kfd_create_event c;
        memset(&c, 0, sizeof c);
        c.type = 8; /* HSA_EVENTTYPE_MEMORY */
        c.auto_reset = 1;
        c.node_id = d->node;
        ev = xioctl(kfd, IOC_CREATE_EVENT, &c) ? -2 : (int)c.event_id;
    }
    if (ev < 0)
        return 0;
    memset(&e, 0, sizeof e);
    e.event_id = (u32)ev;
    memset(&w, 0, sizeof w);
    w.events_ptr = (u64)(size_t)&e;
    w.num_events = 1;
    w.wait_for_all = 1;
    w.timeout = 0;
    if (xioctl(kfd, IOC_WAIT_EVENTS, &w) || w.wait_result != 0)
        return 0;
    fprintf(stderr, "amd: %s: GPU memory fault at 0x%llx (%s%s%s)\n", d->name, (unsigned long long)e.va,
            e.not_present ? "not present" : "", e.read_only ? " read only" : "", e.no_execute ? " no execute" : "");
    {
        unsigned j;
        int i = find(e.va);
        if (i >= 0)
            fprintf(stderr, "amd: (in a live allocation %#llx + %#llx)\n", (unsigned long long)allocs[i].va, (unsigned long long)allocs[i].size);
        else {
            int k, below = -1, above = -1;
            for (k = 0; k < nalloc; k++)
                if (allocs[k].va + allocs[k].size <= e.va)
                    below = k;
                else if (above < 0 && allocs[k].va > e.va)
                    above = k;
            if (below >= 0)
                fprintf(stderr, "amd: (%#llx past the end of %#llx + %#llx)\n", (unsigned long long)(e.va - allocs[below].va - allocs[below].size),
                        (unsigned long long)allocs[below].va, (unsigned long long)allocs[below].size);
            if (above >= 0)
                fprintf(stderr, "amd: (%#llx before %#llx + %#llx)\n", (unsigned long long)(allocs[above].va - e.va),
                        (unsigned long long)allocs[above].va, (unsigned long long)allocs[above].size);
        }
        for (j = nfreed > 256 ? nfreed - 256 : 0; j < nfreed; j++) {
            const struct freed *F = &freed[j & 255];
            if (e.va >= F->va && e.va < F->va + F->size)
                fprintf(stderr, "amd: (in %#llx + %#llx, freed when %lld dispatches were submitted and %lld done)\n",
                        (unsigned long long)F->va, (unsigned long long)F->size, F->sub, F->done);
        }
    }
    return 1;
}

/* a dispatch's grid and arguments, as given and as its kernel finds them now */
static void dispatch_report(long long id)
{
    const unsigned j = (unsigned)(id & 1023), nw = (amd_dispatch_nka[j] + 7) / 8;
    unsigned w;
    fprintf(stderr, "amd: (dispatch %lld %s: grid %u x %u; arguments as given, then as the kernel finds them now)\n", id,
            amd_dispatch_names[j] ? amd_dispatch_names[j] : "?", amd_dispatch_grid[j][0], amd_dispatch_grid[j][1]);
    for (w = 0; w < nw; w++) {
        unsigned long long now = 0;
        if (amd_dispatch_ka[j])
            memcpy(&now, (const char *)amd_dispatch_ka[j] + 8 * w, 8);
        fprintf(stderr, "amd:   +%-3u %#18llx %#18llx%s\n", 8 * w, amd_dispatch_args[j][w], now, now != amd_dispatch_args[j][w] ? "  CHANGED" : "");
    }
}

int amd_wait(struct amd_dev *d, long long id)
{
    unsigned long spin = 0;
    int r;
    static double limit = -1;
    double waited = 0;
    if (limit < 0) {
        const char *e = getenv("AMD_TIMEOUT");
        limit = e ? atof(e) : 0;
    }
    while (!(r = amd_done(d, id))) {
        if (++spin > 1000) {
            usleep(spin > 100000 ? 200 : 20);
            waited += spin > 100000 ? 200e-6 : 20e-6;
            if (spin % 512 == 0 && faulted(d)) {
                {
                    const long long fin = SIG0 - d->q->sig->value;
                    const char *nm = amd_dispatch_names[fin & 1023];
                    fprintf(stderr, "amd: %s: dispatch %lld will not finish: dispatch %lld (%s) faulted\n", d->name, id, fin, nm ? nm : "?");
                    dispatch_report(fin);
                }
                return -1;
            }
            if (limit > 0 && waited > limit) {
                struct amd_queue *q = d->q;
                fprintf(stderr, "amd: %s: dispatch %lld not done after %.0f s: read %llu write %llu signal %lld\n", d->name, id, limit,
                        q->aq->read_dispatch_id, q->aq->write_dispatch_id, SIG0 - q->sig->value);
                return -1;
            }
        }
    }
    {   /* MCUDA_AMD_FAULTCHECK=1 (with MCUDA_AMD_SYNC=1: one dispatch at a time): a fault seen when a dispatch is done is
           that dispatch's (a fault without XNACK does not stop the kernel: it reads zeros and finishes, and the event
           comes after; without this the report names whichever dispatch is waited on when it is seen) */
        static int fc = -1;
        if (fc < 0)
            fc = getenv("MCUDA_AMD_FAULTCHECK") && getenv("MCUDA_AMD_FAULTCHECK")[0] == '1';
        if (fc && r > 0) {
            usleep(100);
            if (faulted(d)) {
                fprintf(stderr, "amd: %s: the fault is dispatch %lld's (done, MCUDA_AMD_FAULTCHECK)\n", d->name, id);
                dispatch_report(id);
                return -1;
            }
        }
    }
    return r < 0 ? -1 : 0;
}
