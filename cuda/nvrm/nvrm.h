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

/* memory kinds */
enum {
    NVRM_VRAM = 0,        /* the device's memory, not seen by the CPU */
    NVRM_VRAM_MAPPED = 1, /* the device's memory, mapped for the CPU too (BAR1, write-combined) */
    NVRM_HOST = 2         /* system memory (pinned) the device reads and writes; cached on the CPU */
};

/* The device of ordinal i (0 when it opens, -1 with why, 256 bytes). */
int nvrm_open(int i, struct nvrm_dev **d, char *why);
void nvrm_close(struct nvrm_dev *d);
/* what the device is: "sm_120 (0xa04) GB20x, compute 0xcec0, gpfifo 0xca6f, copy 0xcab5, driver 595.99.02" */
const char *nvrm_desc(struct nvrm_dev *d);

/* Memory: its device address in *va; the return is the CPU's pointer to it (== *va) or 0 for NVRM_VRAM; 0 and
   *va 0 when it fails. */
void *nvrm_alloc(struct nvrm_dev *d, size_t size, int kind, nvrm_u64 *va);

/* A kernel of a cubin (sm_120: our own SASS or ptxas's), loaded into device memory. 0 when it fails (why). */
struct nvrm_kernel *nvrm_load(struct nvrm_dev *d, const void *cubin, size_t len, const char *name, char *why);

/* Puts a launch into the command buffer being built (nothing goes to the GPU until nvrm_submit): grid and block
   in three dimensions, the parameters' bytes as the kernel takes them (laid out as in .param space). */
int nvrm_launch(struct nvrm_dev *d, struct nvrm_kernel *k, const unsigned grid[3], const unsigned block[3],
                const void *params, unsigned psize);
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

/* copy engine: n bytes from src to dst (device addresses), on the copy channel; returns its semaphore value */
nvrm_u64 nvrm_copy(struct nvrm_dev *d, nvrm_u64 dst, nvrm_u64 src, nvrm_u64 n);
int nvrm_copy_wait(struct nvrm_dev *d, nvrm_u64 v, unsigned timeout_ms);

#endif
