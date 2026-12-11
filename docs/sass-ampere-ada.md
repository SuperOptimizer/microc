# Our own SASS for Ampere (sm_80, sm_86) and Ada (sm_89)

`sass/` writes the code of a kernel itself for sm_120 (docs/sass-sm120.md). The same code generator writes it for
Ampere and Ada: px (isel, register allocation, scheduling) is shared, and what differs per machine is data: the
instruction table (`sasstab.c` / `sasstab89.c`), the scheduler's table (`schedtab.c` / `schedtab89.c`), the ABI
(where bank 0 has what), and a translation of the few instructions sm_120 has and these machines do not
(`px_sm8x.c`). `sass_set_sm(sm)` (sass.h) selects the machine; the run time takes it from the device
(`cuda/hw/sass.c`: compute capability 8.0, 8.6, 8.7, 8.9, 12.x; anything else is refused by name). sm_120's output is
unchanged: its tables are the defaults, and the nwc kernels compiled before and after are byte-identical.

## 1. One instruction table for sm_80, sm_86 and sm_89

Everything below was measured with CUDA 13.3's ptxas and nvdisasm, no GPU involved.

The corpus: nwc's kernel cache (840 PTX files written for sm_120a, retargeted), microc's tests/cuda/*.ptx and
sass/exp/px/*.ptx, each compiled by ptxas for sm_80, sm_86 and sm_89 (`corpus.py` with SASS_ARCH, PTXAS_FLAGS),
plus probe modules for forms the corpus lacks (HMMA with f16 operands, ATOMS.CAST.SPIN, bar.warp.sync, HFMA2 /
HMUL2, MEMBAR.SC, REDUX, sm_89's fp8 QMMA): 2,021,631 distinct instruction words, 16.4 million instructions.
- Uniform-register operands (`FFMA R, R, UR, R`, `IMAD R, R, UR, RZ`, ...) are rare in ptxas's code; px uses them
  freely. They are made: every register form (opcode 0x2xx) of the corpus with its b operand a uniform register
  is opcode 0xcxx with bit 91 set, with its c operand one 0xexx (b moved to bits 64..71) - found on IMAD from
  ptxas, checked on every word by nvdisasm, 1,334 words that it reads (`gen/synur.py`).

- nvdisasm -b SM80 and -b SM86 print the same text for all 575K words the two corpora have in common
  (**confirmed**); SM86 and SM89 differ only in F2FP's spelling (SM89: `F2FP.BF16.F32.PACK_AB`, SM86:
  `F2FP.BF16.PACK_AB`). The three are one encoding, derived once with nvdisasm -b SM89 as the oracle
  (`SASS_NVD_ARCH=SM89 python3 gen/draft.py RAWDB sm89.hints sm89.def`), the sm_89 spellings throughout.
- The deriver needed a few hints (`sm89.hints`, end of file): IMAD with an immediate is one class per value of
  bit 74 with a base word whose immediate has all bits set (the deriver had split the opcode on the immediate's
  bits); IMAD's `.MOV` aliases; ISETP.EX's carry-in predicate (a field: the corpus had one value per class); LDC's
  index register RZ, printed as nothing.
- Global and generic memory instructions (LD, LDG, ST, STG, ATOM, ATOMG, RED, LDGSTS) name the uniform register
  pair of the memory descriptor (ptxas: `ULDC.64 UR4, c[0x0][0x118]`) in six bits (32 or 64), which nvdisasm does
  not print in the plain form. `gen/sm89fix.py` merges the deriver's per-register classes into one with a
  uniform-register field and prints it as sm_120 does, `desc[UR4][R2.64]` (our spelling; nvdisasm's `[R2.64]`).
- `SASS_SM=89 sasstool check` on the corpus: 0 opaque words, 0 stray bits, 0 re-encode differences; the text
  differs from nvdisasm's only by that `desc[URn]` (205,967 distinct words, all of the memory classes).
  335 classes.

## 2. The scheduler's table

`SASS_SM=N sasstool lat` over ptxas's executables (781 cubins per machine, 3.4 million instructions) for
N = 80, 86, 89, then `gen/tabmax.py` makes one table that suffices on each: per pair of instruction keys the
largest of the three machines' smallest gaps, per key the largest full latency. The three tables agree on 72%
of the pairs that two have in common (sm_86 / sm_89: 99%); the rest is the sampling of a minimum, not a
difference of machine. What ptxas does on these machines and the scheduler takes from the table: ULDC is fixed
latency (no barrier, unlike sm_120's LDCU); HMMA has none either; LDG, S2R, MUFU, SHFL, DFMA get write barriers,
STG / STS / RED read barriers.
- The conversion unit (opcodes 0x300..0x31f: FLO, BREV, POPC, F2F, F2I, I2F, FRND, MUFU) is variable latency
  here: ptxas gives `F2F.F16.F32` a write barrier, yet in the corpus its readers come so late that the barrier
  was seen less than once in 50, and the table called it countable. Counted with a stall, h16rt read the result
  of the conversion before (sm_86, **confirmed**). `tabmax.py` marks the whole range as written behind a barrier.

The scheduler's rules are sm_120's: what the table counts gets stall counts, everything else drains (stall 0 with
yield, wait on its barriers). On the RTX 3070 (sm_86) every microc GPU test and nwc's tests pass so
and on the L40S (sm_89) (**confirmed** on the devices, not by documentation).

## 3. ABI and cubin

From ptxas's output for sm_86 (**confirmed**):

| | sm_120 | sm_80 / 86 / 89 |
|---|---|---|
| stack pointer | `LDC R1, c[0x0][0x37c]` | `MOV R1, c[0x0][0x28]` |
| kernel parameters | from c[0x0][0x380] | from c[0x0][0x160] |
| ntid / nctaid | | c[0x0][0x0..0x8] / c[0x0][0xc..0x14] |
| memory descriptor | `LDCU.64 UR4, c[0x0][0x358]` | `ULDC.64 UR4, c[0x0][0x118]` |
| shared window | | 64-bit base c[0x0][0x18] (generic = base + offset) |
| local window | | c[0x0][0x20] |
| dynamic shared size | | c[0x0][0x2c] |
| const bank 3 base | | c[0x0][0x50] |
| shared variables | from 0x400 (reserved), SR_CgaCtaId | from 0 |
| e_flags | 0x6007802 (sm_120a) | 0x06000004 \| sm << 8 |

The cubin of sm_8x has no `.nv.compat`, no reserved shared section or symbols; `.nv.info.k` has attribute 0x35
(SW2861232_WAR) where sm_120's has 0x36 / 0x6b, MERCURY_ISA_VERSION 0, no 0x50 / 0x4a (px_elf.c).

## 4. What sm_120 has and sm_8x does not (px_sm8x.c)

px selects with sm_120's instructions and allocates registers so; the final text of each instruction is then
translated (P6 is kept from the allocator as the scratch predicate on these machines):

| sm_120 | sm_80 / 86 / 89 |
|---|---|
| IADD / IADD.X | IADD3 / IADD3.X with RZ |
| IADD.64 | IADD3 + IADD3.X through P6 |
| ISETP.cc.S64 / .U64 | ISETP.cc.U32 into P6, then ISETP.cc.EX on the upper halves |
| MOV.64, SEL.64 | the halves |
| VIMNMX | IMNMX |
| LDCU | ULDC |
| BSSY / BSYNC .RECONVERGENT | BSSY / BSYNC |
| REDG | RED |
| IMAD R, RZ, R, R | IMAD.MOV (the same bits, nvdisasm's name) |
| WARPSYNC.ALL | WARPSYNC 0xffffffff (a NOP, as ptxas has for bar.warp.sync -1, let an amax over shared memory read a neighbour's value before it was written: the BAR.SYNC behind it comes with the warp diverged) |
| CGAERRBAR | NOP (no clusters) |
| UR79 (the warp reduction's scratch) | UR10 (UR0..UR62 here; UR10 only SYNCS names, from sm_90) |
| QMMA.16832.F32.Ex.Ey d, a, b, c | the same with a.ROW, b.COL (sm_89 only; mma.sync m16n8k32 e4m3/e5m2) |
| WARPSYNC.COLLECTIVE Rm, L ... ENDCOLLECTIVE | WARPSYNC Rm ... NOP (ptxas -O0's: no collectives) |
| ATOMS.CAST.SPIN P, [a], c, n | ATOMS.CAST.SPIN n, [a], c, n + ISETP.EQ.U32 P, n, 1 |
| LEPC (vprintf's return address) | LEPC + IADD3 / IADD3.X |
| LDC R, c[b][0x0] | LDC R, c[b][RZ] |

The call of the driver's vprintf is written as `.word128` words (LEPC, CALL.ABS); px_asm keeps them raw even where
the table has a class (sm_89's has CALL.ABS), so that px_elf finds the call and writes vprintf's relocation - with
a class it did not, and printf jumped to 0.

isel itself (`SASS_SM8X`): the ABI above; plain mma.sync m16n8k32 with e4m3 / e5m2 operands (QMMA, sm_89 and
sm_120); no clusters (%cluster_ctarank and shared::cluster are refused);
cvta to and from shared through the window.

## 5. Coverage

All with MCUDA_SASS=own, on the devices:

- microc's GPU tests (tests/x64cuda.sh GPU=1): 63 of 63 on sm_86 (RTX 3070, driver 580), on sm_89 (L40S) and on
  sm_120 (RTX 5060 Ti), as with the driver's compiler.
- nwc's tests (`nwc test`, branch wf/archs, which writes sm_86 / sm_89 PTX): 50 of 50 on sm_86 and on sm_89.
  Before the fixes of section 4 five failed on sm_86 (act_quant, conv_direct, conv_fuse, jit_big_gpu,
  sched_variants), all from one amax reduction over shared memory (WARPSYNC.ALL as a NOP).
- nwc's sm_89 kernel cache (184 PTX files) through `SASS_SM=89 pxtool elf`: all but one, which calls a library
  function (tanhf) that the run time links.
- What px does not select on these machines falls back to the driver's compiler, as on sm_120; sm_120a-only
  instructions (OMMA, block-scaled QMMA, E2M1 conversions) are refused by px_asm with the sm_8x table.
- sm_87 (Orin) takes sm_86's tables, untested. sm_80 (A100) was not run: its words are sm_86's (section 1).

## 6. Performance

nwc examples/convbench 64 128 (C = 16, 32, 64; fwd, dgrad, wgrad), NWC_GEMM=bf16 NWC_PROFILE=min, smallest wall
time of 10 steps, ptxas (MCUDA_SASS=driver) against own; ptxas time / own time, above 1 is own faster.
On this nwc branch both machines run the convolution as one GEMM kernel (`gemm 16x262144x432`) at 0.02 - 0.2
TFLOP/s, so these numbers compare the code of that kernel, not a tuned conv.

| | geomean | min | max |
|---|---|---|---|
| sm_86, RTX 3070 | 1.015 | 0.95 (P64 C32 dgrad) | 1.13 (P64 C32 fwd) |
| sm_89, L40S, NWC_ACT=fp8 | 0.985 | 0.79 (P64 C64 fwd, dgrad) | 1.14 (P128 C32 dgrad) |

sm_86, per case (P C kernel: ratio): 64 16 fwd 1.06, dgrad 1.09, wgrad 1.03; 64 32 fwd 1.13, dgrad 0.95, wgrad 1.00;
64 64 fwd 1.02, dgrad 1.02, wgrad 1.00; 128 16 fwd 1.01, dgrad 0.97, wgrad 1.00; 128 32 fwd 0.99, dgrad 0.99,
wgrad 1.00; 128 64 fwd 1.02, dgrad 1.00, wgrad 1.00. A second run (one build earlier) had 0.87 - 1.51 for the
small cases: the noise of a shared pod is +-10% there.

sm_89, per case: 64 16 fwd 1.05, dgrad 0.85, wgrad 0.96; 64 32 fwd 0.95, dgrad 1.02, wgrad 0.89; 64 64 fwd 0.79,
dgrad 0.79, wgrad 0.90; 128 16 fwd 0.99, dgrad 1.04, wgrad 1.09; 128 32 fwd 1.09, dgrad 1.14, wgrad 1.09;
128 64 fwd 1.13, dgrad 1.13, wgrad 0.96. The scheduler's table has no fp8 QMMA pairs (it drains), and nwc's
profile for P64 C16 fwd has the GEMM at 41 ms (ptxas) against 78 ms (own) per run.

## 7. Own SASS on the devices (12-10)

Until 12-10 mcuda never used it: job_own / pre_own took compute capability 12 and 10 only, so nwc's NWC_SASS=own ran
ptxas on these GPUs. With them taken (own_arch, mod.c) nwc's GPU suite failed 14 to 17 of 119 tests a mode on an RTX
4070 Ti (sm_89) and an RTX A4000 (sm_86), all from the scheduler's table:
- pairs that read nothing: roles.c took IMAD.WIDE R, R, R, c[..]'s b (bit 64, 32 bits) as a 64-bit addend and HMMA's
  b as four registers; ptxas's "gaps" of 1 and 2 to the registers after them were in the table as reads, and the
  scheduler's fallback (the smallest gap over a reader's class or mnemonic) gave every IMAD.WIDE's addend 1 cycle
  (MOV R29, UR19 right before IMAD.WIDE R30, R33, 0x2, R28: the old R29, an illegal address). roles.c is fixed for
  every machine; gen/tab89pure.py drops such pairs from a table (sm_8x 185, sm_120 91).
- fixed-latency arithmetic left uncounted by tabmax.py's merge (FFMA, IMAD, ISETP, LEA, SHF ...: ptxas spreads their
  readers out here, so their smallest gaps were 18 to 250): each drained behind a stall of 15. tab89pure.py counts the
  108 keys sm_120's table counts with sm_120's latency (the same 4-cycle pipes).
- RED (sm_8x's REDG) unknown to roles.c: its 64-bit data one register.
Also: HMMA.SP (sm_120's class; ptxas -arch sm_86 writes the same words), ISETP.S64 with a uniform operand, and a
driver before CUDA 13 (a 550 driver faults on cuModuleLoadData of 13's ELF header: px_elf_abi7 writes 12's).
Since then: microc's GPU tests 72/72 and nwc's suite 116 of 119 in def / fp8 / mx4 / graphopt (3: sm_100a / sm_120a
only) on both, own SASS the default as on sm_120.

## 8. sm_86's own table (12-11)

tabmax.py's merge kept the largest of three machines' distances: 49 counted keys came out above sm_120's full latency
(LEA 12 against 5, FSEL 13 against 6, IMAD.HI 14 against 5) on the same 4-cycle pipes, and 3181 read pairs sm_120's
table has were missing (each such pair waits the producer's full latency, or 15). gen/tab89cap.py caps those keys and
their read pairs at sm_120's and adds the pairs; the result is schedtab86.c (sm_80 / sm_86 / sm_87). sm_89 keeps
schedtab89.c until an Ada GPU has run nwc's suite with it. On the RTX A4000: microc's GPU tests 72 of 72, nwc's suite 116
of 119 in def / fp8 / mx4 / graphopt; winding infer bf16 1703 -> 1562 ms (ptxas 1243), fp8 2459 -> 2222 ms. Checked
before landing: pxtool's cubins of nwc's dconv kernel for sm_89 and sm_120 are byte-identical to microc main's (only
sm_86's differ), so the desk gate (sm_120, CPU) runs the same code as main's.
