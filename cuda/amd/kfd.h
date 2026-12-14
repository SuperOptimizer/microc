/* kfd.h - AMD GPUs through the kernel's own interface (/dev/kfd and /dev/dri/renderD*), with nothing of ROCm:
   the devices from the KFD topology in sysfs, memory (one address for the CPU and the GPU), an AQL queue per
   device and kernel dispatch packets on it, finished when their completion signal reaches 0.

   Memory: every allocation is a buffer object of the GPU's VM placed at the address the CPU maps it at, so a
   device pointer is also a host pointer (on a dGPU only where the BAR shows the VRAM; on an APU always).
   The structures follow linux/kfd_ioctl.h (public uapi), the HSA AQL packet format and amd_queue_t / amd_signal_t
   of the HSA runtime's public headers (amd_hsa_queue.h, amd_hsa_signal.h). */
#ifndef AMD_KFD_H
#define AMD_KFD_H
#include <stddef.h>

typedef unsigned long long amd_u64;

struct amd_queue;

struct amd_dev {
    int index;               /* 0, 1 ... in the order of the topology's nodes */
    unsigned node;           /* the topology node */
    unsigned gpu_id;
    unsigned gfxv;           /* gfx_target_version: 100306 is gfx1036, 90402 gfx942, 120001 gfx1201 */
    unsigned simd_count, simd_per_cu, cu_count, max_waves_per_simd, lds_kb, wave_size;
    unsigned array_count, simd_arrays_per_engine, num_xcc, drm_minor;
    unsigned max_engine_clk;   /* MHz */
    amd_u64 local_mem;       /* 0: an APU, its memory is the system's */
    amd_u64 gpuvm_base, gpuvm_limit;
    char name[64];           /* "gfx1036" */
    int drm;                 /* /dev/dri/renderD<drm_minor> */
    struct amd_queue *q;     /* made at the first dispatch */
    /* the sizes the KFD wants for a compute queue's buffers (kfd_queue.c) */
    unsigned ctl_stack_size, cwsr_size, debug_memory_size, eop_size;
};

/* memory kinds */
enum {
    AMD_MEM_DEVICE = 0, /* the device's memory (VRAM, or system memory on an APU) */
    AMD_MEM_HOST = 1,   /* system memory the device reads and writes (pinned, coherent) */
    AMD_MEM_CODE = 2,   /* executable */
    AMD_MEM_UNCACHED = 4, /* (or'ed) signals the CPU polls */
    AMD_MEM_VRAM = 8,     /* (or'ed with DEVICE) the device's own memory even on an APU (its carve-out), the CPU does not see it */
    AMD_MEM_EXEC = 16     /* (or'ed) the device may execute from it */
};

/* The devices: 0 and *why when there are none or the KFD is not usable. */
int amd_open(struct amd_dev **devs, int *n, const char **why);
/* the queues destroyed and the memory freed (at exit) */
void amd_close(void);
void *amd_alloc(struct amd_dev *d, size_t size, int kind);
void amd_free(struct amd_dev *d, void *p);
/* the allocation that holds p: its base and size, 0 if none */
void *amd_range(const void *p, size_t *size);

struct amd_dispatch {
    const void *kd;           /* the kernel descriptor (64 bytes, 64-aligned, in AMD_MEM_CODE) */
    const void *kernarg;      /* in AMD_MEM_HOST or device memory, 16-aligned */
    unsigned grid[3];         /* blocks */
    unsigned block[3];        /* threads */
    unsigned lds;             /* group segment bytes (static + dynamic) */
    unsigned scratch;         /* private segment bytes per work-item */
};

/* Puts a dispatch on the device's queue; returns its number (>= 0), or -1. */
long long amd_submit(struct amd_dev *d, const struct amd_dispatch *k);
/* Waits for dispatch number id (and those before it). 0, or -1 when the queue has failed. */
int amd_wait(struct amd_dev *d, long long id);
/* Whether dispatch id is done (1), still running (0), or the queue has failed (-1) */
int amd_done(struct amd_dev *d, long long id);

#endif
