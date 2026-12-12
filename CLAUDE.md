# microc (mcc): working notes for Claude

microc is our own toolchain: mcc (C compiler, assembler, linker, archiver), its C libraries, mbox, mcuda (CUDA runtime:
CPU emulator and the real-GPU path, cuda/hw/) and the own SASS assembler (sass/: sm_120, sm_100/sm_103, Ampere/Ada).
nwc (~/nwc) is built only by mcc and JITs through it; a bug that nwc hits is fixed here, not worked around there.

## Machines
- Laptop (WSL): build and CPU tests. **No GPU jobs on the laptop.**
- The GPU desk machine (ssh; its name in your local notes; 32 cores, 2x RTX 5060 Ti sm_120): GPU tests. Pods only when the user asks.
- AMD gfx1036 (64 KB LDS): GPU tests must fit the device's opt-in limits; don't hard-code NVIDIA's 96+ KB smem.

## Build, test, install
    make                     # mcc + libc (stage0)
    make test                # the suite, parallel (J=N; J=1 serial)
    make x64 && make cuda    # x86-64 Linux toolchain + mcuda
    GPU=1 make test-x64-cuda # on the GPU machine (NVIDIA and AMD)
    make desk-install DEST=~/.local/mcc-<rev>   # a self-contained install for nwc
- An install for nwc also needs `linux-x64/ext` (blosc, zstd, lz4, z). Copy it from the previous install if
  desk-install did not produce it.
- New mcc for nwc: install to ~/.local/mcc-<rev> (laptop and the GPU desk machine), point ~/.local/mcc at it, and update nwc's
  README tested rev in the same round.

## SASS
- sass/ is sassy (github.com/SuperOptimizer/sassy), vendored at the pin in deps.lock: don't edit it here. Change sassy,
  run its `make test` (tests/golden.sh's sums move with any change to a kernel's code), then `sh mkdeps.sh sassy <sha>`.
- libc/ is microlibc (github.com/SuperOptimizer/microlibc), vendored the same way, its build scripts with it (`sh libc/mklxlibc.sh`
  ...): change microlibc, run its `make test MCC=...` and this make test, then `sh mkdeps.sh microlibc <sha>`.
- Own SASS is the default for nwc (`MCUDA_SASS=own`); ptxas only as a reference. A kernel the assembler refuses falls
  back to the driver and is logged: treat each fallback as a bug.
- `MCUDA_SASS_BISECT=MASK:VALUE` (+ `MCUDA_VERBOSE`, `MCUDA_SASS_BISECT_DUMP=DIR`) halves the kernels made by own SASS
  to find a miscompiled one.
- Perf changes in the assembler/scheduler: byte-compare SASS where output should not change; measure nwc step_ms
  against ptxas where it should (own SASS was 42% slower than ptxas on ink3d at the ultra batch).
- Precompile workers for own SASS make no CUDA context; keep it that way (each context is ~128-300 MB and slow).

## Integration
- Work goes to **main**; branches merge main often. microc main and nwc main are pushed together when they depend
  on each other.
- Keep `make test` green (1098+ tests), tc5, and x64cuda GPU=1 on NVIDIA and AMD.
- After merging: delete merged branches and worktrees (local + origin).

## Rules
- Few agents (one or two), ask before more; never interrupt the B300/sm_103 agent.
- No `rm` with globs, no `cd x && rm`. Never touch scroll data (/data/ultra-corpus, /vesuvius, ~/nas).
- Commits end with the session's Co-Authored-By / Claude-Session lines.
