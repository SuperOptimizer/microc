/* px_elf.h - a cubin written from PTX text alone (px_elf.c). */
#ifndef PX_ELF_H
#define PX_ELF_H

#include <stdio.h>
#include <stddef.h>

/* The kernels of the PTX texts of a program (a module and the libraries it calls), compiled (px_cc.h) and put
   into a cubin of our own: *out (malloc), *olen. Returns the number of kernels, or -1 with why (256 bytes)
   when something in the texts is not done yet: nothing of the kind is left to another compiler. A line for
   each kernel goes to log if it is not 0. */
int px_cubin(const char *const *text, int ntext, unsigned char **out, size_t *olen, FILE *log, char *why);

#endif
