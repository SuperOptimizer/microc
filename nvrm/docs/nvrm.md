# nvrm: our own libcuda, on the NVIDIA kernel driver's RM API

`cuda/nvrm/` drives an NVIDIA GPU through the stock kernel driver's own interface, with nothing of NVIDIA's user
space: `/dev/nvidiactl` and `/dev/nvidiaN` (the RM API: alloc / control / free / map escapes),
`/dev/nvidia-uvm` (the GPU VA space). It is the AMD KFD spike's counterpart (`amd/kfd.c`, branch nwc/amd). The
references were tinygrad's NV back end (`ops_nv.py`), NVIDIA's open-gpu-kernel-modules at the driver's own tag
(595.99.02), and open-gpu-doc. All three were read, never run.

| file | what |
|---|---|
| `cuda/nvrm/nvrm.h`, `nvrm.c` | device open, memory (VRAM, CPU-mapped VRAM, pinned host), GPFIFO channels (compute + copy), cubin load, QMD V05 launch, semaphores, copy engine |
| `cuda/nvrm/nvrmtool.c` | `cubin IN.ptx OUT.cubin` (our SASS, no ptxas), `info`, `run CUBIN [N] [GPU]` (the spike's checks and timings) |
| `cuda/nvrm/cubench.c` | the same measurements on NVIDIA's libcuda (dlopen'ed), on the same cubin |
| `cuda/nvrm/ioctlspy.c` | LD_PRELOAD logger of every `/dev/nvidia*` ioctl, with RM alloc / control decoded: the reference trace of libcuda |
| `cuda/nvrm/t/vadd.cu`, `vadd.ptx` | the spike's kernels (`vadd`, `empty`), PTX from mcc |

Build (Linux, no NVIDIA headers or libraries; the sass sources are those of `sass/Makefile`):

    cc -O2 -o nvrmtool cuda/nvrm/nvrmtool.c cuda/nvrm/nvrm.c sass/{sass,sasstab,sasstab89,cubin,pass,roles,flow,sched,schedtab,schedtab89,pxpass,px_parse,px_isel,px_ra,px_asm,px_cc,px_elf,px_sm8x,px_super}.c
    cc -O2 -o cubench cuda/nvrm/cubench.c -ldl
    cc -O2 -shared -fPIC -o ioctlspy.so cuda/nvrm/ioctlspy.c -ldl
    ./nvrmtool cubin cuda/nvrm/t/vadd.ptx vadd.cubin && ./nvrmtool run vadd.cubin 1000 0

## 0. nvrm2: mcuda's back end (status, 2026-12-09)

`MCUDA_DRIVER=nvrm` makes mcudahw run on `cuda/nvrm` instead of libcuda (`cuda/hw/nv.c`: every driver function
of `HW_DRIVER`, done on nvrm). libcuda is not even opened (checked with `MCUDA_LIBCUDA=/nonexistent`).
`MCUDA_DRIVER=libcuda` or nothing: as before. `MCUDA_SASS` is `own` by default under nvrm (there is no driver
compiler).

