/* sass.c: the kernels' code made by ourselves - PTX to a cubin by sass/ (px_parse, px_isel, px_ra, px_cc, px_elf and
   the scheduler), which the files sx_*.c compile into the run time. mod.c asks for it (job_own) for a unit that
   mcc compiled with --cuda-sass=own or with MCUDA_SASS=own; the driver then only loads and launches. */
#include "../../sass/px_elf.h"
#include "../../sass/sass.h"
#include "hw.h"
#include <stddef.h>
#include <stdio.h>

/* what a cubin in the cache was made by: the sources of our assembler (MCUDA_SASS_STAMP, a checksum of sass/ and
   cuda/hw/ that cuda/mkcuda.sh / mkmux.sh pass), else the build's time - which mcc fixes at Jan 1 1970: a cache would then
   hand back cubins of an older assembler */
#define SX_STR2(x) #x
#define SX_STR(x) SX_STR2(x)
#ifdef MCUDA_SASS_STAMP
const char hw_sass_stamp[] = "src " SX_STR(MCUDA_SASS_STAMP);
#else
const char hw_sass_stamp[] = __DATE__ " " __TIME__;
#endif

/* The cubin (malloc) of the kernels in the texts, or -1 with why (256 bytes): something in them is not done yet. */
int hw_sass_cubin(const char *const *text, int ntext, unsigned char **out, size_t *olen, char *why)
{
    /* the code is the device's: sm_120 (Blackwell), sm_100 / sm_103 (B200, B300), sm_89 (Ada), sm_86 / sm_80 (Ampere) */
    int maj = 0, min = 0;
    hw.DeviceGetAttribute(&maj, 75, hw_dev);
    hw.DeviceGetAttribute(&min, 76, hw_dev);
    if (!sass_set_sm(maj * 10 + min)) {
        sprintf(why, "no tables of our own for sm_%d%d (sm_80, sm_86, sm_89, sm_100, sm_103, sm_120)", maj, min);
        return -1;
    }
    {
        /* (a driver before CUDA 13 reads only ptxas 12's ELF header on Ampere / Ada) */
        int ver = 0;
        px_elf_abi7 = !hw.DriverGetVersion(&ver) && ver > 0 && ver < 13000;
    }
    return px_cubin(text, ntext, out, olen, 0, why);
}
