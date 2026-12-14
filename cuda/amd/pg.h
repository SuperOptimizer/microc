/* pg.h - PTX to AMD GPU code (pg_*.c): a kernel of a PTX module, with what it calls inlined, lowered to the machine
   instructions of an AMD GPU (gcn.h) on virtual registers, those given machine registers, and the code with its kernel
   descriptor written out.

   How a CUDA kernel runs on an AMD GPU here: a warp is a wave of 32 lanes (RDNA's wave32). Every value of PTX is in
   vector registers, a lane's own; control flow is by the lanes' mask (EXEC): each block of the PTX function has a mask of
   the lanes waiting to run it, kept in the lanes of a reserved vector register (one bit per lane, a block per lane of
   it), and the wave always runs the first block that has lanes waiting in reverse postorder. A block runs with those lanes,
   then adds them to its successors' masks; so lanes that went apart meet again at the first block they have in common,
   loops included. Registers are given by liveness over the PTX function's own control flow: a lane's value is written
   only while the lane runs (the mask), so two values that are never live at once in one thread may share a register.

   The kernel's arguments are where the dispatch packet's kernarg points: PTX's .param list at its natural offsets, then
   the hidden ones (PG_H_*). Device globals (.global / .const) are in device memory the loader allocates, found through a
   table (PG_H_GTAB) of their addresses in the order of the module's variables. Local memory (.local, the stack) is
   global memory too: each thread has PG_H_FRAME bytes from PG_H_LOCAL + its index in the grid times that. */
#ifndef AMD_PG_H
#define AMD_PG_H
#include "../../sass/px.h"
#include "gcn.h"

/* the hidden arguments, from the kernarg offset pg_kernel.hidden */
#define PG_H_NTID 0    /* u32 x3: blockDim */
#define PG_H_NCTAID 12 /* u32 x3: gridDim */
#define PG_H_FRAME 24  /* u32: bytes of local memory per thread */
#define PG_H_DYNLDS 28 /* u32: where dynamic shared memory begins (the static is below) */
#define PG_H_LOCAL 32  /* u64: the local memory of thread 0 */
#define PG_H_GTAB 40   /* u64: the device globals' addresses (u64 each) */
#define PG_H_PRINTF 48 /* u64: the printf buffer (pg_printf_*) */
#define PG_H_SIZE 56
#define PG_PRINTF_ARGS 256 /* bytes of a printf's arguments copied */

/* a compiled kernel */
struct pg_kernel {
    char *name;
    unsigned char *code; /* the kernel descriptor (64 bytes) and the machine code after it */
    int size;
    unsigned lds;        /* static shared memory, bytes */
    unsigned frame;      /* local memory per thread, bytes */
    unsigned kernarg;    /* bytes of the PTX parameters (the hidden ones follow at hidden) */
    unsigned hidden;
    int nparam;
    unsigned *poff, *psize; /* each parameter's offset and size */
    int nvgpr, nsgpr;
    unsigned maxntid;    /* .maxntid / .reqntid (0: 1024) */
};

/* the device globals of a set of modules: each kernel's table PG_H_GTAB holds their addresses in this order */
struct pg_global {
    char *name;
    int space;           /* 1 .global, 2 .const */
    unsigned long size;
    unsigned align;
    unsigned char *init; /* size bytes, or 0 (zero) */
    int ext;             /* .extern: defined by another module (resolved by name) */
};

struct pg_program {
    struct pg_kernel *k;
    int nk;
    struct pg_global *g;
    int ng;
    unsigned gfxv;       /* the target (gcn_target) */
};

/* Compiles every kernel (.entry) of the texts (PTX modules that call each other's functions by name) for t.
   0 and why (256 bytes) when something is not done yet. */
int pg_compile(const struct gcn_target *t, const char *const *texts, int ntext, struct pg_program *out, char *why);
void pg_free(struct pg_program *p);

/* the program as an HSA code object (pg_elf.c), and back (that, or pg_save_blob's PG_MAGIC blob) */
int pg_save(const struct pg_program *p, unsigned char **out, size_t *size);
int pg_load(const unsigned char *b, size_t size, struct pg_program *p);
#define PG_MAGIC "AMDPG001"

/* (pg_lower.c, internal) */
struct pg_ctx;
#endif
