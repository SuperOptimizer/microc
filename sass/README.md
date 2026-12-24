# sassy

sassy is the SASS backend of [microc](https://github.com/SuperOptimizer/microc)'s `mcc`. It turns PTX into NVIDIA GPU
machine code without NVIDIA's ptxas. It contains:

- **The tables:** encoder, decoder and printer for SASS. The targets are sm_120 (Blackwell consumer), sm_103 (B300),
  and sm_89, sm_86 and sm_80 (Ada and Ampere). The tables are in `sm*.def`, compiled to `sasstab*.c`; `gen/` holds the
  generators that probe them.
- **The cubin reader and writer:** `cubin.c`.
- **px, the PTX to SASS compiler:**
  - parsing: `px_parse.c`;
  - instruction selection and its passes: `px_isel.c`;
  - register allocation: `px_ra.c`;
  - scheduling from measured latency tables: `sched.c`, `schedtab*.c`;
  - a static scoreboard and stall check: `hazard.c`;
  - assembly and ELF output: `px_asm.c`, `px_elf.c`;
  - the driver: `px_cc.c`;
  - a superoptimiser: `px_super.c`.
- **The tools:**
  - `sasstool`: decode, encode and check;
  - `pxtool`: PTX to cubin; bench, compare and hazard;
  - `pxreduce`: shrinks a differential case;
  - `pxdiff`: own SASS against ptxas on a GPU.
- **Harnesses:** the experiment harnesses are in `exp/`, the timing budget in `tests/sasstime*`, and the design notes in
  `docs/`.

It is plain C89, with no dependencies beyond a C library.

## Use

    make                 # ./sasstool (CC=mcc or any C89 compiler)
    make pxtool          # ./pxtool
    make test            # the CPU tests; MCC=path/to/mcc adds pxhost (pxtool built by mcc and by cc: the same cubins)
    SASS_SM=120 ./pxtool bench OUTDIR kernels.ptx    # PTX to cubins

`BUILD` describes the same targets for [microbuild](https://github.com/SuperOptimizer/microbuild).

The C API is `include/sassy.h`, an umbrella over `sass.h`, `cubin.h`, `px_cc.h`, `px_elf.h`, `px_super.h` and
`remark.h`.

## In microc

microc vendors this tree at `sass/`, pinned by its `deps.lock`:

    sassy https://github.com/SuperOptimizer/sassy <sha> sass

Its glue files are `src/sx_*.c` (mcc) and `cuda/hw/sx_*.c` (mcuda). Each includes one source from here, so
`mcc --cuda-sass=own` and mcuda's `MCUDA_SASS=own` compile kernels with this code. mcuda keys its kernel cache on the
cksum of the top-level `*.c`, `*.h` and `*.def`.

A change goes here first. microc then bumps the pin with `sh mkdeps.sh sassy <sha>`, and the mcc built from it goes
through nwc's gate.

## Public repository

This repository is public. `make test` runs `tools/check-public.sh`, which refuses:

- IP addresses;
- home directories;
- e-mail addresses other than no-reply ones;
- the patterns in the gitignored `.private-patterns`, such as machine names.

Install the hook with `ln -s ../../tools/pre-commit .git/hooks/pre-commit`. Site details come from the environment.
For example, `exp/px/go.sh` takes the remote GPU as `PX_REMOTE=user@host:` and the scp command as `PX_SCP`.

## Licence

MIT, see LICENSE.
