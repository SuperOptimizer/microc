/* gsp.h - starting an NVIDIA GPU without NVIDIA's kernel driver: its firmware, the resource manager that runs on the
   card's own processor (the GSP), is loaded and started from a program, and then answers what the kernel driver would
   (objects, controls). Cards of the GB20x family (GeForce RTX 50); docs/nvrm.md, "Without the kernel driver".

   The card is reached through struct gsp_bus, so that the same code drives one that VFIO gives (gsp_vfio.c) and the one
   that the tests make up (tests/fakecard.c). */
#ifndef GSP_H
#define GSP_H
#include <stddef.h>
#include "gsp_abi.h"

struct gsp_bus {
    void *at;                                                     /* whatever the functions need */
    gsp_u32 (*rd)(void *at, gsp_u32 reg);                         /* BAR0 */
    void (*wr)(void *at, gsp_u32 reg, gsp_u32 v);
    gsp_u32 (*cfg)(void *at, unsigned off, unsigned bytes);       /* the configuration space */
    int (*master)(void *at, int on);                              /* the card may reach memory, or not; 0 */
    int (*reset)(void *at);                                       /* 0 */
    /* zeroed memory that the card reaches, and in page[] where it sees each 4 KB of it: one after the other if
       `together` is asked (2 MB at most), anywhere else. 0: none, and why */
    void *(*dma)(void *at, size_t size, int together, gsp_u64 *page, char *why);
    void (*dma_free)(void *at, void *p, size_t size);
    /* memory of the caller's (whole pages) that the card reaches from now on, until take_back; the
       same is not lent twice at a time. 0; or -1, and why */
    int (*lend)(void *at, void *p, size_t size, gsp_u64 *page, char *why);
    void (*take_back)(void *at, void *p, size_t size);
    /* a part of BAR1, from off on, at the address `where`, which is free (munmap ends it). 0, or -1 */
    int (*look)(void *at, void *where, gsp_u64 off, size_t size);
    void (*wait)(void *at, unsigned us);
    gsp_u64 (*now)(void *at);                                     /* us */
    void (*say)(void *at, const char *line);                      /* what the card reports by itself; may be 0 */
    gsp_u64 bar[6];                                               /* where the CPU has the BARs */
    volatile void *vram;                                          /* BAR1: the card's memory from its start, as far */
    gsp_u64 vram_size;                                            /* as the CPU sees it; 0: not at all */
    int combined;                                                 /* what is written there goes in lines of 64 bytes, not one by one */
    unsigned domain, bus, dev, fn;
};

struct gsp;
/* Starts the firmware in the directory fw (flat, or as linux-firmware has it under nvidia/): 0, or the card is as after
   a reset and why (256 bytes) says what was wrong. */
struct gsp *gsp_start(const struct gsp_bus *b, const char *fw, char *why);
/* The firmware ends and the card no longer reaches memory. 0, or -1 and why (the card had to be reset). */
int gsp_stop(struct gsp *g, char *why);

/* An object of the class cls named `object` (a number of the caller's choice) under parent; the parameters go there and
   back. 0; or NVIDIA's status (nvstatuscodes.h); or -1: the firmware does not answer (gsp_why), nor will it again. */
long gsp_rm_alloc(struct gsp *g, gsp_u32 client, gsp_u32 parent, gsp_u32 object, gsp_u32 cls, void *params, gsp_u32 size);
long gsp_rm_control(struct gsp *g, gsp_u32 client, gsp_u32 object, gsp_u32 cmd, void *params, gsp_u32 size);
long gsp_rm_free(struct gsp *g, gsp_u32 client, gsp_u32 parent, gsp_u32 object);
/* what the firmware has to say by itself meanwhile (errors: gsp_bus.say). 0, or -1 */
int gsp_poll(struct gsp *g);
const char *gsp_why(struct gsp *g);

const struct gsp_static *gsp_info(struct gsp *g);
const char *gsp_chip(struct gsp *g);     /* "GB206" */
const char *gsp_version(struct gsp *g);  /* the firmware's, "570.144" */
gsp_u64 gsp_vram(struct gsp *g);         /* bytes */

