/* nvrm.h - NVIDIA GPUs through the stock kernel driver's own interface (/dev/nvidiactl, /dev/nvidiaN,
   /dev/nvidia-uvm: the RM API), with nothing of NVIDIA's user-space libraries (libcuda): the device, memory (one
   address for the CPU and the GPU where the CPU maps it), a GPFIFO channel with the compute and copy classes, a
   kernel of a cubin launched by a QMD, and semaphores for completion.

   The structures follow NVIDIA's open-gpu-kernel-modules (MIT; src/common/sdk/nvidia/inc: nvos.h, class/, ctrl/,
   alloc/; kernel-open/nvidia-uvm/uvm_ioctl.h) of the driver it was written against, 595.99.02; the QMD layout
   (V05_00, Blackwell) and the methods are those of NVIDIA's class headers (clcec0 / clc6c0 / clc56f / clc6b5).
   See docs/nvrm.md. */
#ifndef NVRM_H
#define NVRM_H
#include <stddef.h>

typedef unsigned long long nvrm_u64;

struct nvrm_dev;
struct nvrm_kernel;
struct nvrm_module;

#define NVRM_MAXPARAMS 256
#define NVRM_STACK 0x400 /* bytes of stack a thread can have (local memory is sized for it) */

/* what a kernel of a module is */
struct nvrm_kinfo {
    int nparams;
    unsigned psize;                     /* bytes of parameters */
    unsigned short poff[NVRM_MAXPARAMS], psz[NVRM_MAXPARAMS]; /* each one's offset and size */
    unsigned regs, local, static_shared, max_threads, max_dynamic;
    nvrm_u64 code;                      /* where its program is */
};

/* memory kinds */
enum {
    NVRM_VRAM = 0,        /* the device's memory, not seen by the CPU */
    NVRM_VRAM_MAPPED = 1, /* the device's memory, mapped for the CPU too (BAR1, write-combined) */
    NVRM_HOST = 2         /* system memory (pinned) the device reads and writes; cached on the CPU */
};

/* memory kinds: also 3 for host memory registered (nvrm_range) */
/* The device of ordinal i (0 when it opens, -1 with why, 256 bytes). */
int nvrm_open(int i, struct nvrm_dev **d, char *why);
int nvrm_ident(int i, struct nvrm_dev **d, char *why);  /* (nvrm_open = nvrm_ident + nvrm_start) */
int nvrm_start(struct nvrm_dev *d, char *why);
void nvrm_close(struct nvrm_dev *d);
/* what the device is: "sm_120 (0xa04) GB20x, compute 0xcec0, gpfifo 0xca6f, copy 0xcab5, driver 595.99.02" */
const char *nvrm_desc(struct nvrm_dev *d);

/* Memory: its device address in *va; the return is the CPU's pointer to it (== *va) or 0 for NVRM_VRAM; 0 and
   *va 0 when it fails. */
void *nvrm_alloc(struct nvrm_dev *d, size_t size, int kind, nvrm_u64 *va);

int nvrm_free(struct nvrm_dev *d, nvrm_u64 va);
/* pinned host memory at the address va (the same for the CPU and the GPU), or 0 */
void *nvrm_alloc_host_at(struct nvrm_dev *d, nvrm_u64 va, size_t size);
#define NVRM_PRINTF_VA 0xf00000000ull /* device printf's buffer (cuda/hw/nv.c, mod.c's __mcuda_nvprintf) */
#define NVRM_PRINTF_SIZE (8u << 20)
/* the caller's host memory, for the GPU at the same address (page-aligned outward) */
int nvrm_host_register(struct nvrm_dev *d, void *p, size_t size);
int nvrm_host_unregister(struct nvrm_dev *d, void *p);
/* the allocation that holds address p: 0, or -1 */
int nvrm_range(nvrm_u64 p, nvrm_u64 *base, nvrm_u64 *size, int *kind, struct nvrm_dev **d);
/* device memory: total and free bytes */
int nvrm_mem_info(struct nvrm_dev *d, nvrm_u64 *total, nvrm_u64 *free_);
/* SMs, PCI bus / device / domain, memory bus width, L2 bytes */
int nvrm_props(struct nvrm_dev *d, int *sms, int *bus, int *devno, int *domain, int *buswidth, int *l2);
void nvrm_uuid(struct nvrm_dev *d, unsigned char uuid[16]);
const char *nvrm_name(struct nvrm_dev *d);
int nvrm_pstate(struct nvrm_dev *d); /* the GPU's performance state now: 0 (P0), 2 (P2), ..., -1 */
int nvrm_count(void);
/* 1 when nvrm knows the loaded kernel driver's version (580 to 621; NVRM_ANY_DRIVER=1: any), else 0 and why: read from
   sysfs, no RM client - for choosing libcuda instead before opening anything */
