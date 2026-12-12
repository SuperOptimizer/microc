# A SASS superoptimiser for our own code (`sass/px_super.c`, `MCUDA_SASS=auto` / `super`)

Our own PTX -> SASS back end (`sass/`, docs/sass-sm120.md) makes one code per kernel by rule. This adds a search on
top of it, run where the kernel runs: STOKE's idea (a stochastic search over the code, a cost to minimise, every
candidate checked), with the device's time on the kernel's own arguments as the last word, and the choice between
the driver's code (ptxas), ours and ours superoptimised made per kernel and kept in mcuda's cache.

## 1. Use

| | |
|---|---|
| `MCUDA_SASS=auto` | each kernel (sm_120) runs the fastest of the driver's code, ours and ours superoptimised; kernels whose first launch takes less than `MCUDA_SUPER_MIN` us (default 50) keep the driver's without a search |
| `MCUDA_SASS=super` | ours superoptimised (or ours) for every kernel whatever the driver's does: for tests |
| `NWC_SASS=auto` / `super` | nwc (branch wf/superopt, src/jit.c): sets `MCUDA_SASS` before the first launch; default unset (ptxas) |
| `MCUDA_SUPER_SECS` | seconds of annealing a kernel (default 4, over all chains) |
| `MCUDA_SUPER_CHAINS` | annealing runs a kernel, each one candidate (3) |
| `MCUDA_SUPER_KNOBS=0`, `MCUDA_SUPER_CTL=0` | no search over px's switches, no control-bit variants |
| `MCUDA_SUPER_REPS` | timed launches a candidate, the least kept (10) |
| `MCUDA_SUPER_ONLY=TEXT` | only kernels with TEXT in their name are searched |
| `MCUDA_SUPER_REPORT=1`, `MCUDA_SUPER_LOG=1/2/3` | one line a kernel (the three times and the choice); every candidate; why a kernel is not searched |
| `pxtool super OUT.cubin KERNEL SECS FILE.ptx...` | the static part alone: KERNEL's code annealed against the cost model for SECS |

The choice is a file beside the driver's cubin in mcuda's cache (`PATH.sx`, `PATH.sxs` for `super`), keyed like the
cubin by the kernel's texts, the device's name and the driver's version, and stamped with the build of the run time:
a new build searches again. A run that dies during a search leaves `PATH.sxrun`: that kernel keeps the driver's code
from then on, so a bad candidate costs one run.

## 2. Where and when a kernel is searched (cuda/hw/sxrun.h)

At the kernel's first launch outside a graph capture (nwc's first step is eager, its second is captured): the
launch's arguments are the inputs, nothing has to be made up.

