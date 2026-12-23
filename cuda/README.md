# microcuda

microcuda (mcuda) is the CUDA run time of [microc](https://github.com/SuperOptimizer/microc)'s `mcc`: the CUDA driver and
runtime APIs, cuBLASLt, and a PTX engine that runs kernels on the CPU (parse, exec, ops, a JIT to C and to x86-64). It
also runs kernels on GPUs:
- `hw/`: NVIDIA GPUs, on [nvrm](https://github.com/SuperOptimizer/nvrm) or on NVIDIA's libcuda, with
  [sassy](https://github.com/SuperOptimizer/sassy)'s own SASS;
- `amd/` and `hw/amd.c`: AMD GPUs, on the KFD;
- `metal.c` and `msl.c`: Apple GPUs.

`mux/` builds the library that chooses between the CPU run time and the GPU's when the program runs.

microc vendors microcuda at `cuda/`, pinned in its `deps.lock` (`mkdeps.sh`), next to `sass/` (sassy), `nvrm/` and
`libc/`. The sources include those as `../../sass/...` and `../../nvrm/...`. The scripts run from microc's root:

    sh cuda/mkcuda.sh MCC DIR [hw]        # build and install mcuda (and mcudahw) with MCC into DIR
    sh cuda/tests/cuda.sh DIR             # the CPU run time's tests; tests/*.sh for the rest (GPU ones skip without one)

    sh cuda/tests/gspcard.sh DIR          # programs on nvrm's made-up card: all of the GPU's way but the machine code,
                                          # whose place the CPU engine takes (no GPU needed)

Standalone, with [microbuild](https://github.com/SuperOptimizer/microbuild): `microbuild` builds `build/cudahw` (mcudahw, the
run time on NVIDIA's driver) by the same script in a microc-shaped tree of copies (`scripts/stage.sh`; `MCC`, and
`SASS`/`NVRM`/`LIBC` checkouts, default `../sassy`, `../nvrm`, `../microlibc`): the same bytes as microc's for the same
sources. `microbuild test :precommit`.

| path | what |
|---|---|
| `driver.c`, `rt.c`, `cublaslt.c`, `algo.c` | driver and runtime APIs, cuBLASLt, algorithms |
| `ptxparse.c`, `ptxexec.c`, `ptxops.c`, `jit.c`, `jitx64.c` | the PTX engine |
| `include/`, `devinc/` | the CUDA headers mcc reads `.cu` files with |
| `hw/` | mcudahw: NVIDIA GPUs (nv.c on nvrm, drv.c on libcuda), own SASS (sass.c), AMD (amd.c) |
| `amd/` | the AMD back end: PTX to GCN/RDNA, the KFD |
| `mux/` | the CPU/GPU choosing library |
| `tests/` | the run time's tests |

## Profiling (mcudahw, any NVIDIA GPU, no counters)

- `MCUDA_PROFILE=1`: every launch waited for and timed, by kernel.
- `MCUDA_PROF=1`: a light profiler: each launch timed with events (no waits), one `mcuda-prof` line a kernel at exit
  (launches, time, sizes, registers, shared memory, occupancy), to `MCUDA_PROF_OUT` (an absolute path) or standard error.
- `MCUDA_PROF=cta`: as 1, plus each block's start and end by `%globaltimer` (the PTX is instrumented): achieved occupancy.
- `MCUDA_PROF=phase`: as 1, plus where each kernel's warps spend their cycles, by `%clock64` (the PTX is instrumented, so
  own SASS and ptxas get the same probes). Each warp reads its SM's cycle counter at entry, before the first instruction
  whose PTX text holds `MCUDA_PROF_MARK` (default `mma.`: a conv's or GEMM's main loop), after the last one, and at its
  end; `#mcuda-phase` lines give the mean cycles a warp before the first mark (prologue), from the first to the last, and
  after (epilogue). A warp that reaches no mark counts everything as prologue.

cta and phase wait for each launch and see only launches outside a CUDA graph's capture (nwc: `NWC_GRAPH=0`).

Site settings stay out of this public repo. `scripts/precommit.sh` (`git config core.hooksPath .githooks`) refuses
host names, addresses, keys and home paths. Words to refuse beyond its patterns go in `.precommit.local`, which git
ignores.

License: MIT.