int nvrm_driver_ok(char *why, int n);
/* after fork, in the child: forget the parent's devices (they are not usable here) and start again */
void nvrm_forget(void); /* the GPUs this process can open */
void nvrm_cc(struct nvrm_dev *d, int *major, int *minor);
/* 1: [p, p + n) is in one allocation that the GPU of d sees */
int nvrm_mapped(struct nvrm_dev *d, nvrm_u64 p, nvrm_u64 n);

/* A module: a cubin (sm_120: our own SASS or ptxas's) loaded into device memory. 0 when it fails (why). */
struct nvrm_module *nvrm_module_load(struct nvrm_dev *d, const void *cubin, size_t len, char *why);
struct nvrm_kernel *nvrm_module_kernel(struct nvrm_module *m, const char *name, char *why);
int nvrm_module_global(struct nvrm_module *m, const char *name, nvrm_u64 *va, nvrm_u64 *size);
const struct nvrm_kinfo *nvrm_kernel_info(struct nvrm_kernel *k);
void nvrm_kernel_set_max_dynamic(struct nvrm_kernel *k, unsigned bytes);
/* (a module of one cubin and its kernel `name`) */
struct nvrm_kernel *nvrm_load(struct nvrm_dev *d, const void *cubin, size_t len, const char *name, char *why);

/* Puts a launch into the command buffer being built (nothing goes to the GPU until nvrm_submit): grid and block
   in three dimensions, the parameters' bytes as the kernel takes them (laid out as in .param space). */
int nvrm_launch(struct nvrm_dev *d, struct nvrm_kernel *k, const unsigned grid[3], const unsigned block[3],
                const void *params, unsigned psize);
/* the same with dynamic shared memory */
int nvrm_launch_dyn(struct nvrm_dev *d, struct nvrm_kernel *k, const unsigned grid[3], const unsigned block[3],
                    unsigned dyn_shared, const void *params, unsigned psize);
/* Sends what was put since the last submit as one GPFIFO entry, a semaphore release after it; returns the value the
   semaphore will hold once it is done (> 0). */
nvrm_u64 nvrm_submit(struct nvrm_dev *d);
/* Waits until the semaphore reaches v (spinning). 0, or -1 after timeout_ms. */
int nvrm_wait(struct nvrm_dev *d, nvrm_u64 v, unsigned timeout_ms);
/* the semaphore's value now */
nvrm_u64 nvrm_done(struct nvrm_dev *d);

/* Graphs: the launches made between begin and end (at most max_launches) are kept, chained, with their own command
   buffer; a replay is one GPFIFO entry and a doorbell. The replay's semaphore value is returned (nvrm_wait). */
struct nvrm_graph;
struct nvrm_graph *nvrm_graph_begin(struct nvrm_dev *d, int max_launches);
int nvrm_graph_end(struct nvrm_dev *d, struct nvrm_graph *g);
nvrm_u64 nvrm_graph_launch(struct nvrm_dev *d, struct nvrm_graph *g);
void nvrm_graph_free(struct nvrm_dev *d, struct nvrm_graph *g);
/* A copy-engine node of the graph being captured: n bytes from src to dst on async copy channel ch (1, 2: nvrm_chan_*),
   after the graph's launches so far and its copy-engine nodes on the engines of wait (bit e: the engine nvrm_graph_copy
   returned e for; its own engine's are before it anyway). Returns its engine e (0, 1), or -1 (no graph, no engine, no
   room). The launches after it do not wait for it until nvrm_graph_join(d, 1 << e) (the graph's end waits for all). */
