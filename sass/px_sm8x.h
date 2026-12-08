/* px_sm8x.h - sm_120 assembler text of px into what Ampere (sm_80, sm_86) and Ada (sm_89) have (px_sm8x.c). */
#ifndef PX_SM8X_H
#define PX_SM8X_H

#define PX_XLINE 256 /* one line of the result */
#define PX_XMAX 4    /* lines one instruction becomes at the most */

/* The scratch predicate of the translation: px_ra leaves it alone on these machines (a 64-bit sum is two
   instructions and a carry, a 64-bit compare two and a predicate in between). */
#define PX_SM8X_PRED 6

/* line: one instruction as px_mprint_phys prints it (a guard first if it has one). out gets the instructions
   that do the same on sm_80 / sm_86 / sm_89; returns how many (1 when the text is the same), or -1 with why
   (128 bytes): there is nothing for it there. */
int px_sm8x(const char *line, char (*out)[PX_XLINE], char *why);

#endif
