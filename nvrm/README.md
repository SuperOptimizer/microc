# nvrm

NVIDIA GPUs through the stock kernel driver's own interface (the RM API on `/dev/nvidiactl`, `/dev/nvidiaN` and
`/dev/nvidia-uvm`), with nothing of NVIDIA's user space: no libcuda, no NVML, no ptxas. It provides device
open, memory, GPFIFO channels, cubin load, QMD launch, graphs (chained QMDs), semaphores and events.

It is the driver under [microcuda](https://github.com/SuperOptimizer/microcuda)'s `MCUDA_DRIVER=nvrm`. It is built
by [microc](https://github.com/SuperOptimizer/microc)'s `mcc`, and it reads cubins with
[sassy](https://github.com/SuperOptimizer/sassy)'s cubin reader. microc vendors it at `nvrm/`, pinned in its `DEPS`.

| file | what |
|---|---|
| `nvrm.h`, `nvrm.c` | the library |
| `nvrmtool.c` | `cubin IN.ptx OUT.cubin` (sassy's own SASS), `info`, `run CUBIN [N] [GPU]` |
| `smi.c` | `mcuda-smi`: GPUs, memory, utilisation, pstate and processes, like nvidia-smi |
| `ioctlspy.c` | LD_PRELOAD logger of every `/dev/nvidia*` ioctl, the reference trace of libcuda |
| `cubench.c` | the same measurements on libcuda (dlopen'ed), for comparison |
| `t/` | the smoke test's kernels |
| `docs/nvrm.md` | design, measurements, status |

Build and test:

    make MCC=/path/to/mcc SASS=/path/to/sassy     # build/: libnvrm.a nvrmtool mcuda-smi ioctlspy.so cubench
    make test                                     # CPU-side tests, no GPU
    make gpu-test GPU=0                           # smoke test on a GPU
    make hooks                                    # pre-commit check of site details

Local settings (MCC, SASS) go in `config.mk`. Words the pre-commit check should refuse (machine names, user
names) go in `.precommit.local`. git ignores both files.

Environment: `NVRM_VARAND=0` gives the fixed GPU address layout, for debugging. `NVRM_TIMESLICE_US` sets the
channel group's timeslice (default 2048; 0 keeps RM's default). `MCUDA_NVRM_SYNC=1` waits for each launch.

License: MIT.