int nvrm_graph_copy(struct nvrm_dev *d, int ch, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n, int wait);
int nvrm_graph_join(struct nvrm_dev *d, int mask);
/* work that is not the capture's, while one goes on: pause (the graph, or 0 if none), the work, resume */
struct nvrm_graph *nvrm_graph_pause(struct nvrm_dev *d);
void nvrm_graph_resume(struct nvrm_dev *d, struct nvrm_graph *g);

/* copy engine: n bytes from src to dst (device addresses), on the copy channel; returns its semaphore value.
   Not ordered with the launches (mcuda copies with kernels of its own, or on the async copy channels below). */
nvrm_u64 nvrm_copy(struct nvrm_dev *d, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n);
int nvrm_copy_wait(struct nvrm_dev *d, nvrm_u64 v, unsigned timeout_ms);
/* async copy engines (TSGs of their own): made at the first call; 0 none (then the channels 1 and 2 are not there),
   1 one engine (1 and 2 the same channel), 2 two. Channels: 0 compute, 1 host to device, 2 device to host. */
int nvrm_async_copy(struct nvrm_dev *d);
/* n bytes on async copy channel ch (1, 2): its value once done */
nvrm_u64 nvrm_chan_copy(struct nvrm_dev *d, int ch, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n);
/* channel ch's work from now on waits (on the GPU) for channel on's value v (on 0: a value nvrm_record returned; ch 0
   in a capture: -1) */
int nvrm_chan_acquire(struct nvrm_dev *d, int ch, int on, nvrm_u64 v);
/* channel ch's value once its work so far is done (tsva as nvrm_record's); its semaphore now; the host waits for v */
nvrm_u64 nvrm_chan_record(struct nvrm_dev *d, int ch, nvrm_u64 tsva);
nvrm_u64 nvrm_chan_done(struct nvrm_dev *d, int ch);
int nvrm_chan_wait(struct nvrm_dev *d, int ch, nvrm_u64 v, unsigned timeout_ms);
/* Lanes: compute channels of their own (one for each non-blocking stream, as many as fit), whose kernels run beside
   each other's. nvrm_set_lane(d, i): the launches from now on go to lane i (0: the device's, which nvrm_record, nvrm_wait,
   graphs and the rest use; 1..NVRM_NLANES-1 others, made at the first use); -1 refused (then lane 0). Lane i >= 1 is
   channel i + 2 of nvrm_chan_* (its values as channel 0's: 64-bit). nvrm_sync waits for every lane. */
#define NVRM_NLANES 9
int nvrm_set_lane(struct nvrm_dev *d, int i);

/* Eager submission (mcuda): a launch is submitted at once when the GPU is idle, else with the next ones (at most 64) */
void nvrm_set_eager(struct nvrm_dev *d, int on);
/* 1 while work submitted is not done (what was launched and not yet submitted is submitted) */
int nvrm_busy(struct nvrm_dev *d);
/* 1 when the GPU has stopped the channels (a fault: illegal address, trap...); the error in why */
int nvrm_fault(struct nvrm_dev *d);
/* What was launched so far, submitted: the compute semaphore value that says it is done (nvrm_done). tsva: a 16-byte
   place in GPU-visible memory where the GPU writes 1 and its time in ns as it gets there, or 0. While a graph is
   captured: the timestamp is a part of it, 0 returned. */
nvrm_u64 nvrm_record(struct nvrm_dev *d, nvrm_u64 tsva);
/* all the work so far, done */
int nvrm_sync(struct nvrm_dev *d);

#endif
