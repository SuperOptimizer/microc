/* tests/fakevfio.h - the cards of fakecard.c in the place of those that VFIO has (gsp_vfio.c), for all above it: own.c,
   nvrm.c, and what is built on nvrm (mcuda). */
#ifndef FAKEVFIO_H
#define FAKEVFIO_H
#include "fakecard.h"
extern int fakevfio_count;                        /* how many there are: 1 at first (4 at most) */
extern struct fake *fakevfio_card[4];             /* those that are open */
extern void (*fakevfio_new)(struct fake *f, int n); /* what is to be done with a new one before it starts */
extern int fakevfio_forgot;                       /* cards that a child let go of */
extern int fakevfio_left;                         /* pages of the computer's memory that the last one closed still had */
extern int fakevfio_bad;                          /* complaints of those that were closed; a card that still ran is one */
#endif