/* ---- memory (gsp_mem.c) ---- */
/* The card's memory, an address space for its engines (57 bits; pages of 512 MB, 2 MB, 64 KB and 4 KB) with page tables
   in the card's memory, and which addresses are free. One caller at a time. What fails says why with gsp_why, but is not
   the end of the firmware, unless that no longer answers. */
struct gsp_mem;
enum { /* kinds */
    GSP_VRAM,                                    /* the card's memory; in pieces, if it has to be */
    GSP_VRAM_SEEN,                               /* in one piece, where the CPU sees it, too */
    GSP_HOST,                                    /* the computer's */
    GSP_LENT,                                    /* the computer's, and the caller's (gsp_mem_lend only) */
    GSP_WHOLE = 16                               /* | GSP_VRAM: in one piece */
};
struct gsp_seg { gsp_u64 at, size; };
struct gsp_buf {
    gsp_u64 va, size;                            /* the card's address of it; size as asked, up to whole pages */
    void *cpu;                                   /* 0: the CPU does not see it */
    int kind, nseg;
    struct gsp_seg *seg;                         /* where it is, in the card's memory or as the card sees the computer's */
};
struct gsp_mem *gsp_mem_open(struct gsp *g);     /* 0: gsp_why */
/* All of it is forgotten; the buffers were freed before, and nothing uses the address space any more: the firmware is told
   (gsp_mem_detach), or stopped. */
void gsp_mem_close(struct gsp_mem *m);
/* at the address va, or at a free one if that is 0. Its content is what was there before. 0, or -1 */
int gsp_mem_alloc(struct gsp_mem *m, gsp_u64 size, int kind, gsp_u64 va, struct gsp_buf *b);
gsp_u64 gsp_mem_size(gsp_u64 size);              /* what b->size will be */
/* memory that is there already, for the card at the address va, until gsp_mem_free. Whole pages. 0, or -1 */
int gsp_mem_lend(struct gsp_mem *m, void *p, gsp_u64 size, gsp_u64 va, struct gsp_buf *b);
/* a GSP_VRAM_SEEN is at the address `where` for the CPU, too, until munmap. 0, or -1 */
int gsp_mem_look(struct gsp_mem *m, const struct gsp_buf *b, void *where);
int gsp_mem_free(struct gsp_mem *m, struct gsp_buf *b); /* -1: the card may still use it, so it is still there */
/* Addresses without memory: a free range (0: none), and back. */
gsp_u64 gsp_va_take(struct gsp_mem *m, gsp_u64 size, gsp_u64 align);
int gsp_va_give(struct gsp_mem *m, gsp_u64 va, gsp_u64 size);
/* The pieces one after the other at va, which nothing is mapped at; and what was mapped by one or more such calls gone
   again, from the card's own translations, too. host: the pieces are the computer's memory. 0, or -1 and nothing changed */
int gsp_map(struct gsp_mem *m, gsp_u64 va, const struct gsp_seg *s, int n, int host);
int gsp_unmap(struct gsp_mem *m, gsp_u64 va, gsp_u64 size);
/* The address space for an object of FERMI_VASPACE_A: one that the firmware manages itself gets the tables above its own
   part of the addresses (GSP_VA_ITS); one that is said to be somebody else's (IS_EXTERNALLY_OWNED) gets all. As rm_*. */
#define GSP_VA_ITS 0x100000000ull                /* 4 GB, 512 MB of it: never ours */
#define GSP_VA_ITS_SIZE 0x20000000ull
long gsp_mem_share(struct gsp_mem *m, gsp_u32 client, gsp_u32 vaspace);
long gsp_mem_attach(struct gsp_mem *m, gsp_u32 client, gsp_u32 device, gsp_u32 vaspace);
long gsp_mem_detach(struct gsp_mem *m, gsp_u32 client, gsp_u32 device, gsp_u32 vaspace);
/* bytes that are free; all that there are for us */
void gsp_mem_left(struct gsp_mem *m, gsp_u64 *left, gsp_u64 *all);

/* ---- work (gsp_chan.c) ---- */
/* The card made ready for work: an address space (gsp_gpu_mem), and in it a queue for kernels and one for copies. What is
   given to them is done in that order, and later: gsp_wait. One caller at a time. 0: gsp_why. */
