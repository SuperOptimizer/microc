/* px_cc.h - a PTX kernel compiled to sm_120 instructions, and put into a cubin in place of ptxas's (px_cc.c). */
#ifndef PX_CC_H
#define PX_CC_H

#include <stdio.h>
#include "px.h"
#include "sass.h"

struct px_code {
    struct sass_insn *in;
    int *tgt;  /* of each instruction: the index of the one its pc-relative operand names, or -1 */
    int n;
    int nregs; /* R0 ... R<nregs-1> are named */
    long frame; /* bytes of local memory */
};

/* Selection, registers and assembly of one function; every instruction waits for all before it (the schedule
   that holds anywhere). 0 and *err when some part of it is not done yet. */
int px_compile(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);
void px_code_free(struct px_code *c);

/* img is a cubin made from the PTX text ptx (by ptxas, or by the driver's linker): each kernel px_compile takes
   gets its code replaced, the others keep theirs. Returns the number replaced, or -1 with why (256 bytes);
   *out (malloc) is the new image. A line for each kernel goes to log if it is not 0. */
int px_install(const unsigned char *img, size_t len, const char *ptx, size_t ptxlen, unsigned char **out, size_t *olen,
               FILE *log, char *why);

/* The same for a program of several PTX texts (what the driver links: a module and the libraries it calls):
   the kernels of every text are taken, and a call finds its function in any of them. */
int px_install_texts(const char *const *text, int ntext, const unsigned char *img, size_t len, unsigned char **out,
                     size_t *olen, FILE *log, char *why);

/* PX_FAST=1: every kernel made once, without the tries for faster code (px_cc.c) */
int px_fast(void);

#endif
