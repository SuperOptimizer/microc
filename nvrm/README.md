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
| `gsp.h`, `gsp.c`, `gsp_mem.c`, `gsp_chan.c`, `gsp_vfio.c`, `gsp_abi.h`, `ranges.h` | a card without NVIDIA's kernel driver: its firmware started and spoken to through VFIO, its memory and page tables, and queues for kernels and copies (GeForce RTX 50; not yet run on a real one, `docs/nvrm.md`) |
| `own.h`, `own.c` | `nvrm.h` on such a card: what `nvrm.c` asks for instead of the kernel's driver |
| `share.h`, `share.c`, `serve.c` | such a card for several processes at once: its server, and what they say to each other |
| `gsptool.c` | `nvgsp [CARD [FIRMWARE-DIR]]`: starts that firmware, says what card it is, makes page tables, copies and runs a first kernel (`gsp_vadd.h`), stops it. `nvgsp serve` starts it for all programs that want it, until it is stopped |
| `kit/` | what tries all that on a machine with a card, and writes a log: `cardtest.sh` takes the card from its driver and gives it back, `run.c` does the tries, `mkkit.sh` packs them |
| `t/` | the smoke test's kernels |
| `docs/nvrm.md` | design, measurements, status |

Build and test:

    make MCC=/path/to/mcc SASS=/path/to/sassy     # build/: libnvrm.a nvrmtool mcuda-smi ioctlspy.so cubench nvgsp
    make test                                     # CPU-side tests, no GPU
    make gpu-test GPU=0                           # smoke test on a GPU
    make kit MICROC=DIR MICROS=DIR                # one file with all that a machine with a card needs for a try
    make hooks                                    # pre-commit check of site details

Local settings (MCC, SASS) go in `config.mk`. Words the pre-commit check should refuse (machine names, user
names) go in `.precommit.local`. git ignores both files.

Environment: `NVRM_VARAND=0` gives the fixed GPU address layout, for debugging. `NVRM_TIMESLICE_US` sets the
channel group's timeslice (default 2048; 0 keeps RM's default). `MCUDA_NVRM_SYNC=1` waits for each launch.

Where there is no NVIDIA driver but VFIO has a card, nvrm starts the card itself (`NVRM_GSP=0`: never; `NVRM_GSP=1`: also beside a driver).
`NVRM_FW` is the directory with the card's firmware for that and for `nvgsp` (default `/lib/firmware/nvidia`);
one process at a time has it that way, or all that want to if `nvgsp serve` runs (its socket is in `NVRM_SERVE`, default `/run/nvrm`).
`sh scripts/firmware.sh DIR` downloads it (64 MB, NVIDIA's licence).

License: MIT.