struct gsp_gpu;
struct gsp_gpu *gsp_open(struct gsp *g);
struct gsp_mem *gsp_gpu_mem(struct gsp_gpu *u);
/* For a caller that fills rings itself (nvrm.c): the same without the two queues. gsp_ring makes one; those for the
   graphics engine (GSP_KERNELS, GSP_COPIES) run after gsp_run, or at once if that was before. */
struct gsp_gpu *gsp_open_bare(struct gsp *g);
enum { GSP_COPIES = 0,                           /* copies in turns with the kernels */
       GSP_KERNELS = 1,                          /* kernels: the second and later ones beside the first's */
       GSP_COPY0 = 9, GSP_COPY9 = 18 };          /* a copy engine that has nothing to do with the kernels, if there is that one */
#define GSP_RING 1024                            /* entries */
struct gsp_ring { volatile gsp_u64 *ring; volatile gsp_u32 *put; gsp_u32 token, id, engine; }; /* token: for GSP_DOORBELL */
int gsp_ring(struct gsp_gpu *u, int what, struct gsp_ring *r); /* 0, or -1 */
int gsp_run(struct gsp_gpu *u);
struct gsp_shape { gsp_u32 sm_version, gpcs, tpc_per_gpc, sm_per_tpc, warps_per_sm, sms; }; /* as there can be; sms: as there are */
const struct gsp_shape *gsp_gpu_shape(struct gsp_gpu *u);
long gsp_gpu_control(struct gsp_gpu *u, gsp_u32 cmd, void *p, gsp_u32 size); /* of our "subdevice" */
/* The channels are gone, and nothing uses the memory any more: then other buffers can go. gsp_shut does it, too. */
int gsp_halt(struct gsp_gpu *u);
/* All of it gone again; other buffers of gsp_gpu_mem were freed before. -1: the firmware does not do it, so the card may
   still use the memory: it stays, and the card should be stopped. */
int gsp_shut(struct gsp_gpu *u);
int gsp_copy(struct gsp_gpu *u, gsp_u64 to, gsp_u64 from, gsp_u64 size); /* the card's addresses; 0, or -1 */
struct gsp_launch {
    gsp_u64 code;                                /* where the program is: a multiple of 128; the 4 KB behind it are there, too */
    gsp_u32 code_size, regs, barriers;           /* its registers a thread, and barriers (0: it has none) */
    gsp_u32 shared;                              /* bytes of shared memory a block */
    gsp_u32 grid[3], block[3];                   /* blocks, threads a block */
    const void *params; gsp_u32 nparams;         /* bytes, as they are in the constant bank from 0x380 on */
};
/* A kernel without a stack frame to speak of (448 bytes a thread) and without constants of its own. 0, or -1 */
int gsp_launch(struct gsp_gpu *u, const struct gsp_launch *l);
/* until all is done, at most so long. 0; or -1: it is not, or an error stopped the queues, and that is the end of them */
int gsp_wait(struct gsp_gpu *u, gsp_u64 us);
/* an error of a channel that the firmware has told us of: the first; 0: none */
const struct gsp_rc *gsp_stopped(struct gsp *g);

/* for gsp_mem.c and gsp_chan.c */
long gsp_rpc(struct gsp *g, gsp_u32 fn, void *p, gsp_u32 size);      /* 0, the firmware's status, or -1 */
int gsp_say(struct gsp *g, int dead, const char *format, ...);       /* for gsp_why; -1 */
const struct gsp_bus *gsp_bus(struct gsp *g);

/* The card at a PCI address ("0000:01:00.0"), or the n-th NVIDIA GPU that vfio-pci has ("#0"), through VFIO: with an
   I/O MMU, or without (on micros always). 0, or -1 and why. */
int gsp_vfio_open(struct gsp_bus *b, const char *addr, char *why);
void gsp_vfio_close(struct gsp_bus *b);
int gsp_vfio_count(void);                        /* how many "#n" there are */
/* in the child of a fork: only its copies of the files go; the card is the parent's */
void gsp_vfio_forget(struct gsp_bus *b);
#endif
