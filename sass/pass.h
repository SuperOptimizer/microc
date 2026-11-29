/* pass.h - edits of ptxas output: a cubin in, a cubin out (pass.c). */
#ifndef SASS_PASS_H
#define SASS_PASS_H
#include "cubin.h"
#include "sass.h"
#include <stddef.h>

/* one instruction of a lifted code section */
struct sp_ins {
    struct sass_insn in;
    int id;    /* its identity: what a branch refers to; stable under insertion */
    int tgt;   /* id of the instruction its pc-relative operand names, or -1 */
    int relf;  /* index of that operand's field, or -1 */
    long old;  /* byte offset it had in the section, -1: new */
    int label_of_old; /* inserted taking over the label of the instruction after it */
};

struct sp_func {
    struct cubin *cu;
    int sec; /* the code section */
    struct sp_ins *v;
    int n, cap;
    int oldn;     /* instructions the section had */
    long oldsize; /* bytes */
    int nextid;
    int nraw;     /* instructions with no class, carried as they were */
    long nput;    /* instructions a pass put in */
};

/* Lift code section sec.  0, or 1 with the reason in why (256 bytes). */
int sp_lift(struct cubin *cu, int sec, struct sp_func *f, char *why);
/* Insert before position at.  takes_label: branches to the instruction that
 * was at that position reach the new one first. */
struct sp_ins *sp_insert(struct sp_func *f, int at, const struct sass_insn *in, int takes_label);
void sp_delete(struct sp_func *f, int at);
/* Write the section back and repair every code offset in the file.  The
 * caller runs cubin_layout afterwards. */
int sp_emit(struct sp_func *f, char *why);
void sp_free(struct sp_func *f);
int sp_is_nop(const struct sass_insn *in);

/* Run the named pass over a cubin image.  0: *out (malloc) holds the new
 * image; otherwise why (256 bytes) says what stopped it.  Passes:
 *   id        lift and emit; fails unless the file comes back byte for byte
 *   drain     every instruction: usched 0, reuse flags cleared
 *   stall15   every stall 15, reuse flags cleared
 *   noreuse   reuse flags cleared
 *   nop1      a NOP of stall 1 before every instruction (nop0: a draining
 *             one); the instruction before loses its reuse flags
 *   nopk1     the same, reuse flags left alone
 *   clob      before every instruction, a MOV of junk into a register that
 *             nothing wants there (the check of roles.c / flow.c); clobd:
 *             the instruction before it drains as well */
int sp_run(const char *pass, const unsigned char *img, size_t len, unsigned char **out, size_t *olen, char *why);

#endif
