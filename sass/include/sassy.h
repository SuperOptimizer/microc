/* sassy.h - sassy's C API, as mcc, mcuda and nvrm call it. One include for the whole surface; each header below
   can also be included alone (microc's glue includes them from the vendored tree at sass/).

   SASSY_API is bumped when a declaration below changes its meaning; additions keep it.

   sass.h      the SASS tables: sass_set_sm / sass_tab (the target), sass_decode / sass_encode / sass_print /
               sass_insn_key (one instruction)
   cubin.h     the cubin (ELF) reader and writer: cubin_read / cubin_layout / cubin_write / cubin_free and the
               symbol and relocation walkers
   px_cc.h     PTX to SASS for one function: px_compile / px_code_free; px_install / px_install_texts (a module's
               kernels into a cubin image); px_fast (PX_FAST: one try per kernel)
   px_elf.h    PTX texts to a whole cubin: px_cubin, and the px_cubin_code / px_cubin_post hooks
   px_super.h  the superoptimiser over a kernel's schedule: px_super (with a device timer) / px_super_static
   remark.h    performance remarks: perf_remark and its switches */
#ifndef SASSY_H
#define SASSY_H
#define SASSY_API 1
#include "../sass.h"
#include "../cubin.h"
#include "../px.h"
#include "../px_cc.h"
#include "../px_elf.h"
#include "../px_super.h"
#include "../remark.h"
#endif
