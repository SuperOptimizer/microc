/* tests/fakecard.h - a GB20x that is not there: as much of one as its firmware's start and its memory need (fakecard.c). */
#ifndef FAKECARD_H
#define FAKECARD_H
#include "../gsp.h"

enum { /* what is wrong with it */
    FAKE_FINE, FAKE_DEAD, FAKE_OTHER_CHIP, FAKE_NO_BOOT, FAKE_NO_RESET, FAKE_STUCK, FAKE_FSP_BUSY, FAKE_FSP_SILENT, FAKE_FSP_REFUSES,
    FAKE_FSP_ODD, FAKE_FMC_ERROR, FAKE_LOCKED, FAKE_NO_QUEUE, FAKE_ODD_QUEUE, FAKE_NO_DONE, FAKE_DONE_BAD, FAKE_BAD_SUM, FAKE_BAD_SEQ,
    FAKE_BAD_LIST, FAKE_FALCON_STEP, FAKE_NEVER_READS, FAKE_CALL_SILENT, FAKE_NO_UNLOAD, FAKE_NO_HALT,
    FAKE_BAD_COUNT, FAKE_NO_INFO, FAKE_NO_FORGET, FAKE_ODD_REGIONS,
    FAKE_NO_GOLDEN, FAKE_NO_STATE, FAKE_NO_CHANNEL, FAKE_HANGS, FAKE_NO_COMPUTE, FAKE_KINDS
};
struct fake;
struct fake *fake_new(void);
void fake_del(struct fake *f);
/* settings by name: vram (MB), fault, running (somebody's firmware is in it already, and it may reach memory), slow (it takes a few looks for
   everything), late (messages are read and come one by one, with others before them), scatter (pages all over the memory), dev,
   window (MB: how much of its memory the CPU sees), regions (its memory is not all for us), full (so many more pages of the
   computer's, and then none), forgetting (somebody has just told it to forget), many (engines: more than one list), dry (copies are only counted: dry_mb), strange (it knows
   no program any more), calls (the log has only messages, and ends with the first object that is freed) */
void fake_set(struct fake *f, const char *name, unsigned v);
int fake_get(struct fake *f, const char *name); /* bad: complaints; pages: of the computer's memory that it still has; forgot: how often its translations; root: it has page tables; resets, master, up, objects; system, small_heap: as it was told;
   golden: there is a golden image; launches, copies, bells (of the door), waits (of one queue for the other), stops: of the channels */
enum { FAKE_VADD, FAKE_EMPTY };
void fake_code(struct fake *f, const void *code, size_t size, int kind); /* a program that it knows by its code: t/vadd.cu's c[i] = a[i] + b[i], or *p = 1 */
/* All other programs: run does what they do. 0, or the error that stops the channel, and where (*at) */
struct fake_launch { gsp_u64 code; const gsp_u32 *bank; gsp_u32 size /* of the bank */, shared, grid[3], block[3]; };
void fake_runner(struct fake *f, gsp_u32 (*run)(void *arg, const struct fake_launch *l, gsp_u64 *at), void *arg);
/* What the page tables have in the card's memory, at the same addresses in this process, where nothing else is; what they
   no longer have, away: for run, which then reads and writes it as the card would. Another card's are away then, too. Of the computer's memory only
   what is lent at its own address is there: that it is already */
void fake_mirror(struct fake *f);
void fake_log(struct fake *f, const char *path); /* what it is told goes there: addresses as what is there */
void fake_bus(struct fake *f, struct gsp_bus *b);

gsp_u32 fake_rd(struct fake *f, gsp_u32 r);
void fake_wr(struct fake *f, gsp_u32 r, gsp_u32 v);
gsp_u32 fake_cfg(struct fake *f, unsigned off, unsigned n);
int fake_master(struct fake *f, int on);
int fake_reset(struct fake *f);
void *fake_dma(struct fake *f, size_t n, int together, gsp_u64 *page);
void *fake_window(struct fake *f); /* the card's memory, as far as the CPU sees it */
/* The address va as the card's engines see it, by the page tables that the firmware was told of, or by what it remembers of
   them: where it is, in the card's memory or (*host) the computer's; how large the page is. ~0: nowhere */
gsp_u64 fake_look(struct fake *f, gsp_u64 va, int *host, gsp_u64 *page);
void *fake_at(struct fake *f, gsp_u64 at); /* the computer's memory that the card sees there */
/* For programs in other processes, whom a server has the card for: their memory, from fake_foreign_at on, is where page(n)
   says, page by page; and their doorbell */
void fake_foreign(struct fake *f, char *(*page)(gsp_u64 n));
gsp_u64 fake_foreign_at(void);
void fake_away(struct fake *f, gsp_u64 at, gsp_u64 n);
void fake_rung(struct fake *f, gsp_u32 v);
int fake_file(struct fake *f); /* its memory, as a file */
int fake_tables(struct fake *f); /* how many page tables there are; it complains of those that are empty */
const char *fake_said(struct fake *f); /* the last line of gsp_bus.say */
#endif