1. Every 8-byte word of the parameters (sizes from the entry's PTX) that `cuMemGetAddressRange` knows is an allocation
   the kernel may touch (nwc: its arena). Each is hashed in 16 KB chunks on the device (a small PTX kernel, about the
   memory's bandwidth: 15 ms for 6 GB).
2. The program's launch is run with the driver's code and timed; under `auto`, shorter than `MCUDA_SUPER_MIN`: done,
   the driver's. The chunks are hashed again: those that changed are what the kernel writes (the output). They are
   copied to the host: the program's state after its launch (S1).
3. Where the output's chunks were all zero before (a sum of atomics into a cleared buffer), a run starts by clearing
   them; elsewhere a run starts from S1 (a kernel that reads what it writes then reads S1: the same function of the
   same bytes for every candidate). The driver's code is run again from that start: the words two runs disagree on
   (atomics' order) are marked.
4. Our baseline is compared with the driver's answer (as floats within 1e-3 where the words differ), run a second
   time to mark its own disagreeing words, and kept as the reference: every candidate must give its bytes, word for
   word; where any two runs of the same code disagreed, every word is compared as a float within 1e-3 (2e-2 for
   the marked ones).
5. Each candidate: `cuModuleLoadData`, one run from the start compared with the reference, then the least of
   `MCUDA_SUPER_REPS` timed launches (events; the start restored before each where it is a cleared sum).
6. At the end the output gets S1 back: the program sees only its own launch. The fastest of the three is loaded
   in place of the driver's module; under `auto` ours has to be 2% faster than the driver's to be taken.

Kernels with `__constant__` copies or device globals (`J.nkc`, `J.nkg`), copies made by MCUDA_SPEC, and devices
other than sm_120 are not searched.

## 3. The search (sass/px_super.c)

1. **Switches** (the coarse moves: software pipelining depth, load placement, unrolling): the kernel is compiled under
   each of 16 settings of px's switches - the list scheduler on or off (`PX_SCHEDV`), how many loads it looks ahead
   (`PX_LS_K`), the global / shared latency it plans for (`PX_LS_LATG`), its register margin (`PX_LS_SOFT`,
   `PX_LS_MARGIN`, `PX_LS_NOOCC`), `cl_unroll4` off or interleaved, the load-hoisting window or none, FMA-pipe copies,
   region spilling - set for one compile through `px_env_set` (px_parse.c: ahead of the environment, under mcuda's
   compile lock). A setting whose code is the same as one timed already (hash of the words) is not timed again.
   Those that were faster by 1% are tried together.
2. **Order** (fine moves): from the fastest so far, simulated annealing over the order of instructions within
   basic blocks. A move takes 1-3 instructions each to a random place within its legal window: it crosses nothing
   it depends on - registers by `sass_roles` (R, UR, P, UP, widths), memory by space (global, shared, local; loads
   pass loads, a store passes nothing of its space; LDGSTS is a global load and a shared store; strong / volatile /
   system-scope accesses and clocks are fences), and nothing crosses a branch, a barrier, a fence, a collective
   wrap, or an instruction with its own scoreboard bits or roles not known. Blocks are costed apart: sched.c's
   control bits for the block (the stalls the order needs), then a one-warp simulation in which a load's result comes
   after its latency (global 300, shared 30, MUFU / S2R / SHFL 24, conversions 14 cycles). The move is taken by
   Metropolis on the block's relative change (temperature 1e-3 down to 1/150 of that); each block keeps its best
   order. Reported costs weigh each block by 16^loop depth against the pipes' bound for the warps of a scheduler
   (16 cycles a 16x8 product, one an instruction; warps from the registers and the block size).
3. **Control bits** for each annealed order: sched.c's bits, then (a) operand reuse flags on consecutive HMMAs of
   one shape that read the same A or B fragment in the same slot (where the first does not write it and nothing
   branches to the second), (b) the same and the yield bit cleared. Only where the stall is 1 to 11: bit 109 set with
   stall 12-15 is no encoding (the first try of (b) without that check killed the context: 719).
4. A last word between the fastest candidate and the baseline, each timed three more times; the candidate is kept
   if 1% faster.

What is correct by construction and what is tested:

- The order moves are legal by the dependence rules above, and the control bits of every candidate are sched.c's
  for its order: no stall is lowered, no barrier or wait removed. Clearing the yield bit only where the stall allows
  it is a rule of the encoding (docs/sass-sm120.md 4).
- Reuse flags are set where sched.c sets none: correct only as far as the check of results shows (docs/sass-sm120.md:
  setting one where ptxas had none gave wrong results 3 times in 48). Every candidate, these included, is run and
  compared before it is timed.
- The switches give px's own code under its own options: as correct as px with them (`PX_SCHEDS2R` is left out: a
  known wrong result in nwc's act_quant test).
- The comparison is bitwise for deterministic outputs; outputs that differ between two runs of the same code
  (float atomics) are compared within 1e-3 relative, every word.

## 4. Results

RTX 5060 Ti (the desk machine's GPU 0, shared with other jobs), nwc wf/opt2 (block-scaled weight gradient), ultra 128^3,
`NWC_GEMM=bf16 NWC_ACT=mx4 NWC_ACT_SR=1`, tuned schedules from nwc's cache, `MCUDA_SASS=auto MCUDA_SUPER_MIN=300
MCUDA_SUPER_SECS=2`: the 80 kernels whose first launch took 300 us or more, searched in the first step (about 8
minutes for them all; the decisions are then read from the cache). Times are each kernel's least of 10 launches in
the search, summed over the kernels of a kind, us:

| kernels (count) | ptxas | own (round 4 + the shuffle fix) | own + super | auto (the best of the three) |
|---|---|---|---|---|
| mxf4 conv forward / data grad (19) | 14729 | 15709 | 15053 | 14630 |
| mxf4 block-scaled weight grad (10) | 7074 | 8899 | 8278 | 7074 |
| bf16 conv (3) | 2156 | 2409 | 2347 | 2123 |
| bf16 conv weight grad (3) | 1767 | 2078 | 1969 | 1767 |
| producer-quantising stores / epilogues (25) | 24669 | 36516 | 31199 | 24669 |
| maps and reductions (20) | 25351 | 25603 | 25285 | 25270 |
| all 80 | 75746 | 91214 | 84131 | 75532 |

The search takes 4-15% off our own code on every kind (the quantising kernels most: 36.5 -> 31.2 ms, mostly
`PX_LDHOISTW=256`), but it beats ptxas on few kernels (14 of 80, by 1-5%: some forward convs, a bf16 conv, maps);
where ours is 1.3-2x behind (the quantisers, k377 2008 / 4142 / 2938 us) no order or switch closes it. auto keeps
ptxas there and so is never worse than the default, by construction of the choice.

The whole step (ultra train, 20 steps, median and mean of steps 5-20 as ultra's example prints them, three runs of
each taking turns, decisions cached): default (ptxas) 107.33 / 107.54 / 107.60 ms, `MCUDA_SASS=auto` 107.39 / 107.35 /
107.59 ms - the same within the noise (the 0.2 ms the kernels gain is 0.2% of the step), the losses identical. The
target, ultra's own 99 ms, is not reached by this: on the kernels that decide the step our code is the slower one, and
the search's moves (order within blocks, px's switches, reuse and yield bits) take back a third to two thirds of that
gap, not all of it.

convbench -g 128 64 (`NWC_TUNE=0`, the same three ways), us: mxf4 forward 4252 / 6858 / 6021 (k7); its data
gradient 4091 / 5921 / 5507; block-scaled wgrad 1911 / 2444 / 2215; wgq 3196 / 5940 / 4448; a map 1335 / 1381 /
1281 (super taken).

## 5. Found on the way: shuffles with a mask in a register (px_isel.c)

The search's first runs on nwc's mxf4 forward conv (convbench -g 128 64) showed our code 1.8x ptxas's, and no order
or switch closing it. The difference was not the products: ptxas's main stretch is one block of ~3000 instructions
in which the next tile's quantisation (LOP3, F2FP, FSETP and 140 SHFL) is spread among the 432 OMMAs; ours stopped at
every shuffle, wrapped in WARPSYNC.COLLECTIVE / ENDCOLLECTIVE (a branch, a block of its own), because mcc writes the
mask as `mov.b32 %r, -1` and px left only an immediate all-ones mask bare. A register written once, by a mov of all
ones, is now taken as that immediate (reg_allones, PX_NOONESMASK to turn it off): the kernel 6611 -> 6114
instructions, 252 -> 196 registers, 7980 -> 6857 us (ptxas 4252). The rest of the gap there is px's: the
stretch's other branches (BSSY / BSYNC of the quantiser's if-converted arms) still cut it into blocks no reorder
crosses.

## 6. Not done

- Register renaming (bank-aware) and instruction substitution (IMAD / IADD3 / LEA, predication vs branch) as moves.
- A cost model fitted to the device: the static model does not predict the timed order (annealing that lowers the
  model's cost by 5% changes the time by 0-10%, either way); the timing decides.
- sm_89 / sm_86: the search runs on sm_120 only (sx_prepare); the pieces (px's switches, sched.c's sm_8x tables)
  are there.
- Moves across px's blocks (BSSY / BSYNC of if-converted arms cut the quantisers' long stretches; ptxas's code is
  one block there), which is where the remaining gap to ptxas is.
- The fp8 (`NWC_ACT=fp8`) and ufsm_tiny runs: the harness is the same, not measured here.