| milestone | state |
|---|---|
| 1. graph replay | done: capture into persistent chained QMDs plus a command buffer of the graph's own; a replay is one GPFIFO entry and one doorbell. Host 0.34-0.36 µs a replay (cuGraphLaunch 1.9-3 µs); GPU 0.488 µs a kernel (libcuda's graph 0.406) |
| 2. mcuda on nvrm | done for sm_120: tests/x64cuda.sh GPU=1 61 of 63 (RTX 5060 Ti), nwc suite (main ff6762b, RTX PRO 4500 pod, -j 2): 77 of 95 pass. 13 of the 18 failures are own-SASS gaps (atom.shared.add.u64, atom.add.u64, ldmatrix x2), 3 are freeze_* (CPU mode, same with libcuda: environment), jit_gpu has 4 wrong results (unary, conv3d_s, unfold, pool; not yet split between nvrm and own SASS), and 2 hang when run beside another test (act_quant_tp, conv_variants_fp8: a submission never completes, 'not done in 10 minutes'; the same tests alone do not hang) |
| 3. one client per process | done: one RM client, one UVM VA space, one VA allocator for all GPUs; tests/cuda multidev passes on 2x 5060 Ti |
| 4. QMD V03 (Ampere, Ada) | written (fields from tinygrad's V03_00 table, sm_8x bank 0 as our SASS reads it), not yet run on such a GPU |
| 5. MIG | done: attaches to the B300 1g.34gb slice of a cloud B300 pod (GPU and compute instance from the capability nodes, C637/C638, UVM by the instance UUID): open 38 ms, 18 SMs, a semaphore round trip 4.9 µs. Kernels there need sm_100 SASS, which we do not make |
| 6. P2 memory clock | not measured: nvrmtool `info` (CE bandwidth + pstate) and `NVRM_CUDALIMIT` (NV0080 PERF_CUDA_LIMIT_SET_CONTROL) are in, the pod run was not done |

How mcuda runs on it (`nv.c`):
- **Lane 0, in order; lanes for non-blocking streams.** The NULL stream and blocking streams are the device's compute
  channel (lane 0): a stream's work waits for all of lane 0's before it. A non-blocking stream's kernels go to a lane of
  its own (`nvrm_set_lane`; 8, round robin): a compute channel in the same TSG with a subcontext of its own (channels of
  one subcontext ran one at a time), whose QMDs release its semaphore when done (a host release with WAIT_FOR_IDLE
  waits for every lane's kernels). Two 20 ms kernels on two streams: 19.0 ms (libcuda 18.3; 46 ms on one channel).
  A compute channel's acquire does not switch its TSG out. Another device's event is waited for by the host.
- **Copies and memsets are kernels of our own** (16-byte and byte loops, PTX compiled by our SASS at device open)
  on the compute channel, not the copy engine: they are ordered with the launches for free, and a captured graph
  holds them (nwc's graphs end in DtoH / DtoD copies). Memory the GPU does not see (malloc's) goes through a
  2x16 MiB pinned staging buffer.
- **Launch**: parameters laid out from `EIATTR_KPARAM_INFO`, dynamic shared memory, eager submission (a launch
  goes at once when the GPU is idle, else with the next ones, at most 64 in one chained submission).
- **Modules**: every allocated section in one VRAM image, relocated (bank 0's bytes too: `&__constant__` is a
  relocated word there), bank 3's base at `c[0x0][0x120]` (sm_8x: 0x50), globals by symbol.
- **Local memory grows** when a kernel needs more: per thread the frame plus 0x240 (the stack starts at
  0xfffdc0, 0x240 below the window's top; a 0x400 reserve broke kernels with 500-byte frames).
- **Events** are semaphore releases with the GPU's timestamp (16 bytes), for `cudaEventElapsedTime`.
- **Errors**: the channels' error notifier is mapped; a fault (an MMU fault is error 0x1f) ends waits at once
  and becomes `cudaErrorLaunchFailure`.
- `MCUDA_NVRM_SYNC=1`: each launch waited for, and the one that fails named.
- `CUDA_VISIBLE_DEVICES` (numbers) is honoured.

Not done yet: a hang under concurrency (above); a captured copy to or from pageable host memory (cudaErrorStreamCaptureUnsupported; libcuda takes it); Hopper; device `printf` is done (records in pinned host memory, printed at synchronisation); a forked child opens its own client.
Was: device `printf` (our SASS calls the driver's `vprintf`, which nvrm does not have: tests/cuda e2e);
a `trap` does not stop the channel (tests/cuda trap: libcuda has a trap handler, `SET_TRAP_HANDLER`); peer access
(copies between GPUs go through the host); Hopper (QMD V04); concurrent streams (lanes, 2026-12-18).

## 1. What works

On a dev desktop's RTX 5060 Ti (GB206, sm_120; driver 595.99.02, the open kernel module; native Linux, as the user,
existing device nodes only):

- **Open**: root client, `NV_ESC_CARD_INFO`, the GPU's fd registered, device `0x80`, subdevice `0x2080`,
  virtual memory `0x70`, class list, usermode `0xc661` (doorbell page mapped), GR info (sm_version 0xa04, 48
  warps/SM), a VA space `0x90f1` owned by UVM (`UVM_INITIALIZE`, `UVM_REGISTER_GPU`,
  `UVM_REGISTER_GPU_VASPACE`), TSG `0xa06c` + context share `0x9067`, two GPFIFO channels `0xca6f` (compute
  `0xcec0` on subchannel 1, copy `0xcab5` on subchannel 4) with their rings and USERD in write-combined VRAM,
  `UVM_REGISTER_CHANNEL`, work-submit tokens, `GPFIFO_SCHEDULE`. 129 ioctls in all, about 20-80 ms.
- **Memory**: VRAM (`NV1_MEMORY_USER`), VRAM the CPU maps (BAR1, write-combined), pinned host memory
  (`NV01_MEMORY_SYSTEM_OS_DESCRIPTOR` over an anonymous mapping). Each buffer has one address for the CPU and the
  GPU (UVM external range + RM DMA map + UVM external map, at the address the CPU maps it at).
- **Kernels**: a cubin made by **our own SASS** (`px_cubin`, no ptxas), loaded into VRAM: sections laid out,
  `R_CUDA_64` / `32_LO` / `32_HI` relocations, registers and stack from `.nv.info`. The QMD (V05_00, 384 bytes)
  and constant bank 0 are built in CPU memory and copied into a VRAM ring. Bank 0 holds `%ntid` at 0x360,
  `%nctaid` at 0x370, the shared and local windows at 0x2f0, and the parameters from 0x380.
- **Launch and completion**: `SEND_PCAS_A` + `SEND_SIGNALING_PCAS2_B` (PREFETCH_SCHEDULE). The launches of one
  submission are chained in order (each QMD names the next as its dependent). A host semaphore release (`SEM_EXECUTE`
  with WFI) goes after the work, and the CPU polls it. The copy engine handles copies (pitch, non-pipelined) and
  releases its own semaphore.
- **Checked**: vadd over 1M floats is exact with buffers in CPU-mapped VRAM, in pinned host memory, and in VRAM
  filled and read back by the copy engine.
- **In a cloud container** (a cloud B300 pod: B300 MIG slice, driver **595.112.13**, only `/dev/nvidia5`, uvm and ctl
  nodes): the same static binary gets through the client, device, subdevice, virtual memory, class list and usermode
  steps. It then stops at `NV2080_CTRL_CMD_GR_GET_INFO` with 0x57 (OBJECT_NOT_FOUND). A MIG slice needs its GPU
  instance and compute instance subscribed first (`AMPERE_SMC_PARTITION_REF` 0xc637, `AMPERE_SMC_EXEC_PARTITION_REF`
  0xc638, and `hSmcPartRef` in `UVM_REGISTER_GPU`). So RM calls work unprivileged inside a container; MIG is the
  missing piece. (The card list shows the host's cards, so nvrm uses only those whose node exists.)

Lessons (the AMD spike had its own: VM-idle ordering, executable EOP buffer):
- **USERD's GPGet reads 0** on GB20x even after 1022 entries completed. The ring's free space comes from the
  semaphore value recorded for each entry. tinygrad never reads GPGet either.
- **QMDs in host memory cost a PCIe round trip per chained launch** (1.9 µs against 0.6 µs a kernel). In VRAM, they
  must be built in CPU memory and copied: a read-modify-write of write-combined BAR memory made a launch take
  360 µs.
- **RM parameter sizes are exact.** `NVA06C_CTRL_GPFIFO_SCHEDULE_PARAMS` is 3 bytes on 595 (2 before 580): 2 gave
  0x1f. libcuda passes `paramsSize = 0` on every alloc (NVOS64, 48 bytes) and lets the RM take its own size.
- libcuda uses GPFIFO class `0xc96f` (BLACKWELL_CHANNEL_GPFIFO_A); nvrm takes the highest in the class list
  (`0xca6f`). Both work.

## 2. Numbers

### Stock libcuda against nvrm on the same cubin

Measured on an idle RTX 5060 Ti with `cubench` and `nvrmtool run`, N = 1000 launches of `empty` (1 block of 32).
a dev desktop is shared: its load average was 11-55 and the other GPU was busy, so host numbers vary by about 30%
between runs. Each cell gives the range over runs.

| | libcuda 595.99.02 | nvrm (ours) |
|---|---|---|
| start-up to a usable context | cuInit 24-2765 ms + primary context 260-900 ms (dlopen 0.6-1.3 ms) | nvrm_open 20-80 ms (one outlier 1.4 s under load) |
| load a 4.9 KB cubin, 2 kernels | cuModuleLoadData 0.04-2.3 ms | 0.2-1 ms (two loads) |
| host cost of one launch (queued) | cuLaunchKernel 1.45-2.3 µs | launch + its own submit (GPFIFO entry + doorbell) 0.64-1.4 µs |
| GPU rate of back-to-back launches | 1.45-2.3 µs each (host-bound) | 1.35-1.4 µs each (one submit each) |
| launch + wait, round trip | 5.1-6.6 µs | 4.0-5.0 µs |
| sync on an idle stream | 0.08-0.19 µs | 0.02 µs (one load of the semaphore) |
| 1000 launches as one batch: host | graph capture + instantiate 5.6-16 ms once, then cuGraphLaunch 2.1-3 µs | building 1000 chained QMDs 0.44-1.0 µs each (unoptimised: every field set bit by bit), one submit |
| 1000 launches as one batch: GPU | 0.41 µs a kernel | 0.59-1.4 µs a kernel chained (dependent QMDs); 0.67-1.7 unordered; 2.8-5.6 with WAIT_FOR_IDLE between |
| ioctls for the whole vadd program | 508 (112 allocs, 221 controls, 99 UVM, 29 CPU maps) | 129 (26 allocs, 9 controls, 48 UVM, 8 CPU maps, 21 DMA maps) |

`NVRM_CHAIN` (1 chained / 0 WFI / 2 unordered), `NVRM_INV` (cache invalidates in each QMD), `NVRM_MEMBAR`
(CWD_MEMBAR_TYPE) and `NVRM_QMDHOST` are the knobs these numbers came from. Neither the invalidates nor the membar
type moved the chained rate beyond the noise. libcuda's graphs still run back-to-back kernels about 1.5x faster on
the GPU than our chained QMDs. Its pushbuffer cannot be seen with ioctlspy, because it lives in mapped memory.
Reading libcuda's QMDs from a mapped pushbuffer (a debugger-style dump) is the next step there.

### What nwc spends on submission

Measured on a dev desktop's GPU 0 under NWC_HOSTTIME=1, at steady state. The run used mcc 253a20d, because
a dev desktop's default mcc is too old for nwc's jit.c.

| | hecate96 train | ssl_heads infer | dinovol infer |
|---|---|---|---|
| kernels a step | 1800 | 30 | 395 |
| GPU busy a step (NWC_PROFILE) | 205-212 ms | 64-67 ms | 337 ms |
| step, graphs on (nwc's default) | 221-227 ms | 182 ms | 439 ms |
| graph launch (host) | 0.33-0.67 ms (0.2-0.4 µs a node) | 56 µs | 30 µs |
| where the rest of the host time goes | key + lookup 2.1, build 1.4, bind 0.8 ms | **output download 134 ms** | **tracing (graph build) 83 ms**, download 11.5 ms |
| step, graphs off (NWC_GRAPH=0) | 417-500 ms: cuLaunchKernel stalls at ~250 µs each | 179 ms (5.7 µs a launch) | 422 ms (2.9 µs a launch) |

nwc already replays each step as a CUDA graph (`src/jit.c`, `graphs_on()`), so its submission cost is small:

- **(a) CUDA graphs on libcuda** are what nwc does now. Of hecate96's 221 ms, 0.3-0.7 ms is the graph launch.
  The 9-20 ms gap to GPU time is mostly nwc's own host work (key, lookup, build, bind) and the GPU's gaps between
  kernels (0.41 µs a kernel at best: about 0.7 ms of 1800 kernels).
- **(b) Direct pushbuffer submission** would make a replay a prebuilt command buffer plus patched QMDs, with one
  GPFIFO entry and one doorbell and no ioctl (tinygrad's HCQ graph does this; see checklist section 14 below). It saves the graph
  launch (≤ 0.7 ms a step, under 0.3% of hecate96) and, once our chained rate matches libcuda's 0.41 µs, nothing
  on the GPU side. The host-bound outliers are not submission-bound: ssl_heads loses its time downloading outputs
  and dinovol loses it tracing. Those are nwc fixes, worth 60-75% of those steps.
- The real wins in speed:
  - **Start-up**: about 20-80 ms against 0.3-3 s for cuInit and the context. This counts for nwc's many short
    test processes and for the per-step processes on pods.
  - **Sync latency**: a 4-5 µs round trip against 5-6.5, and 0.02 µs against 0.2 for a poll. This counts for nwc's
    host-device ping-pong, such as small downloads and the prec.c trials.
  - **No stall without graphs**: launching hecate96 kernel by kernel costs ~1 µs each on our path, against the
    ~250 µs stalls libcuda showed. That makes NWC_GRAPH=0, the first captures, and changing buffers cheap.
  - **Memory clock**: libcuda issues `NV0080_CTRL_CMD_PERF_CUDA_LIMIT_SET_CONTROL` (0x801909, payload 1) once at
    context creation. This is the CUDA P2 memory-clock limit, said to cost about 3% of VRAM bandwidth on an RTX 4060
    (nvdriver's notes; not measured here). nvrm does not issue it. It could not be measured on a dev desktop, because
    the clock is per GPU and other agents' libcuda contexts were holding both GPUs in P1. It needs a GPU with no
    other CUDA process.

## 3. Driver versions

- a dev desktop: **595.99.02** (open kernel module). a cloud B300 pod: **595.112.13**. Other pods: not reachable today.
- Every RM parameter struct is copied by its exact size for the driver at hand. Some grew between branches
  (checklist sections 12-13 below, from tinygrad's autogen of 570/580/610/615 and the 595 headers): NVOS46, VASPACE alloc,
  channel group (20 → 28 at 615), channel alloc (368 → 376 at 610, fields after offset 32 move), GPFIFO_SCHEDULE
  (2 → 3 at 580), UVM_FREE, UVM_UNREGISTER_CHANNEL. The escape and ioctl numbers did not change.
- The plan: one table of struct layouts per driver branch, chosen from `NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION_V2`
  (or `/proc/driver/nvidia/version`). Each table holds the sizes, plus the offsets of the fields we write and read.
  The tables are generated from each tag's open-gpu-kernel-modules headers by a script, like tinygrad's autogen but
  per release (tinygrad's buckets are too coarse: 595 takes its 580 layouts). Allocs pass `paramsSize = 0` as libcuda
  does, with zero-padded oversize parameter blocks. An unknown driver is refused, naming the version: no guessing.
  Each version gets its own `ioctlspy` trace of libcuda running the vadd program, as the reference.

## Without the kernel driver

Since NVIDIA's Turing the resource manager (what the RM API talks to) runs on a processor of the card's own, the GSP, as
firmware that NVIDIA publishes. The kernel driver starts it and passes messages on. `gsp.c` does both from a
program, with the card given to it by VFIO: on Linux (`vfio-pci`), and on micros, which has no NVIDIA driver.
GB20x only (GeForce RTX 50), the only cards we have to try.

| step | state |
|---|---|
| 1. start the firmware, exchange messages, stop it | written and tested against a card that is made up (`tests/fakecard.c`); **not yet run on a real one** |
| 2. memory: page tables, VRAM and GPU addresses | the same: written and tested against the made-up card |
| 3. channels: compute and copy, the vector-add smoke test | the same (the made-up card knows two programs itself, and runs others through a function that a test gives it) |
| 4. on a real card | to do |
| 5. the same API as `nvrm.h`, so that mcuda runs on it | the same: `nvrm.h`, and CUDA programs with mcuda, on the made-up card |
| 6. real work: nwc, mega | to do |
| 7. more than one process a card | the same: a server (`nvgsp serve`), and processes that have the made-up card through it |

What happens at a start: the card's own boot is waited for (a reset, if somebody's firmware is still in it); the firmware
(64 MB) with its page lists, two message queues and the first messages are laid out in memory; the FSP, the card's
security processor, is told where, and checks and starts NVIDIA's signed first program (the FMC), which sets the card's
protected memory up and starts the resource manager; that sends some registers to be written and says that it is done.
From then on objects and controls are messages, with the same classes and structures as through the kernel driver.

**Memory** (`gsp_mem.c`). Nobody else keeps account of the card's memory or of its addresses, so this does. What is free
at first is what the firmware does not say it keeps. The page tables are those of a GB20x: 57 bits in six levels, with
pages of 512 MB, 2 MB, 64 KB and 4 KB, of which the largest that fits is taken. They are in the card's memory, near its start,
where the CPU reaches them through BAR1 even if that is only 256 MB. A buffer is in the card's memory (in pieces, when it is
fragmented), in the part of it that the CPU sees, or in the computer's. The card remembers translations, so after every
change it is told to forget them, and that is waited for before memory or a table is used for something else. The firmware
is told of the tables in two ways: an address space that it manages itself gets ours above its own 512 MB at 4 GB
(`gsp_mem_share`), and one that is ours alone gets all (`gsp_mem_attach`).

**Channels** (`gsp_chan.c`). `gsp_open` makes the card ready for work: two queues, one for kernels (`gsp_launch`) and one for
copies (`gsp_copy`), whose work is done in the order in which it was given, whichever queue it went to; `gsp_wait` waits. The
firmware makes the channels but no memory for them, so each ring, USERD, instance block and the buffers for the graphics
engine's state are ours. First comes the "golden image", the state that every context starts from: a channel of the firmware's
own address space gets a compute object, the firmware makes the image, and the channel goes again. Seven of the nine
buffers it was told of are shared by all later contexts and stay; the main one and the patch one are each context's own.
Then an address space of ours, a group with one context, and in it the two channels. Work is an entry in a ring, a new end of
the ring in USERD, and the doorbell; each piece ends with a number written to the computer's memory, which is what is
waited for. We give the firmware no place for notes about errors, so it tells us of each by message: a channel that
was stopped (nothing mapped at an address, a bad instruction) is said by the next wait, with the address, and is the end of
the queues, not of the firmware. A launch here is the smallest that does something: 448 bytes of stack a thread, no constants of the program's own. The
full one is `nvrm.c`'s.

**`nvrm.h` on it** (`own.c`). `nvrm.c` stays what it is: modules, launches, lanes, graphs, all that is commands in a ring. Only
where it asks the kernel's driver for something, it asks `own.c` if we started the card: what card it is, memory, channels, the doorbell, errors.
It starts the card itself if there is no `/dev/nvidiactl` and VFIO has a card of NVIDIA's; `NVRM_GSP=1` and `NVRM_GSP=0` say so or forbid it.
The firmware is in the directory `NVRM_FW`, or `/lib/firmware/nvidia`; a program needs nothing else, and does not see a difference but these:
- One process has the card, and starts it, unless the card has a server (below). Its firmware ends with the process: at `nvrm_close`, or at `exit`. If the process is killed, VFIO takes the card from it
  (it reaches no memory any more, and is reset), and the next one resets it if it has to.
- An address is the same for the CPU and the card, as with the kernel's driver. The computer's memory is lent to the card where it is; it has to be locked
  (`ulimit -l`). It does not go to the child of a fork. Memory of the program's own (`nvrm_host_register`) does, so there a program that forks and then writes
  to it may, without an I/O MMU, write to another page than the card reads.
- The card's memory that the CPU sees (`NVRM_VRAM_MAPPED`) is as much as BAR1 is large, less what the page tables and rings take; what does not fit is in the computer's.
  BAR1 is mapped with writes combined where the system lets us (`resource1_wc`), else one write at a time.
- The lanes of nvrm are channels of one group, each with a context of its own; copies beside them have copy engines that take no turns with the kernels.
- When memory is short nobody is waited for: there is nobody else. (With a server there is, and it is as with the kernel's driver.)
- After an error the card's channels are gone, as with the kernel's driver; `nvrm_close` and a new `nvrm_open` start it again.

**More than one process** (`share.h`, `serve.c`). `nvgsp serve [CARD [DIR]]` starts the card and keeps it until it is stopped; it says where its socket
is: `/run/nvrm/` and the card's address, or in the directory `NVRM_SERVE`. A program that finds that socket (`own_open`) has the card through it; without it, or with `NVRM_SERVE=0`,
it starts the card itself as before, which works while nobody else has it. Nothing else in `nvrm.c` differs.
- Each program has an address space, a group of channels and errors of its own, under a client number of its own; the server keeps account of the card's memory for all, and
  makes the golden image once. So the same address is something else in each, and what stops one's channels is told to that one only.
- The server is asked for memory, channels and the like. For work it is not needed: a program has the card's memory (BAR1), the doorbell's page and a page where the server writes errors
  mapped itself. The firmware tells of errors without an interrupt, so the server looks every 2 ms while anybody is there.
- The computer's memory that a program asks for is a file without a name (`memfd_create`) that both have mapped, and the server lends it to the card. So when the program is killed it is still there until
  its channels have ended. Memory of the program's own (`nvrm_host_register`) it makes known to the I/O MMU itself, at an address that the server chooses, or, without an I/O MMU, says where it is;
  there, and only there, a program that is killed may lose a page to somebody else a moment before the card has stopped writing to it.
- A program that ends, in whatever way, is noticed (its socket, or its process): its channels end, then its memory goes. If the firmware does not do that, the card is stopped, all others are
  told, and the next that comes has it started again.
- Programs that share a card trust each other: each could write to all of the card's memory, and gets memory as another left it. The socket is for the server's user, and root, only.

**Versions.** 570.144 (linux-firmware) and 570.190 (what tinygrad uses). They differ in one structure and one size (the
table in `gsp.c`); another version is refused.

**Trying it, with the kit.** `make kit MICROC=DIR MICROS=DIR` packs static programs, micros and 80 of mcuda's test programs into `cardkit.tar.xz` (15 MB).
On the machine with the card, as root, in the unpacked directory (all below it is about 500 MB, and the firmware is fetched into it):

    sh cardtest.sh                        which cards there are, and what is in the way; changes nothing
    sh cardtest.sh 0000:01:00.0 --take    takes the card from its driver, tries it, gives it back

- It does nothing if there is no I/O MMU, if something else is in the card's IOMMU group, or if a program uses the card (it says which); and a card that a screen hangs on only with `--force`.
- The tries, first on Linux, then on micros in a virtual machine that has the card (KVM, OVMF and python3 have to be there): the registers read, the firmware started twice, `nvrmtool`'s launches and copies, a
  program killed while it works, a server with three programs of which one is killed, the CUDA programs (compared with what they have to say).
- All of it is in one log: each step of the start with its time, and, when the firmware does not answer, why, the registers and the queues. What the firmware itself logs is NVIDIA's to read: it is kept in `firmware-logs/`.
  `NVRM_VERBOSE=1` makes any program say the same, `NVRM_GSP_LOG=DIR` is where the firmware's logs go, `nvgsp look` only reads registers.

**By hand.** The card and its sound function have to be `vfio-pci`'s, and no process may use them. Then, as root:

    sh scripts/firmware.sh fw && build/nvgsp 0000:01:00.0 fw

It should name the card, its memory and its engines, map memory of three kinds, copy 8 MB, add a million numbers
with a kernel (`t/vadd.cu`, its code in `gsp_vadd.h`), and say "stopped in order". Without an I/O MMU the bootloader and
the like have to be in one piece of memory: `sysctl vm.nr_hugepages=8` on Linux.

**How it is checked.**
- `make test`: `tests/t_gsp.c` against the made-up card, which follows every address that it is given and complains of
  what a card would trip over; slow answers, scattered memory, messages of all sizes, 25 ways for the card to fail and
  12 for the firmware's files. For the memory (`tests/t_gsp_mem.c`) it walks the page tables as a card would, and remembers
  each entry that it saw until it is told to forget: thousands of buffers are looked at before, while and after they
  are there. What the card was told is compared line by line with what tinygrad's own code told the
  same made-up card (`tests/gsp_tinygrad.txt`). The differences are listed, with reasons, in `t_gsp.c`: we
  do as NVIDIA's driver does there, and the card is kept from memory at the end. The page tables for the same mappings are
  the same, entry by entry; tinygrad has no 64 KB pages, those are checked against NVIDIA's headers and the made-up card only.
- For the channels (`tests/t_gsp_chan.c`, `tests/fakechan.h`) the made-up card checks what it is asked for: the order, the sizes,
  that each buffer is where it is said to be and is mapped. Then it does the work as a card does, all through the page
  tables: ring, commands, copies, semaphores and launches, of which it knows the one kernel, by its code. Thousands of
  dependent steps go through both queues, more than any of the rings holds; six errors stop them; and
  the memory may end anywhere on the way. What the firmware was told until the golden image is there is compared with tinygrad's own code (`tests/gsp_golden.txt`).
- `tests/gsp_check.sh`: every structure's size and fields, and the page tables' entries, against NVIDIA's headers (open-gpu-kernel-modules at both
  versions), the comparisons with tinygrad again, with NVIDIA's firmware too, and `gsp_vadd.h` against
  what `nvrmtool` makes. It needs those sources.
- `tests/t_own.c`: `nvrm.h`'s functions on the made-up card (`tests/fakevfio.c` puts it in the place of `gsp_vfio.c`; linked before mcuda's library, it runs CUDA programs, too: any, with
  microcuda's `tests/gsp/card.c`, which gives it mcuda's CPU engine for their kernels' PTX: their results are then the engine's, not our machine code's): memory of all kinds, 9000 launches, 8 lanes and 2 copy engines that wait for each other,
  a graph, errors on each channel, programs that somebody else runs on the card's memory (`fake_runner`, `fake_mirror`), two cards, programs that end, that fork, that use it from several threads.
- `tests/t_share.c`: a server and up to eight other processes on the made-up card, with and without an I/O MMU: six at once with memory of all kinds at the same addresses, errors on each kind of
  channel beside programs that go on, programs that are killed while they work (and leave neither memory nor objects behind), one that waits for memory, one that forks, the end of the firmware and of the server. With an argument the card is smaller
  (`t_share 1024`, in MB, the least), which is how it has run inside micros, where a file in memory that is mapped shared takes all of its size.
- `tests/t_vfio.c`: `gsp_vfio.c` with QEMU's teaching device, which does DMA, and
  with devices that have memory behind a BAR; memory lent and taken back, parts of the BAR seen elsewhere: under Linux with and without an I/O MMU, and
  under micros.

- The kit: with `FAKE=fake` it has the made-up card (`sh cardtest.sh fake`), and has run so on Linux and in micros. Taking a card and giving it back was tried in a virtual machine, with a virtio
  display and a sound device in one slot as the card: in use, on the console, stopped half-way, in a group with others, without an I/O MMU.

What only a real card can show: that the FSP accepts it, that the firmware makes a golden image from what we tell it, that its engines find their way through the page tables and run the kernel, that a VFIO reset is enough after a program that died, and the
times.

## 4. Plan: making it mcuda's back end (sm_80/86/89/120)

mcuda's hardware back end calls libcuda through one table (`cuda/hw/hw.h` `HW_DRIVER`: 77 functions, plus 3 by
name). The RM back end implements the subset nwc uses behind the same table. `MCUDA_DRIVER=rm|nvidia` chooses, and
the default becomes `rm` where it is complete. The work, in order, with sizes in C lines of nvrm.c's kind:

1. **Device and context** (~300): one client, UVM fd and VA allocator per process, shared by its devices
   (the spike has one per device: two GPUs collide). Device attributes come from GR / FB / GPU info controls; SM
   count and clocks are unknowns to trace. Error notifier and SM error reads (the GT200_DEBUGGER class).
2. **Memory** (~300): a real VA allocator with free; host-pinned allocations and registration of existing host memory;
   memset by the copy engine (`SET_REMAP` const) or a kernel.
3. **Copies** (~250): H2D, D2H and D2D through the copy channel, async with per-stream ordering. Pageable host memory
   goes through a pinned bounce buffer. Peer copies come under P2P.
4. **Modules** (~400): one image per module (the spike loads per kernel); `.nv.global` (NOBITS) space;
   cuModuleGetGlobal; func attributes (max dynamic shared, registers); occupancy computed. PTX goes to **our SASS
   only** (sm_80/86/89/120), with no driver JIT. sm_90/100 have no SASS of ours, so they stay on libcuda.
5. **Launch** (~400): QMD V03 (sm_80/86/89, with the bank-0 layout at 0x160) and V05 (sm_120) from per-kernel
   templates: patch grid, block, bank-0 address and the chain pointer, not 60 fields. Dynamic shared memory and
   carveout; stack size from the kernel, with local memory resized on demand.
6. **Streams and events** (~400): a channel per stream in the TSG, or one channel with semaphore acquires
   (concurrency of channels in a TSG is to be measured). Events are semaphore releases with timestamps.
   cuStreamWaitEvent becomes `SEM_EXECUTE ACQ_CIRC_GEQ`. Blocking waits use the non-stall interrupt with an OS
   event, instead of spinning.
7. **Graphs** (~300): capture into a recorded pushbuffer plus QMDs. A replay patches what changed, then writes one
   GPFIFO entry and the doorbell (tinygrad's HCQ design, checklist section 14). Close the 0.41 against 0.6-1.4 µs chained rate first:
   dump libcuda's graph QMDs to see what it sets.
8. **P2P and multi-GPU** (~200): `UVM_ENABLE_PEER_ACCESS`, peer mappings of each other's VRAM, copy-engine peer
   copies. a dev desktop's 2x 5060 Ti are PCIe PHB, so measure P2P against bounce.
9. **MIG** (~150): subscribe to the GPU instance and compute instance (0xc637 / 0xc638) and pass `hSmcPartRef` to
   UVM. B300 is sm_103, so its slice needs libcuda for code anyway. MIG matters for code on sm_12x PRO 6000 MIG pods.
10. **Version tables** (~300 + generator): section 3.

That is about 3,000 lines in all, with the ioctlspy traces as the test oracle. Testing: run mcuda's own GPU test suite
(`tests/x64cuda.sh`) and nwc's tests with MCUDA_DRIVER=rm against MCUDA_DRIVER=nvidia on a dev desktop and one pod
per driver version.

**What we lose** on the RM back end: compute-sanitizer, Nsight Systems / Compute, cuda-gdb and CUPTI (they hook
libcuda); the driver's PTX JIT (we have our SASS for sm_80/86/89/120); and NVIDIA's handling of things we have not
written yet (MPS, confidential compute, Hopper TMA descriptors, green contexts). Keep NVIDIA's libcuda as a
selectable back end (`MCUDA_DRIVER=nvidia`) for those tools, for sm_90/100/103, and as the reference.

The checklist below maps every entry point to what it needs (its section 0 lists the 77 functions).

---

## nvrm: what replacing libcuda still needs (checklist)

Status: **spike** = `cuda/nvrm/nvrm.c` already does it; **known** = fully specified in the sources (cited);
**unknown** = what is missing and how to get it. *(inf)* marks something inferred rather than read.

Sources (all read-only):
- MC = `MICROC` (spike `d85f67f`: `cuda/nvrm/nvrm.c`, `cuda/hw/{hw.h,drv.c,rt.c,mod.c}`)
- TG = tinygrad `04e2fe5` (2026-12-09): `tinygrad/runtime/ops_nv.py`, `tinygrad/codegen/hcq2.py` (the HCQ layer now
  lives here; no `graph/hcq.py` any more), `tinygrad/engine/realize.py`, `tinygrad/device.py`,
  `tinygrad/runtime/support/elf.py`, `tinygrad/runtime/autogen/{__init__,nv_570,nv_580,nv_610,nv_615}.py`,
  `extra/nv_gpu_driver/{clc6c0qmd.h,clcec0qmd.h}`
- OGKM = open-gpu-kernel-modules tag `595.99.02` (`src/common/sdk/nvidia/inc/...` is shortened to `sdk/`)
- OGD = open-gpu-doc `9fdf5c4` (`classes/compute`, `classes/dma-copy`, `classes/host`)
- NWC = `NWC/src`

Other ways to settle an unknown: `cuda/nvrm/ioctlspy.c` (LD_PRELOAD logger of libcuda's RM/UVM ioctls) on the
driver in question. The numbers in "unknown" rows are what such a trace would give.

### 0. What has to be replaced

mcuda's hardware back end calls 77 libcuda entry points (`MC cuda/hw/hw.h:29-106`, the `HW_DRIVER` X-macro),
resolved by `dlsym` in `open_driver` (`MC cuda/hw/drv.c:77-142`; a missing `_v2` falls back to the plain name).
`hw_entry()` adds three more, looked up by name: any `cudaGetDriverEntryPointByVersion` name (`rt.c:295`),
`cuProfilerStart/Stop` (`rt.c:953`), `cuCtxCreate_v2` (a context per compile thread, `mod.c:3426`). Without libcuda,
`dlcheck` and the glibc-mode build constraint for the driver (README.md:1063-1118) go away, and so does the
driver's PTX JIT that `mod.c` relies on (cuLink*, cuModuleLoadDataEx of PTX, README.md:711-735).

**What nwc uses** (grep of `NWC *.c`; the counts are call sites): cudaMemcpyAsync 15 (H2D, D2H, D2D),
cudaFree 15, cudaEventRecord 14, cudaMalloc 12, cudaGetDeviceProperties 12 (fields used: `name`,
`multiProcessorCount`, `clockRate`, `memoryClockRate`), cudaGetDeviceCount 9, cudaStreamSynchronize 8,
cudaMemGetInfo 8, cudaDeviceSynchronize 8, cudaSetDevice 7, cudaMemcpy 6, cudaFreeHost 6, cudaEventCreate(WithFlags) 9
(DisableTiming), cudaStreamWaitEvent 5, cudaMallocHost 5, cudaEventSynchronize 5, cudaDeviceGetAttribute 5
(attribute 37 = bus width, CC major/minor), cudaEventElapsedTime 4, cudaMemset(Async) 5, cudaStreamCreate(WithFlags)
4 (NonBlocking), graphs: capture, instantiate, launch, destroy (`jit.c:1594-1616`, replayed only when every buffer
address is the same), cudaMemcpyPeer(Async) 2, cudaDeviceEnablePeerAccess/CanAccessPeer (`dp.c:219,310,371`),
cudaHostAlloc(Portable) 1. Kernels come from mcc's `<<<grid, block, shm, stream>>>` (`freeze.c:225`), so mcuda
also needs `cuLaunchKernel` with dynamic shared memory, `cuFuncSetAttribute(MAX_DYNAMIC_SHARED)` (set by the launch
itself, `mod.c:3842-3844`), `cuFuncGetAttribute`, `cuModuleGetGlobal`, `cuOccupancy*` (`rt.c:354-380`).
nwc does **not** use: managed memory, cooperative launch, clusters, stream priorities, 2-D copies, host register,
MIG-specific API. The `cuda/hw` calls nwc does not need could fail with `cudaErrorNotSupported` at first.

### 1. Init and device query

| mcuda / libcuda entry | RM calls, classes, fields | Status |
|---|---|---|
| cuInit | open `/dev/nvidiactl` and 2x `/dev/nvidia-uvm`; `NV_ESC_RM_ALLOC NV01_ROOT_CLIENT`; `UVM_INITIALIZE`; `UVM_MM_INITIALIZE` on the 2nd uvm fd (fails for libcuda too: TG ops_nv.py:380-381) | spike (nvrm.c:545-571) |
| cuInit: one per process | one root client, one UVM fd (one UVM VA space) and one VA allocator for **all** GPUs (TG: class-level `NVKIface.root/fd_uvm`, `low_uvm_vaddr_allocator` ops_nv.py:356-370). The spike opens all of these per device and starts both bump allocators at the same addresses for each device (nvrm.c:543-547): a 2nd device in the process collides on `MAP_FIXED_NOREPLACE` and cannot see the 1st one's memory | known; spike wrong for >1 GPU |
| cuDriverGetVersion | `NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION_V2` (0x13e, 1032 B in every branch). mcuda uses the version only as a compile-cache key (`mod.c:1756,1983`); with our own compiler the key is ours. Return a fixed CUDA version (e.g. 13000) | spike reads it (nvrm.c:557-561) |
| cuDeviceGetCount / cuDeviceGet | `NV_ESC_CARD_INFO` (64 x `nv_ioctl_card_info_t`, 72 B), `valid` entries; then `CUDA_VISIBLE_DEVICES` (indices, `GPU-<uuid>`, `MIG-<uuid>`) filtered by us. Order: card info is minor/PCI order; libcuda defaults to FASTEST_FIRST unless `CUDA_DEVICE_ORDER=PCI_BUS_ID` *(inf)* | spike (count, no filtering) |
| (open of a device) | `/dev/nvidiaN` + `NV_ESC_REGISTER_FD`; `NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2` -> deviceInstance; `NV01_DEVICE_0` (`NV0080_ALLOC_PARAMETERS` 56 B, vaMode OPTIONAL_MULTIPLE_VASPACES); `NV20_SUBDEVICE_0`; `NV01_MEMORY_VIRTUAL` (limit 0x1ffffffffffff); usermode `TURING_USERMODE_A`/`HOPPER_USERMODE_A` mapped 64 KiB (doorbell at 0x90 = `NVC361_NOTIFY_CHANNEL_PENDING`, OGKM `sdk/class/clc361.h:33`; PTIMER at 0x80/0x84 `TIME_0/1`) | spike (nvrm.c:580-635) |
| (deferred open) | `NV_ESC_WAIT_OPEN_COMPLETE` (`nv_ioctl_wait_open_complete_t {int rc; NvU32 adapterStatus}`, OGKM `kernel-open/common/inc/nv-ioctl.h:152-156`, escape `nv-ioctl-numbers.h:46`): neither the spike nor TG calls it; needed if the device's open completes asynchronously *(inf)* | known struct; when needed unknown |
| cuDeviceGetUuid | `NV2080_CTRL_CMD_GPU_GET_GID_INFO` flags FORMAT_BINARY, length 16 | spike (nvrm.c:649-654) |
| cuDeviceGetName | `NV2080_CTRL_CMD_GPU_GET_NAME_STRING` (0x20800110, `ctrl2080gpu.h:308-326`): 68 B on 595/610/615, 132 B on 570/580 (size-checked, see 12) | known |
| cuDeviceTotalMem, cuMemGetInfo | `NV2080_CTRL_CMD_FB_GET_INFO_V2` (0x20801303): `TOTAL_RAM_SIZE` 0x8, `HEAP_SIZE` 0x9, `HEAP_FREE` 0x16, `USABLE_RAM_SIZE` 0x20 (`ctrl2080fb.h`); values in KiB *(inf)*. Params 1028 B on 580+/595, 460 B on 570 | known (units inf) |
| attr 37 bus width (nwc `jit.c:1269,1805,1837`) | FB_GET_INFO_V2 `BUS_WIDTH` 0xB | known |
| attr 38 L2 size | FB_GET_INFO_V2 `L2CACHE_SIZE` 0x1B | known |
| attrs 75/76 CC major/minor (nwc `cc.c:33`; mcuda `mod.c:1731`) | `NV2080_CTRL_CMD_GR_GET_INFO` `SM_VERSION` (0xC): 0x800 / 0x806 / 0x809 / 0x900 / 0xa00 / **0xa04 = sm_120** (TG ops_nv.py:32 and the FIXME at 618) | spike reads it; mapping from TG |
| attr 16 multiProcessorCount (nwc `attn_cu.c:60`, `jit.c` roofline) | GR_GET_INFO `LITTER_NUM_*` are per-chip **maxima** (ctrl0080gr.h:122-134), wrong on floorswept parts. Real count: `NV2080_CTRL_CMD_GR_GET_GLOBAL_SM_ORDER` (0x2080121b, numSm) or popcount of `GR_GET_TPC_MASK` per GPC x SM_PER_TPC (TG does this for PMA, ops_nv.py:774-776). Which one libcuda uses: unknown (ioctlspy) | known controls; choice unknown |
| attrs 13 / 36 clockRate, memoryClockRate (nwc uses both for the roofline, `jit.c:1807,1839`) | no CLK controls in the open SDK; candidate `NV2080_CTRL_CMD_PERF_GET_LEVEL_INFO_V2` (0x2080200b, `ctrl2080perf.h:675-682`, per-domain clocks). What libcuda reports (max boost? base?): unknown; fallback NWC_PEAK_CLOCK_MHZ | unknown |
| attrs 33/34/50 PCI ids | card info `pci` (nvrm.c:52-61) or `NV2080_CTRL_CMD_BUS_GET_PCI_INFO` (0x20801801) | known |
| attr 39 maxThreadsPerSM | GR_GET_INFO `MAX_WARPS_PER_SM` (0xD) x 32 | spike reads it |
| attr 32 ECC | `NV2080_CTRL_CMD_GPU_QUERY_ECC_STATUS` (0x2080012f) | known |
| the rest of `cudaGetDeviceProperties` (`rt.c:119-192`, ~50 attributes: limits, regs 64K, shared per block/SM, async engines, UVA=1, managed=0...) | per-arch constant table keyed by SM_VERSION *(inf: CUDA guide's per-CC tables)* | unknown (table to write) |
| cuDeviceCanAccessPeer, cuDeviceGetP2PAttribute | `NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_V2` (0x12b) / `_MATRIX` (0x13a) (`ctrl0000system.h:1190,1305`) | known control; field use unknown |
| (clock boost) | TG raises clocks for CUDA work: `NV2080_CTRL_CMD_PERF_BOOST` duration 0xffffffff, CUDA_YES, PRIORITY_HIGH, BOOST_TO_MAX (ops_nv.py:598-600); whether libcuda does this: unknown | known (optional) |

### 2. Context (per-device state)

| entry | RM calls / design | Status |
|---|---|---|
| cuDevicePrimaryCtxRetain / SetFlags / GetState, cuCtxSetCurrent | no RM object: the "context" is our per-device struct (device, subdevice, vaspace, TSG, channels), created on first retain; current = TLS index (drv.c already keeps it) | design |
| (the GPU VA space) | `FERMI_VASPACE_A` (0x90f1) vaBase 0x1000, vaSize 0x1fffffb000000, flags ENABLE_PAGE_FAULTING \| IS_EXTERNALLY_OWNED; `UVM_REGISTER_GPU` (rmCtrlFd -1), `UVM_REGISTER_GPU_VASPACE` | spike (nvrm.c:638-666) |
| (TSG + channels) | `KEPLER_CHANNEL_GROUP_A` (engineType GRAPHICS); `FERMI_CONTEXT_SHARE_A` (SUBCONTEXT_ASYNC); per channel: GPFIFO class (c56f Ampere/Ada, c86f Hopper, c96f/ca6f Blackwell) with ring + USERD in contiguous WC VRAM (GPPut at USERD+0x8c, `clc56f.h:61`), error notifier (sysmem `NOTIFIER` type), engine object (compute/copy class) under the channel, `NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN`, `UVM_REGISTER_CHANNEL` (64 MiB low VA); `NVA06C_CTRL_CMD_GPFIFO_SCHEDULE` bEnable | spike (nvrm.c:473-512, 668-699) |
| cuCtxSynchronize, cudaDeviceReset | wait on every channel's last semaphore value | spike pieces (nvrm_wait) |
| cuCtxCreate_v2 (`mod.c:3426`: a context per compile thread, because libcuda's compiler blocks launches in its context) | not needed once compilation is ours; return the primary context | design |
| cuCtxGetStreamPriorityRange, cuStreamGetPriority | report [0,0]; TSG timeslice `NVA06C_CTRL_CMD_SET_TIMESLICE` (0xa06c0103) exists if priorities are wanted | known |

### 3. Memory

| entry | RM calls | Status |
|---|---|---|
| cuMemAlloc / cuMemFree | `NV1_MEMORY_USER` with `NV_MEMORY_ALLOCATION_PARAMS` (128 B every branch): type IMAGE, flags MAP_NOT_REQUIRED\|ALIGNMENT_FORCE\|IGNORE_BANK_PLACEMENT\|PERSISTENT_VIDMEM, attr PHYSICALITY, PAGE_SIZE_HUGE (2 MiB pages from 8 MiB up), attr2 GPU_CACHEABLE, HUGE_2MB, PREFER_NO_ZBC; GPU map = `UVM_CREATE_EXTERNAL_RANGE` + `NV_ESC_RM_MAP_MEMORY_DMA` (NVOS46: PAGE_SIZE_4KB, CACHE_SNOOP, DMA_OFFSET_FIXED) + `UVM_MAP_EXTERNAL_ALLOCATION` (ReadWriteAtomic). Free: `NV_ESC_RM_FREE` + `UVM_FREE` (TG ops_nv.py:502-509). A VA allocator that reuses freed ranges (spike and TG bump-allocate) | spike alloc (nvrm.c:355-413); free not done |
| (UVA lookups) cuPointerGetAttribute, cuMemGetAddressRange, cuMemHostGetDevicePointer, cuMemHostGetFlags (`rt.c:491-518`) | our own range table of every allocation (device, kind, base, size); host memory is mapped for the GPU at its CPU address, so HostGetDevicePointer = identity | design |
| cuMemHostAlloc / cuMemAllocHost / cuMemFreeHost (nwc: `jit.c:360,2209`, `dp.c:214,233,248`, `plan.c:514`) | anonymous `mmap` at a chosen low VA + `NV01_MEMORY_SYSTEM_OS_DESCRIPTOR` via `NV_ESC_RM_ALLOC_MEMORY` on the device fd (NVOS02: NONCONTIGUOUS, COHERENCY_CACHED, MAPPING_NO_MAP; handle chosen by the client) + GPU map as above | spike (nvrm.c:381-402) |
| HostAlloc PORTABLE (nwc `dp.c:233`) | map the one allocation into every device: `UVM_MAP_EXTERNAL_ALLOCATION` per GPU (perGpuAttributes) after one RM_MAP_MEMORY_DMA per device's `virtmem`; needs the shared client and UVM fd (section 1) | known (TG map(), ops_nv.py:531-537) |
| semaphore / QMD / pushbuffer memory | must be below 2^40: host class c56f `SEM_ADDR_HI` is 8 bits (OGD `clc56f.h:207-208`; Hopper+ c86f/c96f/ca6f have 25 bits); GPFIFO entry `GET_HI` 7:0 (40-bit pushbuffers on every class, OGKM `clc56f.h:272`, `clc96f.h:98`); `SEND_PCAS_A` and `DEPENDENT_QMD0_POINTER` are addr>>8 in 32 bits (40-bit QMDs). TG: "semaphores only reach 40 bits, so those go low" (ops_nv.py:466-467) | spike (low allocator) |
| cuMemHostRegister / Unregister | OS_DESCRIPTOR on existing page-aligned memory at its address (TG requires page alignment, ops_nv.py:534) | known; not used by nwc |
| cuMemAllocManaged | `mmap` of the `/dev/nvidia-uvm` fd creates a managed range (OGKM `kernel-open/nvidia-uvm/uvm.c:759-858` `uvm_mmap`), plus `UVM_SET_PREFERRED_LOCATION` etc. | known entry; not used by nwc |
| read-only / VRAM CPU access | NVOS33 map with `CACHING_TYPE_WRITECOMBINED<<23` into BAR1 (spike `NVRM_VRAM_MAPPED`); reads through WC are slow: D2H should go by copy engine | spike |

### 4. Copies and memset (copy class: c6b5/c7b5 Ampere, c8b5 Hopper, c9b5/cab5 Blackwell)

| entry | methods | Status |
|---|---|---|
| cuMemcpyDtoD(Async), HtoD/DtoH(Async) with pinned host | `OFFSET_IN_UPPER..OFFSET_OUT_LOWER` (0x400-0x40c), `LINE_LENGTH_IN` (0x418), `LAUNCH_DMA` NON_PIPELINED, pitch/pitch, virtual/virtual, 2 GiB per launch (OGD `dma-copy/clc6b5.h:74-153`; TG ops_nv.py:201-207) | spike (nvrm.c:1010-1036) |
| cuMemcpy HtoD/DtoH from **pageable** memory (nwc `jit.c:302,312,1209,1469,1493,1865,2197`, `dp.c:325`) | a pinned bounce buffer per device: CPU memcpy + CE copy in chunks, double-buffered; synchronous for cuMemcpy, and also for cuMemcpyAsync from pageable memory (libcuda's semantics *(inf)*) | design |
| cuMemsetD8(Async) (nwc `jit.c:1439,1524`) | CE remap: `SET_REMAP_CONST_A` (0x700) = byte replicated to 32 bits, `SET_REMAP_COMPONENTS` (0x708: DST_X=CONST_A, COMPONENT_SIZE, NUM_DST_COMPONENTS), `LAUNCH_DMA` with REMAP_ENABLE (bit 10) (OGD `clc6b5.h:100-205`); fields known, exact recipe (4-byte components for the aligned middle, 1-byte at the ends) *(inf)*; or a fill kernel on the compute channel | known fields; recipe inf |
| cuMemsetD2D8(Async), cuMemcpy2D* | `MULTI_LINE_ENABLE` (bit 9), `PITCH_IN/OUT` (0x410/0x414), `LINE_COUNT` (0x41c) | known; not used by nwc |
| cuMemcpyPeer(Async) (nwc `dp.c:310,371`) | with P2P: CE copy between the two VAs on either device's copy channel after peer mapping (section 9); without (consumer cards): staged through pinned host memory (TG hcq2.py:217-228 `stage_copy`) with a cross-device semaphore wait | known |
| completion of a copy | `SET_SEMAPHORE_A/B/PAYLOAD` (0x240-0x248) + `LAUNCH_DMA` FLUSH_ENABLE + SEMAPHORE_TYPE ONE_WORD (32-bit payload) or FOUR_WORD (payload + timestamp, TG ops_nv.py:209-213). Blackwell cab5: types renamed `RELEASE_SEMAPHORE_NO/WITH_TIMESTAMP`, `SET_SEMAPHORE_PAYLOAD_UPPER` (0x24c) and `LAUNCH_DMA_SEMAPHORE_PAYLOAD_SIZE` bit 27 for 64-bit payloads (OGD `clcab5.h:54,97-103,165`). The spike's copy semaphore is one word, compared as 64 bits: fine until 2^32 releases | spike (32-bit) |

### 5. Modules, code, function attributes

| entry | what | Status |
|---|---|---|
| PTX -> SASS (today: `cuModuleLoadDataEx` of PTX and `cuLinkCreate/AddData/Complete/Destroy`, `mod.c:2023-2083,2698-2751,2870`) | no driver JIT any more: every kernel goes through microc's own compiler (`MCUDA_SASS=own`, `sass/`, `docs/sass-sm120.md`; sm_80/86/89 via `px_sm8x.c`, `docs/sass-ampere-ada.md`: "every microc GPU test and nwc's tests pass" on sm_86 and sm_89). Linking several units + the device library (`cuda/hw/dev`) = whole-program compile of the concatenated PTX, or our own cubin linker. Alternative that keeps one NVIDIA user-space library: dlopen `libnvidia-ptxjitcompiler.so` (undocumented interface) | unknown (decision: own SASS for sm_80/86/89/120 only; sm_90/100 have no own SASS) |
| compile cache (`CUDA_CACHE_PATH`, drv.c:91-101) | mcuda's own cubin cache keyed by our compiler's version | design |
| cuModuleLoadData (cubin) | ELF: allocated sections 128-aligned into one VRAM image with >=4 KiB of padding after it ("prefetch past the end must not fault", TG ops_nv.py:290-291); `.text.<k>`, `.nv.constantN[.<k>]`, `.nv.shared.<k>`, `.nv.info[.<k>]` | spike (one kernel per load, nvrm.c:758-876) |
| relocations | R_CUDA_64 (2), R_CUDA_ABS32_LO_32 (0x38), R_CUDA_ABS32_HI_32 (0x39) are all TG handles (ops_nv.py:276-280); others fail loudly in both. Global variables' addresses sit in bank 4 (`.nv.constant4`, one relocated 64-bit word each, `MC sass/px_isel.c:25-27`) | spike |
| `.nv.global` (NOBITS) and `.nv.global.init` | the spike skips NOBITS sections (nvrm.c:777) and then relocates against them as if absolute (nvrm.c:815-817): wrong address for any zero-initialized `__device__` variable. TG's loader only places PROGBITS too (support/elf.py:37-42). Fix: give NOBITS sections zeroed space in the image | known; spike bug |
| a module with several kernels | load the image once, functions = symbols of `.text.*` (cuModuleGetFunction); the spike loads a whole image per kernel name | design |
| cuModuleGetGlobal (`mod.c` hw_symbol) | symbol (STT_OBJECT) in symtab: image_va + section offset + st_value, size st_size; `__constant__` variables live in bank 3 (`.nv.constant3`, bytes at the image address the QMD's bank 3 points to); mcuda's `hw_symbol_sync` copies them D2D per kernel copy (`mod.c:3826-3832`) | known (inf for bank 3 = image bytes) |
| cuFuncGetAttribute (`rt.c:320-335`, `mod.c:3335,3583,3819,3859`) | NUM_REGS: `EIATTR_REGCOUNT` 0x2f or `sh_info>>24`; LOCAL_SIZE: `EIATTR_FRAME_SIZE` 0x11 / `MIN_STACK_SIZE` 0x12 (TG adds 0x240, ops_nv.py:272); SHARED_SIZE: `.nv.shared.<k>` size; CONST_SIZE: `.nv.constant0.<k>`; params: `EIATTR_PARAM_CBANK` 0x0a, `KPARAM_INFO` 0x17, `CBANK_PARAM_SIZE` 0x19; MAX_THREADS: `EIATTR_MAX_THREADS` 0x05 / register limit (TG ops_nv.py:317-318: 64K regs, 256-reg warp granule, 4-warp granule); barriers: `sh_flags>>20 & 0x1f` or `EIATTR_NUM_BARRIERS` 0x4c (MC `sass/eiattr.h`); MAX_DYNAMIC_SHARED: ours (default 48 KiB, raised by cuFuncSetAttribute up to the per-arch opt-in limit); BINARY/PTX_VERSION: e_flags / our PTX | known |
| cuFuncSetAttribute(8 = MAX_DYNAMIC_SHARED) | host-side bookkeeping, checked at launch against the per-arch maximum (99 KiB sm_86/89/120, 163 KiB sm_80, 227 KiB sm_90/100 *(inf)*) | design |
| cuOccupancyMaxActiveBlocksPerMultiprocessorWithFlags | host formula: min over warps (MAX_WARPS_PER_SM), registers (64K, per-warp granule 256), shared (SM carveout minus 1 KiB reserved per block on sm_80+ *(inf)*), max blocks per SM (16 sm_86/89, 32 sm_80/90/100, 24 sm_120 *(inf)*) | unknown (per-arch table) |
| cuLaunchKernel kernelParams packing | `void **args` -> bytes by `EIATTR_KPARAM_INFO` (ordinal, offset, size) or by mcuda's own PTX signature; copied after the driver words of bank 0 | known |

### 6. Launch: QMD and bank 0 per generation

QMD layouts (field bit ranges), all in OGD `classes/compute`: **V03_00** for sm_80 (`clc6c0qmd.h`, class c6c0),
sm_86 (`clc7c0qmd.h`, c7c0), sm_89 (`clc9c0qmd.h`, c9c0; identical to c6c0's but for reserved fields), 256 B;
**V04_00** sm_90 (`clcbc0qmd.h`, cbc0), 384 B; **V05_00** sm_100 (`clcdc0qmd.h`, cdc0) and sm_120 (`clcec0qmd.h`,
cec0, identical to cdc0's V05_00), 384 B. TG supports V03 and V05 only (ops_nv.py:58-63), no Hopper.

| item | V03 (sm_80/86/89) | V04 (sm_90) | V05 (sm_100/120) | Status |
|---|---|---|---|---|
| version | QMD_MAJOR_VERSION 583:580 = 3, QMD_VERSION 579:576 | 583:580 = 4; QMD_TYPE 25:23 GRID_CTA | 471:468 = 5; QMD_TYPE 153:151 = GRID_CTA | spike V05 only (nvrm.c:919-920) |
| grid | CTA_RASTER_WIDTH 415:384, HEIGHT 431:416, DEPTH 463:448 | GRID_WIDTH 1055:1024, HEIGHT 1071:1056, DEPTH 1103:1088 | GRID_WIDTH 1279:1248, HEIGHT 1295:1280, DEPTH 1327:1312 | known; spike V05 |
| block | CTA_THREAD_DIMENSION0..2 607:592 / 623:608 / 639:624 | 1167:1152 / 1183:1168 / 1199:1184 | 1103:1088 / 1119:1104 / 1127:1120 | known |
| program address | PROGRAM_ADDRESS_LOWER/UPPER 1567:1536 / 1584:1568 (bytes); PREFETCH_ADDR >>8 287:256 / 1640:1632, PREFETCH_SIZE 1649:1641 | ADDRESS 1247:1216 / 1272:1248 (bytes); PREFETCH >>8 1375:1344 / 1392:1376, SIZE 1401:1393 | ADDRESS_SHIFTED4 1055:1024 / 1076:1056; PREFETCH >>8 1919:1888 / 1936:1920, SIZE 1085:1077 | known; spike V05 |
| registers, barriers | REGISTER_COUNT_V 656:648; BARRIER_COUNT 767:763 | 1208:1200; 1215:1211 | 1136:1128; 1141:1137 | known |
| SASS_VERSION | 1663:1656 | 543:536 | 455:448 (`((sm&0xf00)>>4)\|(sm&0xf)`, TG ops_nv.py:314) | known |
| shared memory (static + **dynamic**) | SHARED_MEMORY_SIZE 561:544 (bytes) | 601:584 (bytes) | SHARED_MEMORY_SIZE_SHIFTED7 1162:1152 | spike: static only, no dynamic (nvrm.c:797,833,924) |
| carveout (L1/shared split) | MIN 567:562, MAX 574:569, TARGET 662:657 | MIN 613:608, MAX 619:614, TARGET 625:620 | MIN 1168:1163, MAX 1174:1169, TARGET 1180:1175 | value = KiB/4+1 of {32,64,100} and MAX 0x1a (100 KiB) in TG (ops_nv.py:306,313): right for 100 KiB parts only; sm_80 (164 KiB) and sm_90 (228 KiB) need their own steps *(inf)* |
| local memory (stack) per thread | SHADER_LOCAL_MEMORY_HIGH_SIZE 1623:1600 (LOW 759:736) | HIGH 567:544, LOW 535:512 | HIGH_SIZE_SHIFTED4 1215:1200, LOW 1199:1184 | known |
| constant banks i=0..7 | ADDR_LOWER/UPPER(i) 1055+64i:1024+64i / 1072+64i:1056+64i (bytes), SIZE_SHIFTED4 1087+64i:1075+64i, VALID(i) bit 640+i, INVALIDATE(i) 1074+64i | ADDR_SHIFTED6(i) 1567+64i:1536+64i / 1586+64i:1568+64i, SIZE_SHIFTED4 1599+64i:1587+64i, VALID(i) 416+4i | ADDR_SHIFTED6(i) 1375+64i:1344+64i / 1394+64i:1376+64i, SIZE 1407+64i:1395+64i, VALID(i) 1856+4i | spike V05 |
| completion release (2 slots) | RELEASE0_ADDRESS 799:768/807:800, ENABLE 823, STRUCTURE_SIZE 831:830, PAYLOAD64B 829, PAYLOAD 863:832/895:864 | RELEASE_ENABLE(i) 320+16i, STRUCTURE_SIZE(i), PAYLOAD64B(i) 332+16i; RELEASE_SEMAPHORE0_ADDR 671:640/696:672, PAYLOAD 735:704/767:736 | RELEASE_ENABLE(i) 288+16i; SEMAPHORE0_ADDR 511:480/536:512, PAYLOAD 575:544/607:576 | known (TG `QMD.set_release` ops_nv.py:89-95: STRUCTURE_SIZE 0 = with timestamp) |
| chaining (stream order) | DEPENDENT_QMD0_POINTER 511:480, ENABLE 512, ACTION 515:513 (1 = QMD_SCHEDULE), PREFETCH 516 | POINTER 479:448 | POINTER 415:384, ENABLE 336, ACTION 339:337, PREFETCH 340 | spike V05 (nvrm.c:962-967) |
| cache invalidation, membar | INVALIDATE_SHADER_DATA_CACHE 189, CWD_MEMBAR_TYPE 369:368 L1_SYSMEMBAR, SM_GLOBAL_CACHING_ENABLE 134 | 605, CWD_MEMBAR_TYPE 1137:1136 | 472-475, CWD_MEMBAR_TYPE 625:624 | known |
| clusters (CGA) | none | GPC_CGA_WIDTH/HEIGHT/DEPTH 2149:2144 / 2157:2152 / 2165:2160, GPU_CGA_* 2223:2208.., CGA_CTA_DISTRIBUTION_MODE 2207 | GPC_CGA_* 2053:2048 / 2061:2056 / 2069:2064, LARGE_GPC_CGA_*_MINUS_ONE 2075:2072 / 2079:2076, GPU_CGA_* 2127:2112.. | fields known; semantics, the needed shared-memory/bank-0 setup unknown; nwc does not use clusters |
| cooperative launch (grid sync) | no QMD field; libcuda checks co-residency and lays out the grid-sync state *(inf)* | | | unknown; not used by nwc |
| occupancy hints | none | OCCUPANCY_MAX_WARP etc. 1295:1288.. | 751:744.. ; SHARED_MEM_BARRIER_INIT_ENABLE 1181 | known fields, use unknown (leave 0) |

**Bank 0 (the driver's words, then the parameters)** (`MC docs/sass-ampere-ada.md:59-71`, `sass/px_isel.c:15-51,1557-1590`):

| slot | sm_80/86/89 | sm_120 | Status |
|---|---|---|---|
| parameters start | 0x160 | 0x380 | spike (sm_120) |
| ntid / nctaid | 0x0-0x8 / 0xc-0x14 (TG does not fill these: its kernels bake dims) | 0x360-0x368 / 0x370-0x378 | spike (sm_120) |
| shared / local window (64-bit) | 0x18 / 0x20 (TG cbuf_0[6:10]) | 0x2f0 / 0x2f8 (cb[188..191]) | spike (sm_120) |
| stack pointer | 0x28 = 0xfffdc0 (TG ops_nv.py:302) | 0x37c = 0xfffdc0 (cb[223]) | spike (sm_120) |
| dynamic shared size | 0x2c | `c[0x0][0x2ac - 0xa0*CgaSize]` (px_isel.c:1583-1588) | unknown slot values on sm_120 for cluster sizes > 1 |
| bank 3 base (cvta.const) | 0x50 | 0x120 | not filled by spike or TG; must hold the bank-3 VA |
| global memory descriptor | 0x118 | 0x358 (`LDCU.64 UR4, c[0x0][0x358]`) | unknown: libcuda's value; TG and the spike leave 0 and work *(inf)* |
| min size of bank 0 | 12 words (TG ops_nv.py:283) | 224 words (index 223) | known |

Device-wide setup (once, and again when the stack grows) — methods in OGD `clc6c0.h`/`clcec0.h`:
`SET_OBJECT`, `SET_SHADER_LOCAL_MEMORY_WINDOW_A/B` (0x7b0), `SET_SHADER_SHARED_MEMORY_WINDOW_A/B` (0x2a0),
`SET_SHADER_LOCAL_MEMORY_A/B` (0x790) and `_NON_THROTTLED_A/B/C` (0x2e4); size per TPC =
round_up(round_up(slm*32,0x200) * warps_per_sm * sm_per_tpc, 0x8000), total x tpc_per_gpc x gpcs with the LITTER
maxima (TG ops_nv.py:141-142, 189-191). **Spike**: fixed 1 KiB/thread and fails above it (nvrm.c:700-708, 868);
needed: grow on demand (WFI, new buffer, re-send the three methods), like TG's `_ensure_buf("local_mem")`
(ops_nv.py:707-711). Per launch: `INVALIDATE_SHADER_CACHES_NO_WFI` (0x1698) then `SEND_PCAS_A` (0x2b4, QMD>>8)
+ `SEND_SIGNALING_PCAS2_B` (0x2c0, PREFETCH_SCHEDULE) for the first launch of a chain; later ones by
DEPENDENT_QMD0 — spike (nvrm.c:962-976).

### 7. Streams, events, host synchronization

| entry | design / RM | Status |
|---|---|---|
| cuStreamCreateWithPriority / Destroy / GetFlags (nwc: `dp.c:207` compute + copy stream per replica, `jit.c` one `gstream`) | **TG's model**: one compute + one copy channel per device; "streams" are timelines over them; cross-queue order by semaphores (hcq2.py:300-357). Fits nwc (rs[r]/cs[r] = compute/copy). Loses kernel-kernel concurrency between streams; for that: more compute channels in the same TSG (each its own GPFIFO, token, `UVM_REGISTER_CHANNEL`), whether they overlap within a TSG with one ctxshare or need a ctxshare each (subcontexts, `MAX_SUBCONTEXT_COUNT` GR info 0x2c): unknown (ioctlspy of a 2-stream CUDA program) | design; multi-channel unknown |
| kernel order within a stream | QMD chaining (DEPENDENT_QMD0) in one submission; a semaphore acquire breaks the chain, so a launch after a wait also waits for the previous launch (TG hcq2.py:324-328, ops_nv.py:149-151) | spike (chaining) |
| cuEventRecord(WithFlags) (nwc 14 sites) | host-class release `SEM_ADDR_LO..SEM_EXECUTE` (0x5c-0x6c) OPERATION RELEASE, RELEASE_WFI, PAYLOAD_SIZE 64BIT, `RELEASE_TIMESTAMP_EN` (bit 25) for timing events (writes payload then 64-bit timestamp, 16 B, TG slot layout hcq2.py:292), then `NON_STALL_INTERRUPT` (OGD `clc56f.h:109,205-233`; TG ops_nv.py:118-126). On a compute queue the release can ride in the last QMD's release slot (ops_nv.py:153-156). On the copy queue: four-word semaphore (section 4) | spike (release without timestamp) |
| cuEventElapsedTime | (t1 - t0) of the 64-bit timestamps; units ns *(inf: TG `timestamp_divider` 1000 -> us, device.py:359)* | known |
| cuStreamWaitEvent (nwc `dp.c`, `jit.c`) | `SEM_EXECUTE` OPERATION `ACQ_CIRC_GEQ` (3), 64-bit payload, on the waiting channel (TG ops_nv.py:121); across devices the event's memory must be host memory mapped on both GPUs | known |
| cuEventQuery / cuStreamQuery | compare the semaphore word in host memory | spike pieces |
| cuEventSynchronize / cuStreamSynchronize / cuCtxSynchronize | spin with timeout (spike `wait_sem` nvrm.c:991-1004; TG `_wait_signal` device.py:398-405, 30 s timeout). Blocking sync (no spinning core): `NV01_EVENT_OS_EVENT` + `NV_ESC_ALLOC_OS_EVENT` + `NV2080_CTRL_CMD_EVENT_SET_NOTIFICATION` (0x20800301) on the non-stall interrupt, then poll/read the fd: details unknown (neither spike nor TG does it) | spike (spin); blocking unknown |
| GPFIFO ring flow control | the spike never reads GPGet (USERD+0x88) and wraps the 1024-entry ring and the 16 MiB QMD ring without checking completion (nvrm.c:449-454, 900-901); pushbuffer wrap waits for the whole channel (nvrm.c:459-471). Needed: per-entry completion tracking (semaphore value per entry) before reusing ring slots, QMD slots, pushbuffer space | known; spike gap |
| host<->GPU clock (profiling) | usermode `TIME_0/TIME_1` at 0x80/0x84 (`clc361.h:31-32`) or `NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO` (0x20800406) | known |

### 8. Graphs (nwc: capture of kernels + memset + D2H/D2D copies, replayed with identical buffers, `jit.c:1594-1620`)

| entry | design | Status |
|---|---|---|
| cuStreamBeginCapture / EndCapture / IsCapturing | ours: capture appends launches (with their parameter bytes), copies, memsets, event records/waits to a list instead of submitting | design |
| cuGraphInstantiateWithFlags | build once: per channel a pushbuffer (acquire of the previous replay's/stream's semaphore, cache invalidate, SEND_PCAS of the first QMD, cross-channel acquires, final release), a QMD + bank-0 slot per launch with all addresses and arguments resolved, launches chained by DEPENDENT_QMD0, the last QMD carrying the release (TG section below) | design |
| cuGraphLaunch | wait until the previous replay of this exec is done (its QMDs are reused), patch only the semaphore values (the stream's timeline), one GPFIFO entry + GPPut + doorbell per channel used: no ioctl | design (TG pattern) |
| cuGraphExecDestroy / cuGraphDestroy | free the slots after the last replay completes | design |

### 9. P2P and multi-GPU

| entry | RM / UVM | Status |
|---|---|---|
| several GPUs in one process | one client, one UVM fd and VA allocator (section 1); each GPU: `UVM_REGISTER_GPU` + its own `FERMI_VASPACE_A` registered with `UVM_REGISTER_GPU_VASPACE` (TG ops_nv.py:431-438) | known; spike per-device only |
| cuDeviceCanAccessPeer / GetP2PAttribute | `NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_V2` / `_MATRIX` | known control |
| cuCtxEnablePeerAccess / Disable | `UVM_ENABLE_PEER_ACCESS` (29) / `UVM_DISABLE_PEER_ACCESS` (30) {uuidA, uuidB, status} 36 B (`uvm_ioctl.h:357-370`); TG does it for every pair at device open and fails without P2P (ops_nv.py:440-442). Then every existing and later allocation of A gets `UVM_MAP_EXTERNAL_ALLOCATION` with B's UUID (create_range false, TG ops_nv.py:537) | known |
| peer copies | CE copy on either device with both VAs mapped; staged through host otherwise (section 4) | known |
| cross-device ordering | semaphores in host memory mapped on all GPUs; acquire on the consumer's channel (TG slots are `host=True, uncached=True`, hcq2.py:293-294) | known |

### 10. MIG

| step | RM / UVM | Status |
|---|---|---|
| find the instances | `NV2080_CTRL_CMD_GPU_GET_PARTITIONS` (0x20800175, 1864 B all branches), `GET_ACTIVE_PARTITION_IDS` (0x2080018b); MIG-UUID of `CUDA_VISIBLE_DEVICES` -> swizzId / CI id | known controls |
| subscribe | `AMPERE_SMC_PARTITION_REF` (0xc637) under the subdevice {capDescriptor (fd), swizzId} and `AMPERE_SMC_EXEC_PARTITION_REF` (0xc638) under it {capDescriptor, execPartitionId} (`sdk/class/clc637.h:50-61`, `clc638.h:38-49`). capDescriptor = fd of `/dev/nvidia-caps/nvidia-cap<N>`, N from `/proc/driver/nvidia/capabilities/gpu<M>/mig/gi<G>/access` (and `.../ci<C>/access`) *(inf)*; how later TSG/channel allocations are routed to the GI (client subscription) and which GR engine type the TSG takes: unknown | unknown (ioctlspy on a MIG pod) |
| UVM | `UVM_REGISTER_GPU` with rmCtrlFd = ctl fd, hClient, **hSmcPartRef** = the 0xc637 handle; gpu_uuid IN = physical GPU, OUT = the GI's UUID (`uvm_ioctl.h:434-445`, `uvm_gpu.c:4028-4045`, `3031-3032`), to be used in later UVM calls *(inf)* | known |
| device numbers | SM count, memory from the partition (GR/FB info under the subscription *(inf)*) | unknown |

### 11. Errors

| item | RM / how | Status |
|---|---|---|
| channel error notifier | `hObjectError` of each channel (spike: 1 MiB sysmem NOTIFIER, nvrm.c:687; TG 48 MiB, ops_nv.py:654); array of `NvNotification {timeStamp, info32, info16, status}` (`sdk/nvgputypes.h:57-64`), index `NOTIFIERS_RC` = 0 (`sdk/class/clc96fsw.h:29`); RC code in info32 *(inf)*: 31 MMU fault, 13 GR exception (`sdk/nverror.h:37,49`). Never read by the spike: poll it while spinning, map to cudaErrorIllegalAddress (700) / LaunchFailure (719), sticky per context | known struct; codes inf |
| fault diagnosis | `GT200_DEBUGGER` (0x83de) {hAppClient, hClass3dObject = the compute object} (TG keeps the compute object's handle, ops_nv.py:662-665; the spike does not, nvrm.c:490); `NV83DE_CTRL_CMD_DEBUG_READ_ALL_SM_ERROR_STATES` (0x83de030c, 4824 B) -> hwwGlobalEsr/WarpEsr/PC; `NV83DE_CTRL_CMD_DEBUG_READ_MMU_FAULT_INFO` (0x83de0328, 72 B) -> fault address/type/access (TG `on_device_hang` ops_nv.py:725-743); clear: `DEBUG_CLEAR_ALL_SM_ERROR_STATES` (0x83de0310) | known |
| hang / timeout | spin timeout (TG 30 s, device.py:360) then the debugger reads | known |
| recovery | after an RC the channel is dead: free and re-create TSG/channels (and the context's state) *(inf)*; libcuda makes the context unusable | unknown details |
| MMU faults on our VA space | VA space is UVM-owned with page faulting on; a fault outside a UVM-mapped range is not serviceable and ends as an RC on the channel *(inf)* | inf |
| `__trap`, `assert`, device printf | trap -> SM error -> RC; printf needs a buffer and a host reader of our own (none in mcuda today *(inf)*) | unknown |

### 12. Version handling (rows; plan below)

| item | data | Status |
|---|---|---|
| RM control parameter sizes | exact size required: `paramsSize != ctrlParamsSize` -> NV_ERR_INVALID_ARGUMENT (OGKM `src/nvidia/src/kernel/rmapi/control.c:448-450`), and `NV_ERR_INVALID_PARAM_STRUCT` in resserv (`rs_resource.c:134-142`). Alloc params: copied by size, checks are per class *(inf)* | known |
| spike struct sizes vs 595.99.02 | NVOS46 64, VASPACE 56, CHANNEL_GROUP 20, CHANNEL_ALLOC 368: match 595. **GPFIFO_SCHEDULE**: the spike passed 2 B, 595 has 3 (`bSkipEnable`, `ctrla06fgpfifo.h:72`): rejected with 0x1f, now 3 | spike |
| ioctl numbers | `NV_ESC_*` used and every `UVM_*` used are the same in 570/580/610/615 (diff of the autogen constants; 610 dropped `NV_ESC_RM_CONFIG_*`, range-group and MPS UVM ioctls). UVM ioctl numbers carry no size | known |
| RM API version check | `NV_ESC_CHECK_VERSION_STR` (`nv_ioctl_rm_api_version_t`, `nv-ioctl.h:100-111`): libcuda's strict check; TG and the spike skip it and work | known (skip) |

### 13. Version-handling plan

How TG does it: open the root client, `NV0000_CTRL_CMD_SYSTEM_GET_BUILD_VERSION_V2`, take the major of
`driverVersionBuffer` and switch the whole header module: `>=615 nv_615`, `>=610 nv_610`, `>=580 nv_580`, else
`nv_570` (TG ops_nv.py:25, 372-376). The modules are generated with libclang from the headers of a pinned
open-gpu-kernel-modules commit or tag per bucket (TG autogen/__init__.py:5-8: 570 = commit `81fe4fb`, 580 =
`2af9f1f`, 610 = tag 610.43.03, 615 = tag 615.78.08; header list :74-89; struct `SIZE` from
`clang_Type_getSizeOf`, support/autogen.py:149).

Structs that change size (from the `SIZE` of each `c.Struct` in the four modules; field offsets from
`register_fields`; 595 read from OGKM):

| struct | 570 | 580 | 595 | 610 | 615 | change |
|---|---|---|---|---|---|---|
| NVOS46_PARAMETERS (map DMA) | 56 | 64 | 64 | 64 | 64 | +flags2, kindOverride (580) |
| NV_VASPACE_ALLOCATION_PARAMETERS | 48 | 56 | 56 | 56 | 56 | +pasid (580) |
| NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS | 20 | 20 | 20 | 20 | 28 | +reserved, internalFlags (615) |
| NV_CHANNEL_ALLOC_PARAMS | 368 | 368 | 368 | 376 | 376 | +hHandleVASpace at 32: **every later field moves 8** (610) |
| NVA06C/NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS | 2 | 3 | 3 | 3 | 3 | +bSkipEnable (580) |
| UVM_FREE_PARAMS | 24 | 24 | 16 | 16 | 16 | length removed (between 580 and 595) |
| UVM_UNREGISTER_CHANNEL_PARAMS | 28 | 28 | 12 | 12 | 12 | gpuUuid removed (between 580 and 595) |
| NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS | 132 | 132 | 68 | 68 | 68 | unicode half dropped (between 580 and 595) |
| NV2080_CTRL_FB_GET_INFO_V2_PARAMS | 460 | 1028 | 1028 | 1028 | 1028 | list 57 -> 128 entries (580) |
| NV2080_CTRL_GPU_GET_INFO_V2_PARAMS | 524 | 564 | 564 | 580 | 580 | list length |

Unchanged in all four (bytes): NVOS00 16, NVOS02 48, NVOS21 32, NVOS33 48, NVOS54 32, NVOS55 28, NVOS64 48,
nv_ioctl_card_info_t 72, nvos02/33-with-fd 56, NV_MEMORY_ALLOCATION_PARAMS 128, NV0080_ALLOC 56, NV2080_ALLOC 4,
NV_MEMORY_VIRTUAL_ALLOCATION 24, NV_CTXSHARE_ALLOCATION 12, NV83DE_ALLOC 12, BUILD_VERSION_V2 1032, GET_ID_INFO_V2 32,
GET_CLASSLIST 16, GET_GID_INFO 268, GR_GET_INFO 32, GET_WORK_SUBMIT_TOKEN 4, PERF_BOOST 8, FB_FLUSH_GPU_CACHE 4024,
READ_ALL_SM_ERROR_STATES 4824, READ_MMU_FAULT_INFO 72, GPU_GET_PARTITIONS 1864, UVM_INITIALIZE 16, UVM_MM_INITIALIZE 8,
UVM_REGISTER_GPU 40, UVM_REGISTER_GPU_VASPACE 32, UVM_REGISTER_CHANNEL 56, UVM_CREATE_EXTERNAL_RANGE 24,
UVM_MAP_EXTERNAL_ALLOCATION 9264, UVM_ENABLE/DISABLE_PEER_ACCESS 36, UVM_UNREGISTER_GPU 20.

TG's buckets are coarse: a 595 driver gets `nv_580`, whose UVM_FREE (24), UVM_UNREGISTER_CHANNEL (28) and
NAME_STRING (132) are not 595's. The UVM ones pass silently (no size in the ioctl number; the kernel writes
rmStatus at offset 8, TG reads it at 16 and overwrites nothing that matters) *(inf)*; the RM control would fail.

Plan for nvrm:
1. Read `BUILD_VERSION_V2` right after the root client (already in the spike), parse major.minor.
2. Keep one C layout per struct that changes (the table above), chosen per call by version thresholds:
   `>=580` NVOS46/VASPACE/SCHEDULE new; `>=595` (until the exact release is known: between 580.x and 595.99.02)
   UVM_FREE/UNREGISTER_CHANNEL/NAME_STRING new; `>=610` CHANNEL_ALLOC with hHandleVASpace; `>=615` CHANNEL_GROUP
   new. Fill through accessor functions so call sites do not change.
3. For RM controls, a mismatch is caught by the driver (exact size check): on NV_ERR_INVALID_ARGUMENT /
   INVALID_PARAM_STRUCT retry with the other layout once and remember it (self-correcting for drivers we have not
   seen). Allocs and UVM ioctls give no such signal: those must come from the table.
4. Pin and check: a test that compares our struct sizes against the headers of each supported tag (570.x,
   580.x, 595.99.02, 610.43.03, 615.78.08, and the 620.70.06 the README's pods run) — cheap to keep current by
   rerunning the size diff used here (`scratchpad/tools/nvsizes.py`-style, over OGKM tags rather than tinygrad's
   autogen).
5. Refuse drivers older than 570 (TG's floor) or newer than the newest checked, with an override env var.

### 14. Launch batching as tinygrad does it (HCQ, `hcq2.py` + `ops_nv.py` + `realize.py`)

What is prebuilt (once per schedule, at encode + link):
- Batches: a run of GPU calls, split by peer group (hcq2.py:381-402). Per (device, queue) a program
  (`_build_queues`, hcq2.py:306-357): open = acquire own and peers' **timeline** >= its value + memory barrier;
  per call = cross-queue acquires on per-queue signal slots (value = call tag + 1, only where a dependency was
  found by `DepsTracker` range overlap, hcq2.py:246-265), the call, a signal if anyone waits on it; close = wait
  the other queues' last signals, bump the device timeline. Queues: `COMPUTE:0`, `COPY:0` (only `COPY:n` for
  AMD all-to-all), so 1-2 per device.
- Encoding (`HWQueue.q`, hcq2.py:435-446): every method word into a byte blob; constants inline, everything
  else recorded as a patch (offset, expression).
- Compute (`NVComputeQueue.exec`, ops_nv.py:169-198): a QMD slot per launch in one `qmd_buf`
  (stride = round_up(QMD size, 256) + max kernargs), copied from the program's template (`NVProgramData`,
  ops_nv.py:245-318: everything but addresses fixed); bank 0 = driver words + arguments in the same slot;
  only the first launch of a chain gets `SEND_PCAS_A` + `SEND_SIGNALING_PCAS2_B`, the rest are DEPENDENT_QMD0 of
  the previous QMD; a signal after a launch goes into that QMD's release slots when free (ops_nv.py:153-156); the
  local-memory methods are emitted once per batch (189-191).
- Link (`hcq_link`, realize.py:218-228; fold rules 189-216): buffer addresses become constants, the blobs
  (cmdbuf, qmd_buf, program images with their relocations) are written once into CPU-mapped GPU memory; what is
  left are **runtime patches**: symbolic variables, addresses of input buffers, timeline values. Repeated
  runtime words are folded into one loop (`encode_cmdbuf`, hcq2.py:465-471). The leftover is lowered into a host
  program (`lower_call`, hcq2.py:532-543).

What happens per replay:
1. Fence: spin until the previous run of the same batch has signalled (`make_fence`, hcq2.py:99-109; timeout
   `Compiled.wait_timeout_ms` 30 s) — the QMDs and cmdbufs are reused in place, never copied.
2. Write the runtime patch words (only inputs/variables that change, plus timeline values).
3. Per queue `nv_submit` (ops_nv.py:104-109): `ring[put % n] = cmdbuf_va | (len_dw << 42) | (1 << 41)`; put++;
   `GPPut = put % n` (USERD+0x8c); doorbell (usermode+0x90) = work-submit token.
4. Announce: bump the device timeline (hcq2.py:111-113); `synchronize` spins on the timeline (device.py:407-412).

Cost per replay: **0 ioctls**; **1 GPFIFO entry + 1 doorbell per queue used** (typically 1 compute, +1 copy if
the batch copies) per device; CPU stores = runtime patches + 4 words per queue; on the GPU one SEND_PCAS per
chain (a chain breaks at every cross-queue wait).

For mcuda's graphs this means: instantiate = encode + link (all arguments are known at capture; nwc replays only
with identical buffers, `jit.c:1594-1599`, so nothing is patched but semaphore values); launch = fence on the
previous replay of the exec + timeline values + one GPFIFO entry and doorbell per channel. The same machinery
serves ordinary streams: an eager launch is a one-call "graph" whose QMD is written fresh and chained to the
stream's previous launch if that has not been submitted yet (the spike's `nvrm_launch`/`nvrm_submit` split,
nvrm.c:889-989).

### 15. Spike issues found while reading (to fix before building on it)

1. Per-device client / UVM fd / VA bump allocators starting at the same addresses: two devices in one process
   collide (nvrm.c:543-547, 381-387).
2. NOBITS sections (`.nv.global`) get no space and their relocations come out absolute (nvrm.c:777, 815-817).
3. QMD written as V05 for any class >= c6c0 (nvrm.c:618-620 vs 919-961): Ampere/Ada/Hopper need V03/V04 and the
   sm_8x bank-0 layout (0x160 parameters, dims at 0x0/0xc).
4. No dynamic shared memory; carveout from static size only (nvrm.c:918, 924).
5. Stack fixed at 1 KiB/thread (nvrm.c:700-708, 868).
6. QMD ring reused without a completion check (nvrm.c, nvrm_launch); the GPFIFO ring now waits on the semaphore value
   recorded per entry (USERD's GPGet reads 0 on GB20x), the pushbuffer waits for the channel when it wraps.
7. ~~`GPFIFO_SCHEDULE` parameter 2 B where 595 defines 3~~: confirmed (2 B returned 0x1f INVALID_ARGUMENT), fixed.
8. Error notifier never read; compute object handle not kept (debugger needs it) (nvrm.c:490, 687).
9. One kernel per image load (nvrm.c:758): modules with several kernels load the image several times.
10. Bank-0 slots for the bank-3 base (cvta.const) and the dynamic shared size are not filled.
