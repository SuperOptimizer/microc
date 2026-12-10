/* px_elf.h - a cubin written from PTX text alone (px_elf.c). */
#ifndef PX_ELF_H
#define PX_ELF_H

#include <stdio.h>
#include <stddef.h>
#include "px_cc.h"

/* The kernels of the PTX texts of a program (a module and the libraries it calls), compiled (px_cc.h) and put
   into a cubin of our own: *out (malloc), *olen. Returns the number of kernels, or -1 with why (256 bytes)
   when something in the texts is not done yet: nothing of the kind is left to another compiler. A line for
   each kernel goes to log if it is not 0. */
int px_cubin(const char *const *text, int ntext, unsigned char **out, size_t *olen, FILE *log, char *why);

/* Not 0: the code of each kernel comes from here and not from px_compile - instructions written by hand or by a
   generator, under a kernel head parsed from PTX (pxtool sass). px_cubin_nosched: the instructions keep the stall
   counts and barriers they have. */
extern int (*px_cubin_code)(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);
/* Not 0: called with each kernel's code once the scheduler has set its control bits (px_super.c's edits of them). */
extern void (*px_cubin_post)(const struct px_func *f, struct px_code *c);
extern int px_cubin_nosched;
/* px_elf_abi7: Ampere / Ada cubins with ptxas 12's ELF header (OS ABI 0x33, ABI version 7), for a driver before CUDA 13,
   which does not read 13's (a 550 driver faults in cuModuleLoadData); mcuda sets it from the driver's version */
extern int px_elf_abi7;

#endif
