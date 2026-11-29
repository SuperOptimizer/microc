/* px_asm.h - sm_120 assembler text into instructions (px_asm.c). */
#ifndef PX_ASM_H
#define PX_ASM_H

#include "sass.h"

/* One instruction as nvdisasm writes it (a guard "@P0 " / "@!UP1 " first; a branch's target as an absolute
   address "0x1a0"; a trailing ';' is passed over), standing at address pc. The scheduling fields of *out are
   the ones that hold anywhere (the instruction waits for all before it). 0 and *err when nothing matches. */
int px_asm(const char *line, sass_u64 pc, struct sass_insn *out, const char **err);

#endif
