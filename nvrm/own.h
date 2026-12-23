/* own.h - a card that we started ourselves (gsp.h), as nvrm.c needs one: what it does through the kernel's driver
   otherwise. For any thread: a lock for each card. What fails says why in 256 bytes. */
#ifndef OWN_H
#define OWN_H
#include "gsp.h"

/* 1: the cards are to be had that way. NVRM_GSP=1 or 0 says so; without it, if the kernel has no driver of NVIDIA's and
   vfio has a card. */
int own_wanted(void);
int own_count(void);
struct own;
struct own *own_open(int n, char *why); /* the n-th; its firmware is in the directory NVRM_FW, or /lib/firmware/nvidia */
/* If the card has a server (nvgsp serve; its socket is in the directory NVRM_SERVE, or /run/nvrm; 0: do not ask), through
   that; then other processes may have it, too, and this is 1: */
int own_shared(struct own *o);
struct own_holder { gsp_u32 pid; gsp_u64 bytes; };
int own_holders(struct own *o, struct own_holder *h, int most); /* who has how much of its memory: how many */
void own_close(struct own *o);          /* the memory goes, too, that it was asked for or lent */
void own_forget(void);                  /* in the child of a fork: they are the parent's */

struct own_card {
    char name[64], chip[16], version[16];
    unsigned char uuid[16];
    struct gsp_shape shape;
    unsigned bus_width, l2, domain, bus, dev;
    gsp_u64 seen; /* how much of its memory the CPU sees */
};
void own_card(struct own *o, struct own_card *c);
void own_card_of(struct gsp *g, struct gsp_gpu *u, const struct gsp_bus *b, struct own_card *c); /* (for serve.c) */
void own_left(struct own *o, gsp_u64 *all, gsp_u64 *left);
int own_pstate(struct own *o); /* 0, 2, ...; -1 */

/* Memory at the address va, for the card and, but for GSP_VRAM, for the CPU; both have size bytes from va to themselves,
   up to gsp_mem_size(size). 0, and why. */
struct own_mem;
struct own_mem *own_alloc(struct own *o, int kind /* GSP_VRAM, GSP_VRAM_SEEN, GSP_HOST */, gsp_u64 size, gsp_u64 va, char *why);
struct own_mem *own_lend(struct own *o, void *p, gsp_u64 size, char *why); /* the caller's, at its own address: whole pages */
int own_free(struct own *o, struct own_mem *m, char *why); /* -1: the card may still use it, so it is still there */

int own_ring(struct own *o, int what, struct gsp_ring *r, char *why); /* gsp_ring */
int own_run(struct own *o, char *why);
void own_bell(struct own *o, gsp_u32 token);
/* 1: an error stopped a channel, or the firmware (then r->type is 0): which and why. 0: not that we know */
int own_stopped(struct own *o, struct gsp_rc *r, char *why);
#endif
