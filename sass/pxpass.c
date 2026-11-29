/* pxpass.c - pass px of the shim and of sasstool: our own code into the cubin the driver made of PTX texts
 * (docs/sass-sm120.md, section 4b).  The work is px_cc.c's (px_install_texts: selection, registers,
 * assembly, the frame, globals and constants from the container, the attributes that describe the code);
 * this is the entry the shim calls, with the log where it is wanted.
 *
 * A line a kernel goes to stderr and, appended, to the file SASS_PXLOG names.  PX_ONLY / PX_SKIP / PX_SCHED
 * are px_cc.c's (a kernel's name or part of it; ss_schedule instead of the drain). */
#include "pass.h"
#include "px_cc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int sp_run_px(const char *const *text, int ntext, const unsigned char *img, size_t len, unsigned char **out,
              size_t *olen, char *why)
{
    const char *fn = getenv("SASS_PXLOG");
    FILE *log = fn && fn[0] ? fopen(fn, "a") : 0;
    int r;
    *out = 0;
    *olen = 0;
    why[0] = 0;
    r = px_install_texts(text, ntext, img, len, out, olen, log ? log : stderr, why);
    if (log) fclose(log);
    return r < 0;
}
