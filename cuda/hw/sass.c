/* sass.c: the kernels' code made by ourselves - PTX to a cubin by sass/ (px_parse, px_isel, px_ra, px_cc, px_elf and
   the scheduler), which the files sx_*.c compile into the run time. mod.c asks for it (job_own) for a unit that
   mcc compiled with --cuda-sass=own or with MCUDA_SASS=own; the driver then only loads and launches. */
#include "../../sass/px_elf.h"
#include <stddef.h>

/* what a cubin in the cache was made by: one build of this library */
const char hw_sass_stamp[] = __DATE__ " " __TIME__;

/* The cubin (malloc) of the kernels in the texts, or -1 with why (256 bytes): something in them is not done yet. */
int hw_sass_cubin(const char *const *text, int ntext, unsigned char **out, size_t *olen, char *why)
{
    return px_cubin(text, ntext, out, olen, 0, why);
}
