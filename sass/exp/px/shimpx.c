/* shimpx.c - sp_run_px for the shim (../shim.c) by way of px_cc.c: built in place of ../../pxpass.c when the
 * front end's own installer is to be tried (mkshimpx.sh). SASS_PXLOG: a file for the line of each kernel. */
#include <stdio.h>
#include <stdlib.h>
#include "px_cc.h"
#include "px_elf.h"

int sp_run_px(const char *const *text, int ntext, const unsigned char *img, size_t len, unsigned char **out, size_t *olen,
              char *why);

int sp_run_px(const char *const *text, int ntext, const unsigned char *img, size_t len, unsigned char **out, size_t *olen,
              char *why)
{
    const char *fn = getenv("SASS_PXLOG");
    FILE *f = fn && fn[0] ? fopen(fn, "a") : 0;
    int r = -1;
    /* PX_ELF: the cubin written by us from the texts (px_elf.c), the driver's only when that is refused */
    if (getenv("PX_ELF")) {
        r = px_cubin(text, ntext, out, olen, f ? f : stderr, why);
        if (r < 0)
            fprintf(f ? f : stderr, "px: a cubin of our own: no (%s)\n", why);
        else
            fprintf(f ? f : stderr, "px: a cubin of our own, %d kernels\n", r);
    }
    if (r < 0)
        r = px_install_texts(text, ntext, img, len, out, olen, f ? f : stderr, why);
    if (f)
        fclose(f);
    return r < 0;
}
