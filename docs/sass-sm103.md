# Our own SASS for sm_100 / sm_103 (Blackwell datacenter: B200, B300)

Stage 1, as docs/sass-sm120.md section 1 for sm_120: read and write what ptxas produces for sm_103a, bit for bit. Measured
with CUDA 13.3's ptxas and nvdisasm (`-b SM103a`), no GPU involved.

## 1. The instruction table (`sm103.def`, `sasstab103.c`)

Corpus: nwc's kernel cache and the emulator runs of nwc's tests (PTX written for sm_120a or sm_103a, retargeted to
`.target sm_103a`), microc's tests/cuda and sass/exp/px PTX, and the tcgen05 / TMA / mbarrier probes of tests/tc5
(every kind of tc5.cu and tma.cu, tmap.cu, tmp.cu in cluster shapes 1x1, 2x1, 1x2, 2x2): 2,721 PTX files, of which
ptxas takes 2,295 (the rest use sm_120a's block-scaled mma.sync, which sm_103a does not have). 22,356 code sections,
20,102,920 instructions, 2,775,239 distinct words, 117 mnemonics, 211 opcodes.

    SASS_ARCH=sm_103a python3 sass/corpus.py WORK SRC...
    SASS_NVD_ARCH=SM103a python3 sass/gen/draft.py WORK/rawdb.pkl sass/sm103.hints sass/sm103.def
    python3 sass/gen/mktab.py sass/sm103.def sass/sasstab103.c sass103
    SASS_SM=103 sass/sasstool check WORK/rawdb.txt 1

sm_120's table on this corpus: 1,018,276 of the distinct words have no class and 108,733 print differently, so sm_103
has a table of its own (260 classes), derived like sm_89's (**confirmed**):

- `sasstool check` (SASS_SM=103): 0 opaque words, 0 stray bits, 0 re-encode differences, 0 text differences against
  nvdisasm, over all 2,775,239 distinct words.
- `sasstool rt` (SASS_SM=103) over the 2,295 cubins: every file rewritten byte for byte, except one whose sections
  overlap (a cubin given whole, not one of ptxas's).
- The hints (`sm103.hints`) are sm_120's plus sm_89's two corrections, which the deriver needs here too: IMAD with an
  immediate is one class per value of bit 74 (not one per bit of the immediate), and ISETP.EX's carry-in predicate is a
  field.

`sass_set_sm(100..109)` selects the table (sass.c); the run time takes `sasstab103.c` through `cuda/hw/sx_sasstab103.c`.

Added by hand (2026-12-09): sm_120's HMMA classes (.1688 / .16816 with f16 sums, and the sparse HMMA.SP of
mma.sp::ordered_metadata), which the corpus lacked; ptxas writes the same bits for sm_103a (a probe of every mma.sync /
mma.sp form, decoded with sm_120's classes, prints as nvdisasm does), and sm_103 marks A's reuse as on its other HMMAs.
Bit 125 of HMMA.SP (the metadata's reuse, which nvdisasm does not print) is left to 0. The corpus check above is
unchanged (0 opaque, 0 stray, 0 re-encode differences).

## 1a. The scheduler's table (`schedtab103.c`)

`SASS_SM=103 sasstool lat` over the same 2,294 cubins: 1,061 keys, 49,525 pairs (sm_120's: from 781 cubins). `ss_tab(100..109)`
selects it (sched.c keeps what it worked out from each of the three tables); compiler and run time take it through
`src/sx_schedtab103.c` and `cuda/hw/sx_schedtab103.c` (and `src/sx_sasstab103.c`, which the compiler needs since sass.c
names sm_103's tables).

## 2. What sm_103 has that sm_120 does not (the forms ptxas uses for nwc's tcgen05 kernels and the probes)

| PTX | SASS |
|---|---|
| tcgen05.alloc / dealloc / relinquish_alloc_permit | UTCATOMSWS.FIND_AND_SET.ALIGN, UTCATOMSWS.AND, ... |
| tcgen05.mma kind::f16 / tf32 | UTCHMMA gdesc[UR], gdesc[UR], tmem[UR], tmem[UR], idesc[UR], UP |
| tcgen05.mma kind::f8f6f4, mxf8f6f4, mxf4, mxf4nvf4 | UTCQMMA (block-scaled: with the scale tmem operands) |
| tcgen05.commit | UTCBAR [UR], URZ |
| tcgen05.cp | UTCCP.T.S.4x32dp128bit |
| tcgen05.ld / wait::ld | LDTM.x32 / DEPBAR.LE |
| cp.async.bulk.tensor (load / store) | UTMALDG.nD / UTMASTG.nD, UTMACMDFLUSH |
| cp.async.bulk | UBLKCP.S.G / UBLKCP.G.S |
| mbarrier.arrive.expect_tx, complete_tx | SYNCS.ARRIVE.TRANS64(.RED.A0TR, .A1T0) |
| mbarrier.try_wait.parity | SYNCS.PHASECHK.TRANS64.TRYWAIT |
| fence.proxy.async | FENCE.VIEW.ASYNC.S |
| barrier.cluster | UCGABAR_ARV / UCGABAR_WAIT |
| (single-thread issue) | ELECT, R2UR / R2UR.BROADCAST |

## 3. Next

Stage 2 and 3 for sm_103: the ABI (bank 0
layout, compared with sm_120's), px's selection of the statements above, and `mcuda` taking compute capability 10.x
(cuda/hw/sass.c), measured against ptxas on the B300, with every refusal logged.
