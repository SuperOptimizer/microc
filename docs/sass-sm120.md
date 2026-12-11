# SASS for sm_120 / sm_120a: encoding, cubin container, and what is not yet known

Stage 1 of a replacement for `ptxas`: read and write what ptxas produces,
bit for bit, and say exactly which parts are understood. Code is in `sass/`.
Everything below was measured with the CUDA 13.3 toolkit (`ptxas`,
`nvdisasm`, `nvcc`), no GPU involved.

Each statement carries one of three labels:

- **confirmed**: checked against ptxas output or nvdisasm behaviour on this machine;
- **inferred**: consistent with everything observed, but the meaning comes from
  literature on older architectures or from names, not from a test of ours;
- **unknown**: carried as bytes.

A round trip proves encoding fidelity. It does not prove that the
scheduling fields are understood, and section 4 keeps the two apart.

## 1. What is in `sass/`

| file | purpose |
|---|---|
| `cubin.h`, `cubin.c` | ELF64 cubin reader, layout engine, writer; symbol, rela and `.nv.info` record access |
| `sass.h`, `sass.c` | table-driven decode, encode, print of one 128-bit instruction |
| `sm120.def` | the instruction classes, as data (349 classes) |
| `sasstab.c` | C tables generated from `sm120.def` by `gen/mktab.py` |
| `sm120.hints` | the hand-written input of the class deriver (value-dependent aliases) |
| `eiattr.h` | `.nv.info` attribute codes seen, with nvdisasm's names |
| `sasstool.c` | CLI: `rt` (round trip), `dis`, `info`, `check`, `pass`, `live`, `roles` |
| `pass.c`, `roles.c`, `flow.c` | editing a function; registers read and written; data flow (section 4a) |
| `exp/` | device experiments and the libcuda stand-in |
| `corpus.py` | the corpus runner |
| `gen/draft.py` | derives `sm120.def` by probing nvdisasm |
| `gen/nvdoracle.py` | cached, bisecting wrapper around `nvdisasm -b SM120a` |
| `gen/fuzz.py` | random field values per class, compared with nvdisasm |
| `gen/sched.py` | statistics on the scheduling fields over a corpus |
| `gen/xcheck.py` | one-way comparison of our field positions with a denvdis description file |
| `Makefile` | `make` builds `sasstool` with `-std=c89 -pedantic -Wall -Wextra -Werror` |

The C code has no dependencies. Python is used only for generators and
analysis.

### Corpus runner

    make -C sass
    python3 sass/corpus.py WORK  DIR_OR_FILE...

`*.ptx` are compiled with `ptxas -arch=sm_120a -O3`; `*.o` / `*.cubin` are
taken as they are. It prints instructions, distinct words, mnemonics,
opcodes, then the `sasstool rt` totals (files not identical, opaque
instructions, stray bits, re-encode differences) and the `sasstool check`
totals (the same plus text differences against nvdisasm).

### Results (confirmed)

Corpus: 184 cubins from the 190 distinct PTX files of the ufsm build and
`tests/cuda` (ptxas rejects 6, which are negative tests), plus 168 cubins
made by `nvcc -arch=sm_120a -O3 -cubin` from `tests/cuda/*.cu` and the
sass-king sample sources; 345 distinct files.

| | |
|---|---|
| instructions | 9,377,296 |
| distinct 128-bit words | 1,226,438 |
| code sections | 1,360 |
| mnemonics / opcodes | 130 / 253 |
| classes in table / seen | 317 / 316 |
| files not byte-identical after read, re-encode, re-layout, write | 0 of 345 |
| instructions with no class (carried opaque) | 0 |
| instructions with bits outside the class's fields | 0 |
| re-encode differences | 0 |
| text differences against `nvdisasm -b SM120a` | 0 |

Since then the derivation set has grown by the `-O1` cubins and by 94
cubins from the driver's own compiler and linker (what mcudahw loads for
the repo's GPU tests): 485 files, 10,056,864 instructions, 1,361,242
distinct words, 259 opcodes, 329 classes, still 0 opaque, 0 stray, 0
re-encode and 0 text differences. The numbers in this section are the
earlier state, kept because the held-out measurements refer to it.

The tables were derived from this corpus, so the numbers above measure
fidelity, not generalisation. Two measures of the latter:

- **Held out** (not used for derivation): the same PTX at `-O1`, 46 cubins,
  633,664 instructions, 174,496 distinct words. Files identical 46 of 46;
  2 instructions have no class (`HADD2` and `HFMA2` with two half-float
  immediates) and are carried as raw words; 0 stray, 0 re-encode, 0 text
  differences.
- Before the nvcc cubins were added to the derivation set, the tables
  built from ptxas-of-ufsm output alone left 662 of 51,696 nvcc
  instructions without a class (about 40 mnemonics, among them `R2P`, `BREAK`,
  `NANOSLEEP`, `MEMBAR`, `BRXU`, `CCTL`, `ACQBULK`). That is the
  expected miss rate on code of a different kind.
- **Fuzz** (`gen/fuzz.py`, 64 random field assignments per class): 19,840
  words made, 18,413 accepted by nvdisasm, 0 stray, 0 re-encode
  differences, 372 text differences in 31 classes (section 7).

Coverage of the ISA: the description file denvdis extracts from nvdisasm
lists 578 opcodes for sm_120; we have 253 (all of ours occur there). The
other 325 (textures, surfaces, ray tracing, graphics, most 64-bit FP
variants not reached, ...) never appeared.

## 2. Instruction format

One instruction is 128 bits, stored as two little-endian 64-bit words;
bit 0 is the least significant bit of the first. (**confirmed**)

| bits | field | status |
|---|---|---|
| 0..11, 91 | opcode, 13 bits (bit 91 is the top bit) | confirmed |
| 12..14 | guard predicate, 7 = `PT` | confirmed |
| 15 | guard negated | confirmed |
| 16..90, 92..101, 104 | operands and modifiers, per class | confirmed per class |
| 102..103 | `pm_pred` | unknown meaning; 0 in every instruction of the corpus; nvdisasm accepts any value and prints nothing |
| 105..108 | stall count | confirmed, including on the device (section 4) |
| 109 | 1 = do not yield | encoding confirmed; no effect on results on the device; meaning inferred |
| 110..112 | write barrier, 7 = none | confirmed, including on the device |
| 113..115 | read barrier, 7 = none | confirmed, including on the device |
| 116..121 | wait mask over barriers 0..5 | confirmed, including on the device |
| 122..124 | operand reuse flags (when bit 109 = 1) or batch code (when 0) | reuse confirmed (nvdisasm prints `.reuse`); batch inferred |
| 125..127 | nothing | 0 everywhere |

"Guard" for a few classes is a uniform predicate (`@UP0`); the class says
so (`UG`).

### Classes

`sm120.def` describes each class as: opcode, pinned bits, fields, text
template.

    C FFMA_223 0x223 81=0
    F f0 R 64+8          register, bits 64..71
    F f10 E:FMZ 76+1,80+1   enumeration over bits 76 and 80
    T FFMA{f10}... {f1}, {f2}{r0?.reuse}, ...

Field kinds: register, uniform register, predicate, B register, unsigned /
signed / scaled immediates, float32, high half of a double, half float,
bfloat16, pc-relative target, memory offset (signed, optionally scaled),
bit set, enumeration, flag. A field may be made of up to 8 bit ranges.
The template language has conditionals on field values, which is how
nvdisasm's value-dependent spellings are matched (`IMAD.MOV`, `IMAD.SHL`,
`c[0x0][RZ]`, omitted zero offsets).

`sass_decode` gives `SASS_OK`, `SASS_E_UNKNOWN` (no class; the two raw
words are kept and re-emitted) or `SASS_E_STRAY` (a class matches but a bit
no field owns is set). `sass_encode` is the exact inverse for both.

### How the tables were derived

Nothing is copied from NVIDIA's machine description or from denvdis's copy
of it. `gen/draft.py` takes, per opcode, one instruction from the corpus
and asks `nvdisasm -b SM120a -ndf` about variations of it: every single
bit flipped, pairs of bits, whole fields enumerated, zero values, the same
word at two addresses (pc-relative fields). From the changes in the text it
classifies each bit as pinned, numeric (with weight), float, enumeration
member or without effect, groups enumeration bits by an independence test,
and writes the class and its template. Opcodes whose operand shape depends
on a mode bit are split on that bit, recursively.

Consequences worth knowing:

- 1,205 bit pins exist. Some separate real variants. Others pin a bit
  only because the corpus never varied it and the deriver could not model
  the alternative. 435 bits are "always 1, no visible effect in the text".
  A pinned bit that takes another value in new code yields `SASS_E_UNKNOWN`,
  never a wrong decode.
- nvdisasm in raw mode is lenient about bits it does not use, so "nvdisasm
  prints the same" was never taken as "bit unused" unless the corpus also
  had it constant.

### Cross-check against denvdis (confirmed, one-way)

`gen/xcheck.py` compares our register and immediate fields with the
`ENCODING` lines of denvdis's `sm120_1.txt`: 1,074 of 1,077 fields lie
inside a field the description names for the same opcode. The three that
do not are the B-register operand of `BSSY` / `BSYNC` / `BREAK`: ours is
6 bits (16..21), the description says 4 (16..19). The common-field layout
in the table above agrees with the description's names (`Pg`, `pm_pred`,
`req_bit_set`, `src_rel_sb`, `dst_wr_sb`, `opex`).

### Text conventions of nvdisasm (confirmed)

- Floats: `%.20g` below 1e9 in magnitude, `%.20e` otherwise; `-0.0 `,
  `+INF `, `-QNAN `, `+SNAN ` with a trailing blank.
- Negative memory offsets print as `+-0x...`.
- `RZ` is 255; `URZ` is all ones of the field's width.
- Raw mode prints branch targets as `address + 16 + displacement`.
- Raw mode does not print scheduling fields except `.reuse`.
  `sasstool dis` prints them CuAssembler-style: `[B0-----:R-:W2:Y:S04]`.

## 3. The cubin container

An ELF64 little-endian file: `e_type` EXEC, `e_machine` 190, OS ABI 0x41,
ABI version 8, `e_flags` 0x06007802 with the SM number in bits 8..15
(0x78 = 120). Compiling the same PTX for `sm_120` and `sm_120a` gives files
that differ in 4 bytes, none in code (tool-info and attribute bytes).
(**confirmed**, one small kernel)

### Layout rules (confirmed on every file of the corpus)

`cubin_layout` recomputes every offset; the writer does not replay stored
offsets.

1. ELF header, then sections in header order, each at the previous end
   rounded up to its alignment. `NOBITS` sections take no file space.
2. Section header table after the last section, aligned to 8; program
   header table straight after it.
3. Segments: `PT_PHDR` and a first `PT_LOAD` cover the program header
   table; each further `PT_LOAD` covers one run of consecutive allocated
   sections of one protection class (R, RX, RW). The RW segment's file size
   runs to the first `NOBITS` offset and its memory size adds the `NOBITS`
   sizes.
4. Three things are not derived and are carried per section:
   - `pad`: 36 zero bytes before `.strtab` in every file; a further 24 or 40
     before `.symtab` in 7 files. **unknown** why.
   - `alias`: the `.nv.merc.*` copies of data sections (`.nv.merc.nv.constant*`,
     `.nv.merc.nv.global.init`, `.nv.merc.debug_frame` when empty) point at
     the bytes of the section they mirror instead of having their own.
   - `.shstrtab` contents: it holds names of sections that are not present
     (`.symtab_shndx`, `.rel.debug_frame`, `.nv.prototype`, ...), so it is
     kept as bytes.

### Sections

| section | type | content | status |
|---|---|---|---|
| `.text.<fn>` | PROGBITS, AX, align 128 | 16-byte instructions | confirmed |
| `.nv.info` | 0x70000000 | file-level attribute records | record format confirmed |
| `.nv.info.<fn>` | 0x70000000, `sh_info` = text section | per-function attribute records | record format confirmed, payloads partly |
| `.nv.constant0.<fn>` | PROGBITS, A | constant bank 0 image; kernel parameters live at the offset `EIATTR_PARAM_CBANK` gives | confirmed |
| `.nv.constant<n>.*`, `.nv.global`, `.nv.global.init` | PROGBITS / NOBITS | other banks and globals | carried |
| `.nv.shared.reserved.0` | NOBITS | reserved shared memory | carried |
| `.nv.callgraph` | 0x70000001, entries of 8 | (caller symbol, callee or negative code) pairs | layout confirmed, codes inferred |
| `.symtab`, `.strtab`, `.rela.*` | standard | standard ELF64 | confirmed |
| `.debug_frame`, `.rela.debug_frame` | standard | DWARF CFI | carried |
| `.note.nv.tkinfo`, `.note.nv.cuinfo` | NOTE | toolkit strings and version | carried |
| `.nv.compat` | 0x70000086 | 4-byte records | unknown |
| `.nv.capmerc.text.<fn>` | 0x70000016 | "Mercury" form of the function: 16-byte header, then 16/32-byte records, about 0.27 of the text size | **unknown** |
| `.nv.merc.nv.info*` | 0x70000083 | attribute records in the same format; one 32-byte attribute nvdisasm does not name | format confirmed |
| `.nv.merc.symtab`, `.nv.merc.rela.*` | 0x70000085 / 0x70000082 | symbols and relocations for the Mercury form; function sizes and exit offsets differ from `.text` | layout confirmed, meaning unknown |

No `.nv.rel.action` section occurs in this corpus.

### `.nv.info` records (confirmed)

`{u8 format, u8 attribute, u16 value-or-size, payload}`; format 1 no
value, 2 byte value, 3 16-bit value, 4 `size` bytes of payload follow.
24 attribute codes occur; names in `eiattr.h` are the ones nvdisasm prints.
Those a code generator must produce itself:

| code | name | payload |
|---|---|---|
| 0x2f | REGCOUNT | (function symbol, registers used) |
| 0x11, 0x12 | FRAME_SIZE, MIN_STACK_SIZE | (function symbol, bytes) |
| 0x1b | MAXREG_COUNT | 16-bit value |
| 0x17 | KPARAM_INFO | one per parameter: index, offset, size |
| 0x0a, 0x19 | PARAM_CBANK, CBANK_PARAM_SIZE | bank symbol, offset and size of the parameter block |
| 0x1c | EXIT_INSTR_OFFSETS | byte offsets of every `EXIT` |
| 0x28, 0x29 | COOP_GROUP_INSTR_OFFSETS, COOP_GROUP_MASK_REGIDS | offsets of cooperative instructions and their mask registers |
| 0x31 | INT_WARP_WIDE_INSTR_OFFSETS | offsets of warp-wide instructions |
| 0x34 | INDIRECT_BRANCH_TARGETS | jump-table targets of `BRX` |
| 0x4c | NUM_BARRIERS | |
| 0x1e | CRS_STACK_SIZE | call/return stack |
| 0x36, 0x6b | SW_WAR, NVSAL_SW_WAR | workaround flags |
| 0x37, 0x66, 0x5f | CUDA_API_VERSION, LANGUAGE, MERCURY_ISA_VERSION | constants |

The reader and writer handle the record structure for all of them. The
semantics of the payloads beyond what the names say are **inferred**: several of
them are offsets into the code, so any pass that moves instructions must
rewrite them.

## 4. The scheduling fields

### Encoding (confirmed by probing nvdisasm)

Bits 105..109 and 122..124 form one 8-bit value that nvdisasm validates as
a whole:

- bits 105..109 = 0: legal (seen on `NOP` padding and a few branches);
- 1..15: stall 1..15 with bit 109 clear;
- 17..27: stall 1..11 with bit 109 set; 16 and 28..31 are illegal;
- bits 122..124 non-zero with bit 109 set: operand reuse flags, legal only
  on classes that have that many register sources (`MOV R, imm` accepts none);
- bits 122..124 non-zero with bit 109 clear: values 1, 2, 4, 5 are accepted
  on any instruction (stall 1..15), 3, 6, 7 only where they are reuse flags.
  The description file calls this `batch_t` (BATCH_START, BATCH_START_TILE,
  BATCH_END, BARRIER_EXEMPT). **ptxas never emitted one**: all 3.3 million
  yielding instructions of the corpus have 0 there.
- write and read barrier fields accept any value on any instruction.

So stall counts above 11 always come with bit 109 clear. In the corpus,
stall 12..15 occur 446,449 times, all with bit 109 clear.

### Meaning (from literature on Volta to Ampere; the next subsection tests it)

- **stall**: cycles before the same warp may issue its next instruction.
- **bit 109**: clear lets the scheduler switch to another warp after this
  instruction.
- **write barrier n**: the instruction increments scoreboard counter n at
  issue and decrements it when its result is written.
- **read barrier n**: the same, released when the sources have been read.
- **wait mask**: the instruction does not issue until every selected counter is 0.
- **reuse**: the operand's value is kept in the operand cache of that slot
  for the next instruction.


### What the hardware does (confirmed on the device)

Run on an RTX PRO 4000 Blackwell (sm_120), driver 595.112, cubins from the
CUDA 13.2 toolkit loaded with `cuModuleLoadData`; scripts in `sass/exp/`.
The test kernel (`kb.cu`: a loop with float and integer chains, a guarded
instruction, `MUFU`, local-memory stores and loads) has 57 instructions.
`expb.py` changes one scheduling field of one instruction at a time (411
variants), runs each 20 times over a million threads and compares the
output with the unmodified kernel's.

- **Stall counts are real and ptxas's are tight.** The hardware does not
  check register dependencies. Lowering one stall by one gives wrong
  results (usually different on every run) or a fault for 14 of the 57
  instructions; e.g. `ISETP` S13 before `@P0 EXIT` fails at 12, `IADD R1`
  S05 before its reader fails at 4. Lowering every stall by one faults.
  Raising any stall, or all of them to 15, never changed a result (all at
  15: 9% slower).
- **Dependencies are met by the sum of stalls along the path**, not by
  the producer's own stall: on the path `FSETP P0` -> 3 instructions ->
  `@P0 FFMA`, where ptxas has 1+1+4+7 = 13, every redistribution summing to
  13 or more that keeps the other dependencies passed (1,2,4,6; 1,1,5,6;
  2,1,4,6; 1,1,10,1), and 1,1,4,6 and 1,1,4,5 failed. Some sums of 11 and
  12 passed too (1,9,1,1; 1,8,1,1; 1,1,9,1), so the count is a lower bound
  on the real gap and the real gap is sometimes larger; 13 was always
  enough. This agrees with the smallest compare-to-guard sum ptxas uses
  (13) and with its 4 / 5 for arithmetic.
- **`usched` value 0 is not "stall 0".** It was correct wherever any
  smaller-than-needed stall failed, it was correct on every instruction at
  once (25% slower than ptxas's schedule, slower than stall 15 everywhere),
  and it stayed correct with **every barrier and wait mask in the kernel
  removed**, where stall 15 everywhere without barriers fails. It behaves
  as "do not issue the next instruction until this one has completed".
  **inferred** from behaviour; it is the conservative setting when every
  instruction has it. (An earlier reading, "until everything in flight
  has completed", is wrong: section 4c. A result of an earlier
  instruction that was given a stall count can still be on its way when
  the instruction after a draining one issues.)
- **Write barriers are real.** Removing the write barrier from `LDC`,
  `LDG`, `LDL`, `MUFU`, `I2F` gives a fault or wrong results and `S2R`
  hangs, also with stall 15 on the same instruction: these latencies are
  not bounded by 15. (`S2UR` and `LDCU` survived the removal in this
  kernel.)
- **Wait masks are real.** Clearing a wait that guards a pending result
  gives wrong results or a fault. Setting all six wait bits on any
  instruction, or on all, changes nothing, not even the time.
- **Read barriers are real.** Removing the read barrier of an `STL`
  whose source register is overwritten soon after gives wrong results,
  also with stall 15; with `usched` 0 it is correct.
- **Bit 109 (yield)** has no effect on results either way, on one
  instruction or on all, and none on time in this kernel.
- **Reuse flags are real and one-directional.** Clearing them (one or
  all) never changes results or time. Setting one where ptxas had none
  gives wrong results in some places (3 of 48 tried).

So, on Blackwell: more stall, more waits, kept barriers, cleared reuse
flags and either yield setting are safe; the opposite of each is not.
An instruction with `usched` 0 and reuse flags cleared on it and on its
predecessor needs no further analysis.

### What ptxas does (confirmed as statistics, `gen/sched.py`)

The dependency measurements are over the 184 ptxas cubins (9.44 million
instructions, identical files counted each time); the stall and barrier
counts in section 4's encoding notes are over the 345-file corpus.

- **Barrier discipline.** Of 8,938,356 register reads in straight-line
  code, none reads a register whose producer holds a write barrier that
  no instruction in between has waited on. This is the one scheduling
  rule we can state as never violated by ptxas.
- **Who takes a write barrier.** Always: `LDG`, `LD`, `LDL`, `LDCU`,
  `S2R`, `DADD`, `BREV`, `ATOMG`. Almost always: `LDC`, `MUFU` (85%), `F2I`,
  `I2F`, `FRND`, `DFMA`, `DMUL`, `SHFL`, `LDS` (87%). Never: integer and
  single-precision arithmetic, logic, shifts, selects, `MOV`, compares,
  branches, stores, the tensor operations (`HMMA`, `QMMA`, `IMMA`, `OMMA`).
- **Who takes a read barrier.** Stores (`STG` 67%, `STL` 78%, `STS` 90%,
  `ST`), `REDG`, `LDGSTS`, atomics, and a minority of loads.
- **Counters.** Counter 0 is used most, 5 least; 8,341 instructions use the
  same counter for both barriers. 85% of instructions wait on nothing.
- **Fixed stalls.** `BSYNC`, `CALL`, `BRX` always 5; `EXIT`, `RET`,
  `WARPSYNC` 5 (rarely more); `BRA` at least 5 (0 in 1,360 cases);
  `DEPBAR` 4 or more.
- **Smallest sum of stall counts between a producer and its first
  consumer** (no write barrier on the producer; pairs seen thousands of
  times):

  | producer -> consumer | smallest sum |
  |---|---|
  | `FMUL`/`FFMA`/`FADD` -> `FFMA`/`FMUL`/`FADD` | 4 |
  | `FMUL`/`FADD` -> `FSETP`, `LOP3`, `SHFL`, stores | 5 |
  | `IMAD` -> `IMAD`, `FMUL` | 4 |
  | `IMAD` -> `ISETP`, `LOP3`, loads, stores | 5 |
  | `SHF`/`LOP3`/`PRMT` -> `SHF`/`LOP3`/`PRMT`/`F2FP`/`I2FP`/`LEA` | 4 |
  | `SHF`/`LOP3`/`SEL`/`VIMNMX`/`MOV`/`IADD`/`LEA` -> `IADD`, `IMAD`, `ISETP`, stores | 5 |
  | `IADD`/`MOV` -> `LD`, `LDG` (address) | 5 or 6 |
  | `QMMA` -> `STL` | 28 |
  | `ISETP`/`FSETP`/`PLOP3` -> guard of a later instruction, `BRA`, `VOTEU` | 13 |
  | `ISETP`/`FSETP`/`PLOP3` -> predicate operand of `SEL`, `ISETP`, `PLOP3` | 5 |
  | `DSETP` -> guard | 2 |

  The operand roles in this measurement come from the text by a heuristic
  (first non-predicate register is the destination), so entries supported
  by one or two instances are not reliable and were left out.

These are observations of ptxas's output. They bound what ptxas considers
safe; they do not say what the hardware needs.

**`ptxas -O0`** (confirmed on 4 files, 14,600 instructions, sm_120a and
sm_90): every instruction is `[B------:R-:W-:Y:S00]`: stall 0, yield, no
barriers, no waits, no reuse. That is the drain form of section 4, so
ptxas itself relies on it. For sm_86 `-O0` writes another uniform form:
stall 15 and a wait on barriers 0 and 1 on every instruction, `W0` and
`R1` set on loads (`S2R`, `LDC`, ...), `R1` on stores.

## 4a. Stage 2: editing ptxas output

`sass/pass.c` lifts a code section into a list of instructions whose
pc-relative operands are references to other instructions, lets a pass
insert, delete or change instructions, and writes the section back,
repairing every code offset in the file. `sass/exp/shim.c` is a stand-in
for `libcuda.so.1` (`MCUDA_LIBCUDA=`) that runs a pass over every module
mcudahw loads, so the repo's GPU tests (`tests/x64cuda.sh` with `GPU=1`,
52 programs with expected output) check each pass on the device. All
results below are on the RTX PRO 4000 Blackwell.

What has to be repaired when a function changes length (**confirmed**: the
`id` pass gives back all 485 cubins byte for byte, and the passes below
run):

- pc-relative fields (`BRA`, `BSSY`, `CALL.REL`, `WARPSYNC`);
- `.nv.info.<fn>`: `EXIT_INSTR_OFFSETS`, `COOP_GROUP_INSTR_OFFSETS`,
  `INT_WARP_WIDE_INSTR_OFFSETS` (lists of offsets), `ANNOTATIONS`
  ((1, offset) pairs), `UNUSED_LOAD_BYTE_OFFSET` (offset, mask),
  `INDIRECT_BRANCH_TARGETS` (branch, 0, count, targets);
- symbol values and sizes; `r_offset` of relocations into the section,
  addends of relocations that point into it; the address range in
  `.debug_frame`;
- the padding: every code section ends in 8 to 15 `NOP`s (8, then up to a
  multiple of 128 bytes), in all 1,676 sections of the corpus.

Two kinds of offset are kept apart: an offset that names an instruction
(an `EXIT`) moves with that instruction; an offset that is a label (a
symbol, a branch target) goes to whatever was inserted in front of it as
part of its block.

Indirect branches: `BRX` / `BRXU` take their targets from a table of
32-bit code offsets in `.nv.constant2.<fn>` (the same offsets
`INDIRECT_BRANCH_TARGETS` lists) and add them to a base that the
instruction holds as a pc-relative immediate (it names the function's
start). Both are rewritten; a table with a word that is not a listed target,
or with relocations, is refused.

Refused, with the reason said: an attribute not in the list above, a
control instruction with no class, a pc-relative operand that leaves the
section. None of the 485 cubins is refused now.

The driver's own linker output (what `cuLinkComplete` returns, which is
what mcudahw loads) differs from ptxas's files: no Mercury sections, a
`.nv.rel.action` section, constants before code, constants and code in one
segment. The layout engine now records which sections each segment covers
instead of assuming ptxas's arrangement; both kinds round-trip.

| pass | what it does | GPU tests |
|---|---|---|
| `id` | lift, emit | 52 pass, 92 modules edited |
| `drain` | `usched` 0 and no reuse flags on every instruction | 52 pass |
| `nop1` | a `NOP` (stall 1) before every instruction | 52 pass |
| `nopk1` | the same, reuse flags of the instruction before left set | 52 pass |
| `clob` | a `MOV` of junk into a dead register before every instruction, stall 1 | 13 fail |
| `clobd` | the same, the `MOV` and the instruction before it draining | 52 pass (11,684 `MOV`s in the earlier run of 74 modules) |

`clob` against `clobd` shows the write-after-write hazard on the device: a
new write followed one cycle later by ptxas's own write to the same
register can land after it. An inserted instruction therefore drains
(`usched` 0), and so does the one before it, unless latencies are known.
That is the rule the passes use; it costs time and is always correct in
these tests.

### Roles and data flow

`sass/roles.c` gives, for a decoded instruction, the registers it reads and
writes (R, UR, P, UP) with widths. Roles follow the position of a field in
the word (16: destination; 24, 32, 64: sources; 81, 84: destination
predicates), widths follow the mnemonic's modifiers. `sass/flow.c` builds
successors, live registers and registers written on every path.

Evidence:

- `sasstool live` over the corpus (10.0 million instructions, 1,532
  kernels): 1,576 reads of a register that some path has not written
  (0.016%; the ones looked at are a definition and a use under the same
  condition, or `PRMT` filling half a register), 2,308 writes nothing
  reads. Tensor operations, `CALL`, `RET`, `R2P`, `P2R`, `CS2R` and
  instructions with no class are marked unsure (76,648) and treated as
  reading everything.
- `clobd` on the device, above: it depends on the live sets being right, and
  it found one error the static check had not (the addend of `IMAD.HI` is a
  64-bit pair).

Tensor operations are not worked out per shape: every register operand is
read as 4 registers and the result ends no range, which is safe for
liveness and makes the static count of unwritten reads rise to 4,384.

**Registers a kernel may name** (confirmed, `exp/expc.py`): R0 up to
max(`EIATTR_REGCOUNT`, 16) - 3. `REGCOUNT` is two more than ptxas uses. A
kernel with `REGCOUNT` 12 runs when one of its registers is renamed to R13
and stops with "illegal instruction" at R14; with 21 or 22, R20 is
illegal, with 23 it runs. Raising the attribute in the file is enough to
get more: R253 with `REGCOUNT` 256 runs.

### A first pass with a purpose: `promote`

A frame slot that an innermost loop only reads (`LDL x, [R1+c]`) is loaded
once in front of the loop into a register the loop does not touch and that
holds nothing there, and the reloads become `MOV`s. The conditions are
narrow on purpose (single entry by falling in, no call, no other local or
generic memory access in the loop, 32-bit slots, a free register below the
kernel's limit). Over the 184 ufsm cubins it applies to 747 loads in 91
files, but 700 of them are in loops of at most 10 instructions (the retry
loop of an atomic update, which rarely repeats); 47 are in loops of 11 to
1,000 instructions, among them the `conv_bwd_w_f8_k` kernels. The edited
files lift again and `sasstool live` finds no new unwritten read.
On the device it has run on one kernel it changes, `exp/kv.cu` (two
`volatile` locals read in a 13-instruction loop, 16.8 million threads, 200
to 215 times round): results identical to ptxas's code in 30 runs of each
variant, 3.17 ms a launch before, 2.76 ms with the in-loop `MOV`s
draining, 2.60 ms with them at stall 7, 5, 4, 2 or 1
(`SASS_PROMOTE_STALL`). None of the 52 test programs has such a loop, and a
kernel under `-maxrregcount` did not produce one either (ptxas keeps simple
loops free of frame accesses and refuses a cap below 24), so **on real
ufsm kernels it is untested**.

What `sasstool spill` shows about the larger problem: of 17,996 innermost
loops in the ufsm cubins 1,154 touch the frame (13,097 accesses); in 371 of
those that are longer than 10 instructions, 127 have a register that is
free through the loop, 93 more have one that holds a value the loop never
uses, and 151 have neither. Moving a value that idles through a loop to
the frame to make room for one the loop uses needs stores on the way in
and loads on the way out, and loops with several exits need edges split;
that is the next step if `promote` proves worth its while.

Confirmed by these: `WARPSYNC.COLLECTIVE mask, label` falls through, the
region up to `ENDCOLLECTIVE` always runs; `BSSY`'s target is reached from
the `BSYNC`; uniform registers go beyond UR63 (UR79 occurs).

## 4c. A scheduler by rule (`sass/sched.c`): experimental

`ss_schedule` sets every scheduling field of a function from nothing
(pass `resched` over ptxas's code; `ss_schedule_insns`, which the px
front end calls under `PX_SCHED=1`, for our own). The px front end
drains by default.

**Why it matters** (measured, RTX PRO 4000, ufsm `bench_f4conv 256`, all
output hashes identical to ptxas's schedule): with every instruction
draining, the 82 timing lines sum to 2632 ms against 479 ms, 5.5 times
slower; the stem kernel takes 14.2 ms against 2.78. The 25% of section 4
was one small kernel.

**The rule.**

- An instruction is known by a *key*: its class, its mnemonic with all
  modifiers and the shape of its operands (`IMAD_224_0 IMAD R, R, #, RZ`,
  `CS2R_805 CS2R R, SRZ`).
- The table (`schedtab.c`, written by `sasstool lat`) has, for pairs of
  keys, the smallest sum of stall counts ptxas ever left between them
  when nothing in between waited on a barrier or drained. A pair is also
  about which operand of the second instruction meets the register, which
  register of a 64-bit operand or result, and the relation: a read of
  what the first wrote, a second write of it, or a write of what the
  first read.
- *Counted* instructions get a stall count instead of the drain: keys
  that write a register, never have a barrier in the corpus, are no
  control flow or tensor operation, and whose result has at least three
  kinds of reader seen 30 times. A counted instruction gets
  stall 1. Its result is followed until the register is written again or
  control flow comes; draining instructions in between change nothing
  about it (each is taken to add one cycle). When a later instruction
  would issue sooner after it than the table says, stall is added to the
  last counted instruction between the two that has room.
- For a pair the table does not have, and for everything still on its
  way when control flow comes, the gap is the producer's *full latency*
  (the largest gap the table has from its key to a well-sampled reader)
  plus 2. The 2 is an assumption (see below). For a writer behind a
  reader of its register the gap is the table's, 5 at most, and 5 where
  the table has nothing: also an assumption.
- Nothing is done at labels: every branch drains and has waited for what
  was on its way, so control that arrives by a branch finds nothing in
  flight; the counts are made for the path that falls into the label.
- Everything else drains: loads, stores, control flow, atomics. With
  `SASS_SCHED_BAR=1` loads, `S2R`, `MUFU` and conversions (135 keys that
  ptxas gives a write barrier at least every second time and that write
  no memory) get a write barrier and stall 1 instead; what reads or
  writes their register waits on it, every draining instruction waits on
  all that are held, and the six barriers are taken in turn. An
  instruction the tables have no class for drains and waits on all of
  them too (the scheduling bits are at the same place in every
  instruction, so its raw words can be given that).
- No reuse flags, no read barriers.

**What failing tests taught** (each found by bisecting with
`SASS_SCHED_RANGE`):

- A drain does not wait for results of earlier counted instructions
  (11 GPU tests failed when a run of them was simply left to the drain
  behind it): the correction in section 4.
- Write after read is real on the uniform path: `UISETP UP0, UR4` with
  stall 1 followed by `UMOV.64 UR4, 0x8` is wrong; ptxas has 3 there.
- The latency is not a property of the class: `ISETP.GE.U64` is slower
  than the 32-bit compare of the same class (6 against 5 to a predicate
  operand), the upper half of `IMAD.WIDE`'s result is later than the
  lower, and the factors of a multiplication are read earlier than its
  addend. Hence the keys and the operand in a pair.
- The full latency cannot be read off rare readers: `CS2R R, SRZ` is
  followed by stores at 5 often and by an `ISETP` at 7 once; 5 before an
  `IMAD` is wrong (ufsm). Hence the three kinds of reader.
- Nor off common ones alone: `FMUL`'s result is read by `FFMA` at 4 and
  by `LOP3` at 5; our own code has `FMUL` then `LOP3` of a shape ptxas
  never emits, and 4 is wrong (test `loc` under px). Hence the 2.
- With barriers: an instruction without a class (`RPCMOV.32 Rpc.LO, R2`,
  opcode 0x352) kept its wait on barrier 1 while the load it waits for
  had been given barrier 3 (ufsm faulted).

**Results on the device.** `resched` passes the 52 GPU tests in all 92
modules, with and without the scoreboard. Our own code through px with
`PX_SCHED=1` passes the same 52 (82 kernels ours, 10 kept). ufsm `bench_f4conv 256` (cubins of up
to 700 KB; the GPU was shared while these ran, so the times are rough):

| schedule | output hashes equal to ptxas's | sum of the 82 times |
|---|---|---|
| ptxas's | 46 of 46 | 479 ms |
| every instruction drains | 46 of 46 | 2632 ms (5.5x) |
| counted arithmetic, the rest drains | 46 of 46 | 1257 ms (2.6x) |
| the same with barriers on loads | 46 of 46 | 1200 ms (2.5x) |
| the scoreboard (below), control flow draining | 46 of 46 | 686 ms (1.43x) |
| the scoreboard, branches with stall counts | 46 of 46 | 585 ms (1.22x) |
| the same, `BSSY` counted, forward branches closing nothing (the default now) | 46 of 46 | 544 ms (1.14x) |

(The stem kernel: 2.8 ms, 14.2 ms draining, 7.1 ms with counts and
barriers.) The table these two rows use was collected from 5,035 ptxas
cubins, 33.2 million instructions: the 485 of the corpus and the ptxas
cache of the ufsm build on the test machine. It has 2,116 keys, 76,859
pairs, 714 counted keys. With the table of the 485 cubins alone the sums
were 1837 and 1783 ms: the operand shapes of the current ufsm kernels
were not in it often enough to be counted (`FFMA.FTZ R, R, R, R` had two
kinds of well-sampled reader). Two things were added for coverage: a
key that has a barrier at most one time in 20 may be counted (ptxas
gives arithmetic a read barrier now and then), and a shape seen too
seldom is counted like the slowest counted shape of its class and
mnemonic.

(The first four rows are the scheduler as it was, which
`SASS_SCHED_NOBAR` still gives.)

**The scoreboard** (the default; stem kernel 2.83 ms as ptxas ships it,
14.2 draining, 7.4 counted, 3.49 with this). The six barriers are used
as ptxas uses them, by these rules:

- An instruction that is not counted arithmetic and whose class and
  mnemonic ptxas gives a write barrier at least one time in 50 (loads,
  `MUFU`, `S2R`, conversions, `SHFL`, `ATOM`; arithmetic has none ever)
  holds a write barrier for its result. Every reader and second writer
  of the result waits for it.
- It holds a read barrier too if anything later in the straight line
  writes one of its operands, or control flow follows; that writer waits.
  Stores, which have no result, hold only this.
- When all six are held, the oldest is waited for and taken by the same
  instruction (ptxas does the same: 571 instructions of nine ufsm cubins
  wait for the barrier they set).
- A barrier set with stall 1 and waited for by the next instruction gets
  stall 2 (ptxas never has less than 2 between the two, in 60,000 pairs).
- Arithmetic that is not counted for want of sampled readers is counted
  with 15 for every reader the table does not have.
- A matrix product is counted: the stall count ptxas's has at the least
  (8 to 11), the table's gap to each reader, the largest gap seen for a
  reader the table does not have; if the gap does not fit into the stall
  counts between the two the product drains.
- A branch (`BRA`, `BSYNC`, `WARPSYNC`, `ENDCOLLECTIVE`) waits for every
  barrier held, lets every result on its way have its full time, and
  gets ptxas's common smallest stall count (5) instead of the drain.
  Nothing is carried across it.
- `BSSY` is an instruction like another with stall 1; the control flow
  behind it stays 4 cycles away (ptxas: `BSSY` with stall 4 in front of a
  `BRA` 2,976 times in the ufsm cubins and never less), 8 if it is not a
  `BRA` (`WARPSYNC`: 8 at the least).
- A `BRA` forwards closes nothing. The barriers held go with it to its
  target, where the instruction that meets the register waits, and on
  along the line behind it. Of the counted results on their way, each
  gets what the straight line at the target needs: its gap to the first
  instruction there that reads or rewrites the register, less the
  branch's stall and one cycle for every instruction before that one; a
  result nothing there touches before the next control flow (or 40
  instructions) is done with by then. ptxas's branches wait for a barrier
  2 times in 280 in the stem kernel, and a third of its barriers are
  waited for behind a branch. Branches backwards, `BSYNC`, `WARPSYNC`
  and `ENDCOLLECTIVE` close everything as above (ptxas has
  `ENDCOLLECTIVE` wait 4,357 times in 4,512).
- A read pair the table does not have is taken, in this order, from
  the smallest gap of the same producer to another operand shape of the
  reader (same class, mnemonic and operand); of another shape of the
  producer to this reader; of other shapes of both; of the two
  mnemonics with their modifiers in whatever class (the forms with a
  constant or a uniform register). Only then come the producer's
  longest gap and the 15. Matrix products are left out. The time a
  result takes does not go by the operands beside it: `ISETP` against
  the constant 0 in front of a `SEL` got 15 where the table has 5 for
  the form with `RZ`. On the code of our own front end a third of the
  unseen pairs remain (pairs ptxas does not write at all, as `MOV.64`
  into `SEL.64`), the stall counts of the stem kernel sum to 12% less
  and it runs 1% quicker, the other bench 1.4%; ptxas's own code hardly
  has such pairs. `SASS_SCHED_FB=n` stops after n of the four steps,
  `SASS_SCHED_LOG` prints the pairs still unseen.
- A shape whose class and mnemonic were never seen often is counted
  like unsampled arithmetic if no shape of its mnemonic without the
  modifiers has a barrier anywhere (`FSETP.LT` with a constant, which
  ptxas does not write).
- Draining remain: the rarer control flow, arithmetic of
  doubles, instructions with a register the roles do not follow
  (`RPCMOV`, `BMOV`), what the tables do not know. `LDGDEPBAR` and
  `DEPBAR` keep SB0, which nothing else gets.
- What drains and reads a register (`BAR.SYNC` / `BAR.ARV` with the
  barrier in a register) holds a read barrier like a store, for the
  next writer of the register: the register is read late. On the
  device this is right (20 ufsm kernels of our own with it, 330 to
  112 ms on their bench, the sums equal). `SYNCS.PHASECHK` gets a
  write barrier for its predicate, `FENCE.VIEW.ASYNC` and `SYNCS.EXCH`
  one for no register that the next uncounted instruction waits for, as
  ptxas has them; these three were not run (no kernel of ours with
  them is scheduled here).

**What the device taught about barriers** (each a failing test or a
wrong hash of `bench_f4conv`, bisected by module, by instruction range
and by mnemonic; the switches are `SASS_MODS`, `SASS_SCHED_RANGE`,
`SASS_SCHED_ONLY`, `SASS_SCHED_SLOW`, `SASS_SCHED_NOMMA`,
`SASS_SCHED_CTL`):

- *A write barrier on plain arithmetic does not hold its result.* With
  one on every uncounted `ISETP` and `MOV`, 27 of the 52 tests failed.
  Barriers go only where ptxas puts them.
- *A load's guard reads its predicate late.* `LOP3.LUT P` then
  `@P LDS`: ptxas never has less than 13 between them, and 8 (what
  `LOP3`'s arithmetic readers need, plus 2) was wrong. A pair the table
  does not have whose reader is not arithmetic gets 15.
- *A read barrier is needed at any distance.* ptxas has a `SEL` wait for
  the read barrier of an `LDS` 25 instructions and 79 cycles earlier;
  with a look-ahead of 24 instructions a store in a long straight line
  lost its operand.
- *`MUFU.TANH` is not arithmetic.* ptxas gives it a write barrier three
  times in four in one kernel and less than every second time over the
  corpus (it counts where the reader is far); taking its class for
  fixed-latency was wrong.
- *Arithmetic of doubles needs more than its barrier.* ptxas gives
  `DADD`, `DMUL`, `DFMA`, `DSETP`, `F2F.F64`, `F2I` / `I2F` with 64 bits
  and `FRND.F64` a barrier and still lets three or four `NOP`s with
  stall 15 pass before the instruction that waits for it. With the
  barrier and no `NOP`s the sums of doubles were wrong in the sixth
  digit. These drain.
- *A matrix product reads its operands for 8 cycles.* Every arithmetic
  writer ptxas lets follow an `OMMA` on one of its operands has a gap of
  8 or more, apart from a few with less where the product does not read
  the register (the roles take every operand for four registers, so the
  table's smallest is too small here). 6 gave a different output hash on
  every run, 8 the right one. A load may follow at once.
- *`HMMA` to the `HMMA` that adds to it needs 29 cycles*; ptxas puts two
  instructions that do nothing in between.
- *An atomic's predicate comes with its read barrier.*
  `ATOM.E.ADD.F32 P0, RZ, ...` (the addition that says whether it could
  be done) never has a write barrier in ptxas's code, so it was taken
  for arithmetic and its predicate given 15 cycles: the branch on it
  read it too early (probe `rd1`, once the `BSSY` between them no longer
  drained). ptxas gives it a read barrier and has the branch wait for
  that. An instruction with a result whose kind has read barriers often
  and write barriers never holds a read barrier that stands for the
  result.
- *`BSSY` needs 4 cycles before the next `BRA`.* With stall 1 on it and
  a `BRA` behind it one test failed; ptxas gives it 4 there.
- Three errors of the roles showed only now, because a drain had hidden
  them: `LDSM.16.M88.4` writes four registers (its last modifier is the
  count), the scale operands of `OMMA` are more than one register (ptxas
  has an `OMMA` wait for the load of the fourth from the one named), and
  `P2R` / `R2P` with a constant mask name only those predicates (the
  table had a gap of 1 from `ISETP` to `P2R`).
- `OMMA` and `QMMA` have reuse flags of their own for the fifth and
  sixth operands, fields of the class and not the common three bits;
  rescheduling left ptxas's standing. They are cleared.

What still separates this from ptxas (1.14 times its time; the stem
kernel 3.18 ms against 2.83): `BSYNC` and branches backwards close
everything, doubles drain, no reuse flags, the instructions stay in the
order they came in, and stall counts that are the table's smallest plus
the allowances.

**The yield bit** (`SASS_SCHED_YIELD=n`: no yield for stall counts 1
to n; 11 is the default, taken from the first reading of ptxas's code).
Stall counts 12 to 15 without the yield bit do not run (n = 15: the
bench stops). Yielding at every count above 1, 2, 4 or 7 costs nothing
that can be measured on the stem kernel, yielding at every instruction
1.5%. ptxas itself yields at most counts from 3 on and hardly at 1 and
2; what it goes by is not known.

**What a stall count costs** (`SASS_SCHED_XADD=n` or `n,MNEMONIC,...`
adds n to the stall counts already given, to measure with). On the stem
kernel one more cycle on every instruction costs 0.12 ms of 3.18 on
ptxas's code and 0.51 ms of 8.3 on the code of our own front end as it
was that day, and the cost is linear up to 6: our code executed 4.4
times as many instructions, and the time per instruction executed was
16 such cycles against 26. More stall on the branches, `BSSY`, `BSYNC`
or the frame loads alone changed nothing that could be measured. So the
stall counts are a third of the time or less in both, and what
separated our code from ptxas's then was the number of instructions
executed, not their schedule.

**Classes the first tables lacked.** The cubins of the current ufsm
build had 126 instructions in 26 modules without a class (opcode 0x291
`ULEA` / `ULEA.HI.X`, 0x352 and 0x353 `RPCMOV.32`, a form of 0x47f
`OMMA`, 0x8a4 `UIMAD`, 0xc87 `USEL.64`, 0xe24 `IMAD`). The tables were
derived again with nine of those cubins in the corpus: 337 classes,
nothing opaque in the 586 cubins at hand.

A third derivation added what the px front end's test texts made ptxas
write: `BAR_51d` (0x51d, `BAR.SYNC.DEFER_BLOCKING` with the barrier in a
register, with and without a thread count), `UBREV_12be` (after
`membar.sys`), `IMNMX_1c17` (64-bit min / max), `DSETP_1e2a`,
`UFSETP_1253`, two forms of `UIMAD_12a4`, and the `OMMA.SF.SP.168128`
forms of 0x47f, whose six classes became two (`OMMA_47f_0`, `_1`): 339
classes, nothing opaque in 598 cubins. Class names are part of the
scheduler's keys, so `schedtab.c` is written again with every derivation
(2,135 keys, 76,429 pairs, 714 counted).

A fourth added the cluster and mbarrier instructions (eight kernels of
ufsm with `.reqnctapercluster`) and the barrier by register in its
other mode: `BAR_51d` became `BAR_51d_0` (`BAR.SYNC.DEFER_BLOCKING R,
count`) and `BAR_51d_1` (`BAR.ARV R, count`), and new are `FENCE_3c6`
(`FENCE.VIEW.ASYNC.S`, PTX `fence.mbarrier_init.release.cluster`),
`SYNCS_15b2` (`SYNCS.EXCH.64`, mbarrier.init), `SYNCS_19a7`
(`SYNCS.ARRIVE.TRANS64`, with `.RED.A1T0` for the arrive that releases
to the cluster), `SYNCS_15a7` (`SYNCS.PHASECHK.TRANS64.TRYWAIT`),
`STAS_1dbd` (`st.async`), `ST_385` (a store through a 32-bit address
into the cluster's shared memory), `UCGABARARV_19c7` and
`UCGABARWAIT_1dc7` (`barrier.cluster.arrive` / `wait`): 348 classes,
nothing opaque in 520 cubins. `BAR.RED` by register has not been seen.
Three `.nv.info` attributes came with them, which `pass.c` now knows:
0x3d (12 bytes, the cluster's dimensions, no code offsets), 0x38 (a
count, 2 in every kernel seen), 0x39 (records of 16 bytes for the
`SYNCS` instructions, the code offset first), and, from a 16-bit
compare-and-swap, 0x2e (pairs of a code offset - the load and the
`ATOMG.CAS` that stand for it - and a register).

The sparse products without scales (`mma.sp::ordered_metadata` of
bf16 / f16 / tf32, which ptxas writes as `HMMA.SP`, opcode 0x23c with
bit 73 set) had no class. `HMMA_23c_1` was derived by `gen/draft.py`
(opcode 0x23c alone) on a probe cubin with every shape and type of them
and the dense forms, and put in by hand beside the derived classes: the
metadata register at bit 40, its selector two bits at 48, the shape
`.1688` / `.16816` / `.16832` in bits 75 and 78, F32 at 76, BF16 / TF32
at 82. 349 classes; 0 opaque, 0 re-encode and 0 text differences on the
probe. The non-scaled e4m3 / e5m2 ones (`QMMA.SP.16864`) were in the
tables already (`QMMA_27a_100`).

**What this is and is not.** It passes everything here. It rests on the
table being fine enough (three rounds of making the key finer were
needed, the last without the failing place having been found first) and
on the two allowances above. It is not derived from a model of the
pipeline.

## 4b. Our own code in ptxas's container: pass `px`

(Since 2026-11-28 late: `pxpass.c` is only the entry; the work described
here is done by `px_cc.c`, `px_install_texts`, which also sets up the
frame, takes the places of globals and constants from the container and
finds called functions in all link texts. Through it the 52 GPU tests
pass with 69 kernels ours, also with `PX_SCHED=1 SASS_SCHED_BAR=1`. The
table and the counts below are those of the first version.)

The first whole path from PTX to running code that does not use ptxas's
instructions (`sass/pxpass.c`; `SASS_PASS=px` in the shim, or
`sasstool px OUT CUBIN PTX...`). The driver still compiles and links the
PTX; its cubin is the container. For every kernel (`.entry`) that the
front end takes (`px_parse`, `px_isel`, `px_ra`), the text it prints is
assembled (`px_asm`) and replaces ptxas's code:

    LDC R1, c[0x0][0x37c]            the frame pointer
    LDCU.64 UR4, c[0x0][0x358]       if global memory is touched
    ...                              the instructions selected
    BRA to itself                    as ptxas ends every function

Every instruction drains (stall 0, yield, no barriers, no waits, no
reuse). What describes the code is made again, the rest of the container
is ptxas's:

| what | how |
|---|---|
| function symbol size, `.debug_frame` range, padding | as for an edit (section 4a) |
| `EIATTR_REGCOUNT` | registers used + 3, or ptxas's count if larger |
| `EIATTR_EXIT_INSTR_OFFSETS` | our `EXIT`s |
| `EIATTR_COOP_GROUP_INSTR_OFFSETS`, `_MASK_REGIDS` | our `SHFL`, `REDUX`, `MATCH`, `VOTE` (mask ids all ones) |
| `EIATTR_INT_WARP_WIDE_INSTR_OFFSETS` | our `REDUX`, `VOTEU` |
| indirect branch targets, annotations, unused load bytes | dropped |
| relocations that applied to ptxas's code | dropped (the section is left empty) |

The two lists of collective instructions follow what ptxas lists in the
92 driver-linked cubins of the GPU tests (`SHFL`, `REDUX`, `MATCH`, `VOTE`
in the first; `REDUX`, `VOTEU` in the second). Whether the driver reads
them is not known, and none of the kernels taken so far has such an
instruction.

A kernel the front end refuses keeps ptxas's code; the pass writes
`px: NAME: ours, N instructions` or `px: NAME: kept (REASON)` for each
(to stderr, and to the file `SASS_PXLOG` names). `SASS_PX_ONLY` and
`SASS_PX_SKIP` take lists of kernel names.

mcudahw links PTX with `cuLinkAddData_v2` / `cuLinkComplete` and loads
the result with `cuModuleLoadData`, so the shim keeps the texts of every
link and knows the cubin by its address; the run time's cache must be
off (`MCUDA_CACHE=`), a cached cubin has no PTX and is loaded untouched.

**Confirmed on the device** (RTX PRO 4000, 2026-11-28): the 52 GPU tests
pass with 32 kernels running our code (60 kept). With `SASS_PX_EXIT=1`,
which puts an `EXIT` after the prologue of every kernel of ours, every
test that loads one of them fails (17 of 17 at the time, 27 kernels), so
it is our code that produces the results. In the 32 kernels there is no
`BSSY` / `BSYNC`: 368 plain `BRA`s (guarded for conditions, loops
included), 23 `BAR` and 23 `WARPSYNC`. So control flow without
reconvergence points gives right results for kernels whose warps do
nothing together but `bar.sync`. Not tested: `SHFL`, `REDUX`, `VOTE`,
`MATCH` after divergence without `BSSY` / `BSYNC`.

## 4d. A cubin of our own: `px_elf.c`, and what the front end does on the way

This section is written from the header comments of `px_elf.c`,
`px_ra.c` and `px_isel.c`; those files are the
authority where it and they differ.

**The container.** `px_cubin(text, ntext, &out, &olen, log, why)`
(`px_elf.h`) takes the PTX texts of a program (a module and the
libraries it calls), compiles every kernel (`px_compile`, `px_cc.h`) and
writes an ELF64 file of machine 190 with nothing of ptxas's in it. It is
what a ptxas cubin has less what the driver does not ask for (the
Mercury copies, the debug frame):

| Section | Content |
|---|---|
| `.shstrtab` `.strtab` `.symtab` | names and symbols |
| `.note.nv.tkinfo` `.note.nv.cuinfo` | who made it, for which machine |
| `.nv.info` | of each kernel: registers, frame, least stack |
| `.nv.compat` | |
| `.nv.info.<kernel>` | parameters, where its EXITs are, what the warp does together |
| `.nv.callgraph` | |
| `.text.<kernel>` | the instructions, to a multiple of 128 bytes |
| `.nv.shared.<kernel>` | its shared variables (no bytes in the file) |
| `.nv.shared.reserved.0` | |
| `.nv.constant0.<kernel>` | bank 0: 0x380 bytes of the driver's, then the parameters |

and, when the module has them, `.nv.constant3` (the `.const`
variables), `.nv.constant4` with `.rela.nv.constant4` (8 bytes for the
address of each `.global` variable, which the driver fills in),
`.nv.global.init` (globals with values) and `.nv.global` (those
without), with the segments laid out as in section 3.

**Refused** (the call returns -1 and says why; nothing is left to
another compiler): variables other than shared ones in a program of
several texts (nothing joins the modules' variables yet); a variable
that is neither shared, global nor constant; an initial value that is
not a number (an address); a text with no kernel; and whatever
`px_compile` does not select.

**Reconvergence** (`px_ra.c`, `sync_points`). A branch that the threads
of a warp take differently leaves them running apart until something
brings them together: slower by the number of groups, and wrong for
what a warp does as one (a matrix product, `LDSM`). As ptxas does, the
front end puts `BSSY.RECONVERGENT Bn, after` before the paths part and
`BSYNC.RECONVERGENT Bn` on a pad where they meet. A region is a block
with two ways on, or the head of a loop, together with its immediate
postdominator, when everything between is reached only through that
block; for a loop the BSSY stands before the head. Every way from the
region into the meeting block goes to the pad instead. Regions inside
one another take B0, B1, ...; those deeper than 8 are left out and
their threads meet at the next region out. `PX_NOSYNC` turns it off.

**Registers** (`px_ra.c`). Linear scan over live intervals without
holes; R1 is the stack pointer, a 64-bit value is an even register and
the next, predicates P0 to P6. The number of registers a kernel may
name comes from `.maxnreg` and from `.maxntid` x `.minnctapersm`
(65,536 registers of a multiprocessor shared among whole warps; the
cubin states two more than are named). What does not fit goes to the
frame above the local variables: the values whose intervals reach
furthest, with uses in loops counted 8 times for each loop they are in;
an instruction that names such a value gets a register for it, loaded
before and stored after. The last 8 values a straight line loaded from
or stored to the frame stay in their registers and are read from there
(`PX_LDCACHE=n`, at most 16); where the machine has too few registers
for that too, the allocation is done without. Predicates and vectors of
four never go to the frame.

**Packs** (`px_isel.c`, `struct px_pack` in `px_isel.h`). The vectors
of two or four 32-bit registers that `mma` and `ldmatrix` statements
name get machine registers that follow each other (one 64-bit or
four-fold virtual register stands for them in the allocator), and the
instruction names them where they are, so nothing is copied into a
vector and out again. A register is in one pack only, that of the
vector named most often. An instruction that names a pack carries the
other members as operands after those of its text, which is why
`PX_MAXOPS` is 24 while a text names 10 at most. `PX_NOPACK` (or
`px_isel_nopack`, which `px_compile` sets for a second try when the
registers do not suffice) turns it off.

**Switches.** The front end reads its switches from the environment;
each is described in a comment where it is read, and this list (from
the tree at the time of writing) only says where to look. The `NO...`
ones turn a step off, the `...LOG` ones print what a step did, the
`...MAX` ones bound it.

- `px_parse.c`: `PX_REGONE`.
- `px_isel.c`: `PX_NOCOAL`, `PX_COALLOG`, `PX_COLLWRAP`, `PX_CSEWIN`, `PX_DIVOLD`, `PX_FOLDLOG`, `PX_GAPLOG`, `PX_GVNLOG`, `PX_GVNMAX`, `PX_IFCARM`, `PX_IFCGUARDALL`, `PX_IFCLOG`, `PX_IFCPLAIN`, `PX_LAYOUTLOG`, `PX_LICM`, `PX_LICMLOG`, `PX_LICMMAX`, `PX_NOCPSEL`, `PX_NOFIMM`, `PX_NOFOLD`, `PX_NOFUSE`, `PX_NOGVN`, `PX_NOIFC`, `PX_NOLAYINV`, `PX_NOLAYOUT`, `PX_NOMASKS`, `PX_NOOPT`, `PX_NOPACK`, `PX_NOPAND`, `PX_NOPSPLIT`, `PX_NORECUR`, `PX_NORN`, `PX_NOSCHEDV`, `PX_NOSHB`, `PX_NOSHFI`, `PX_NOSHORTC`, `PX_NOUNROLL`, `PX_PSPLITCOPY`, `PX_SCHEDV`, `PX_SCHEDVB`, `PX_SCHEDVLOG`, `PX_SCHEDVMAX`, `PX_SCHEDVP`, `PX_SCHEDVR`, `PX_SCHEDVTRY`, `PX_SCHEDVW`, `PX_SCHEDVWR`, `PX_SHORTCMAX`, `PX_UNROLLLOG`, `PX_UNROLLMAX`.
- `px_ra.c`: `PX_BSSYEDGE`, `PX_DBGODD`, `PX_EVICTMAX`, `PX_HOISTLOG`, `PX_HOISTMAX`, `PX_LDCACHE`, `PX_LDCFIRST`, `PX_LDLUP`, `PX_LINELOG`, `PX_MAXREG`, `PX_NOEVICT`, `PX_NOHOIST`, `PX_NOLDCR`, `PX_NOPA`, `PX_NOPB`, `PX_NOPBRA`, `PX_NOPDUP`, `PX_NOPF`, `PX_NOPK`, `PX_NOPLOG`, `PX_NOPS`, `PX_NOPSY`, `PX_NOSYNC`, `PX_NOUR`, `PX_NOURFOLD`, `PX_PRESSDEFS`, `PX_PRESSLOG`, `PX_RA0`, `PX_RACHEAP`, `PX_RACHECK`, `PX_RACND`, `PX_RACNDF`, `PX_RACNDMAX`, `PX_RADN`, `PX_RAGAP`, `PX_RAHULL`, `PX_REGLIM`, `PX_SPILLLOG`, `PX_SYNCALL`, `PX_SYNCDUP`, `PX_SYNCLOG`, `PX_URFOLDLOG`, `PX_URLOG`.
- `px_cc.c`: `PX_ONLY`, `PX_SCHED`, `PX_SKIP`.
- `px_elf.c`: `PX_ELF_PARTIAL`, `PX_NOSCHED`, `PX_NOSCHEDBAR`.
- `pxtool.c`: `PX_LIB`, `PX_QUIET`.

**Division and roots.** The correctly rounded division, square root
and reciprocal (`div.rn`, `sqrt.rn`, `rcp.rn`) are routines of the
front end's own now; the scripts replayed from ptxas's code
(`gen/px_rn.py`, `px_rn.h`) that an earlier state had are gone.

## 4e. In the run time: `mcc --cuda-sass=own`, `MCUDA_SASS`

The pieces above reach a program through mcudahw (`cuda/hw`), with no stand-in library between the program
and the driver. `cuda/hw/sx_*.c` compile the sources of `sass/` into the run time (one file each, so the
build scripts need not know them) and `cuda/hw/sass.c` is the one call, `hw_sass_cubin`: the PTX texts of a
kernel (its unit's and the device library's) to a cubin by `px_cubin`. `mod.c` (`job_own`, `job_compile`)
takes that way instead of the driver's linker and PTX compiler

- for every kernel of a unit that was compiled with `mcc --cuda-sass=own` (the unit's PTX then starts with a
  line `// sass: own`; `--cuda-sass=driver` is the default and writes nothing), and
- for every kernel of the program with `MCUDA_SASS=own`; `MCUDA_SASS=driver` hands every kernel to the
  driver's compiler whatever the units say (the oracle to compare with).

The driver then only loads the cubin (`cuModuleLoadData`) and launches. A kernel that `px` refuses stops the
program at its first launch, with the kernel and the reason named (`mcuda: fatal: KERNEL: no code of our own
for it: ...`): nothing is handed to the other compiler unasked. The cubin goes into mcuda's cache like the
driver's, under a name of its own (the texts, the device, the driver, and the build time of the run
time: a new build of the library makes them again). Kernels that move registers between warps
(`setmaxnreg`) and the whole-program path they take with the driver are not looked at in this mode.
When the unit is compiled for sm_120 with `--cuda-sass=own`, mcc makes the code of each kernel text once
itself and stops with an error naming the reason if `px` refuses it (`--cuda-sass=own: no code of our own for
a kernel of this unit: ...`), so a refusal is found at the build and not at the first launch; a text that
calls a routine of the device library, defined in another text, is left for the run time. Not done yet: the
object holding the cubin (the run time makes it again at the first launch and keeps it in the cache).

### Measured against ptxas on nwc's kernels (confirmed, RTX 50-series under WSL)

`MCUDA_PROFILE=n` (n > 1) launches every kernel n times and reports the least time, so that alternating runs
of `MCUDA_SASS=own` and `MCUDA_SASS=driver` can be compared on a shared GPU (nwc's bench, S=64 C=64, bf16
GEMM, the least of several alternating runs of 20-40 launches). Before -> after this round, own vs ptxas, us:

| kernel | before own / ptxas | after own / ptxas |
|---|---|---|
| direct conv forward (k1) | 1018 / 950 | 943 / 915 |
| conv data grad (k7) | 876 / 832 | 861 / 855 |
| conv weight grad (k8) | 1585 / 1470 | 1584 / 1470 |
| sum-of-squares reductions over 16M (k2, k10) | 172, 179 / 114, 116 | 117, 132 / 110, 116 |
| map (k5) | 239 / 219 | 222 / 216 |

What made the difference (each has a switch to turn it off, for comparison):

- LDSM is a memory instruction to the pre-RA scheduler (`cl_rokind`, PX_NOSCHEDLDSM): the fragment loads keep
  their order and get spread among the HMMAs instead of bunching (k1 -4%, k7 -2..-6%).
- `cl_narrow` (PX_NONARROW, PX_NARROWLOG): after `cl_web`, 64-bit registers whose upper half nobody reads
  lose it; IADD.64/MOV.64/SEL.64/IMAD.WIDE whose upper half is unread become 32-bit (IMAD.WIDE by a power of
  two with RZ is IMAD.SHL.U32), checked by assembling the new text. The description's operand widths are
  trusted only for plain arithmetic: an address (`ATOMG ... [R10]` reads R10 and R11), a call's arguments or
  an operand the text does not name keep the whole register (both broke tests/cuda's intr and jitedge before).
  k2 28 -> 22 registers, ~2% on several kernels.
- shr.s64 by a constant takes the immediate form (PX_NOSHRSI); and/or/xor.b64 with a constant whose halves
  are identity / zero / all ones become copies or MOVs (PX_NOLOP64K): the reductions' 64-bit index math
  (k2 165 -> 140 us).
- setp.*.s64/u64 against a constant below 2^31 keeps it in the ISETP (PX_NOS64I), as ptxas does.
- `cl_ldscse` (PX_NOLDSCSE): block-local reuse of an LDS of the same base and offset (k8 256 -> 192 LDS,
  as ptxas; no time measured from it).
- `cl_unroll4` (PX_NOUNROLL4, PX_UNROLL4LOG): a single-block counted loop with a global load, no stores,
  and an end written by a constant is run four turns at a time while three more fit, then the original loop;
  the copies one after the other (PX_UNROLL4RR: interleaved, 54 registers for 36 on k2 and no faster).
  k2/k10 -9%. A branch to the loop from anywhere before or after it goes to the new entry.

Still open: k8's staging loops (global -> bf16 -> STS) have serial address chains and a predicate reused
across `@P0 LDG` and the next ISETP (a read-barrier wait); ptxas uses LDG.E.CONSTANT for ld.global.nc and
folds address constants into the LDG's offset; we do neither.

### Second round (nwc/sassopt2): the weight gradient kernel's staging loops

Same bench and method; cubins cached per variant (`MCUDA_CACHE`) so a measured run compiles nothing; least of
4-5 alternating runs of 20 launches. us, own before (2e91d21) / own after / ptxas:

| kernel | S=64 C=64 bf16 | S=64 C=16 bf16 |
|---|---|---|
| conv forward (k1) | 992 / 999 / 965 | 103 / 96 / 110 |
| conv data grad (k7) | 867 / 875 / 853 | 84 / 83 / 97 |
| conv weight grad (k8) | 1515 / 1370 / 1259 | 168 / 166 / 169 |
| reductions (k2, k10) | 110, 118 / 109, 106 / 107, 106 | 27, 28 / 28, 27 / 25, 25 |
| map (k5) | 233 / 236 / 228 | 50 / 47 / 45 |

NWC_ACT=fp8 (S=64 C=64): the OMMA weight gradient k9 1932 / 1853 / 1613, forward k0 291 / 306 / 274, k6
196 / 221 / 187 (within run-to-run noise of ~5%); k2 and k8 stay 40% under ptxas (343-350 for 561-573).

What changed:

- If-conversion takes arms with guards of their own (PX_NOIFCNEST): `@p LDG; @!p MOV r, 0` inside a bounds
  check. p's single ISETP (in the arm, `.AND ... PT`) ANDs in the arm's condition, and for `@!p` users a second
  ISETP the other way round does too. Branches are converted from the last back (PX_IFCFWD: forward, as
  before), so an inner one goes first and its now unnamed label no longer stops the outer. RED/REDG may be
  guarded (PX_NOIFCRED). The arm limit is 32 (PX_IFCARM; was 12). k8's second staging loop: 349 -> 337
  instructions, 945 -> 526 stall cycles, no BSSY/BSYNC left (ptxas: 271 / 504).
- Predicate webs (cl_pweb) are on by default (PX_NOPWEB; was opt-in PX_PWEB): the guarded loads need
  predicates of their own to move past each other.
- cl_reorder hoists global loads (PX_NOLDHOIST, window PX_LDHOISTW=64; 200 spills k1/k7): an LDG, and the
  non-memory instructions feeding it, are looked for up to 64 ahead; a memory instruction may pass another
  when both load, one is constant, or one is shared and the other global (cl_mswap).
- cl_ldscse's table holds 256 (k8 192 -> 128 LDS, as ptxas).
- Labels no branch names are dropped (PX_NODEADLAB); `ISETP ..., 0x0, ...` uses RZ (PX_NOISETPRZ).
- sched.c: a key ending ", P" falls back to its ", PT" form when that one is pure (SASS_SCHED_NOPAND); a write
  of a register the instruction also reads waits only for the RAW gap when all pending writers are pure
  (SASS_SCHED_NORAWAW): chained ISETP stalls 15 -> 5-6.
- Tried, opt-in: SASS_SCHED_LDORDER (LDS/LDSM complete in order: a load whose first reader also waits for a
  later load gets no barrier, others a barrier each instead of one shared) measured even (k8 +2%, k5 -3%).
  PX_MULADD now folds `IMAD.WIDE t, a, 0x4, RZ; IADD.64` too (k8 -24 instructions), not timed. PX_COAL
  neutral.

Still open: k8's inner loop copies LDS results into HMMA register pairs (MOV) where ptxas loads them into
pair-aligned registers and runs PRMT in place; the staging loops are still 25% longer than ptxas's; the reductions are
within 3% at C=64 but 10% behind at C=16; fp8 k1/k7/k9 behind by 15-50%.

### Third round (nwc/sassopt3): nwc's kernels compile, the forward conv's spills, fp8 staging

Before this round `MCUDA_SASS=own` could not run nwc's test suite (nwc 220c43c): a bf16 conv kernel
(`.maxntid 256, .minnctapersm 3`) needed 156 registers of packs where 78 were allowed, the fp8 kernels made more
than 2048 `.param` declarations (one `{ .param .b64 param0; ... call nwc_ld8 }` per byte load), and the current
front end writes `mov.pred` (now a PLOP3), `cvt.rn.bf16x2.f32` (F2FP.BF16.F32.PACK_AB), `cvt.rzi.ftz.s64.f32`
(.ftz changes nothing toward zero) and nwc's schedule search reads `%globaltimer` (two S2R of the upper half
around the lower one). Now `nwc test` passes with it
(45/45), as do microc's GPU tests (63).

Measured on an RTX 5060 Ti (36 SMs) with nwc's examples/convbench, one (C, mode) per process at P=64,
`NWC_PROFILE=1` kernel times, the least of 4 runs, own / ptxas in us:

| kernel | C=16 | C=64 |
|---|---|---|
| bf16 conv forward (dconv) | 202 / 162 (+25%) | 1397 / 1224 (+14%) |
| bf16 conv data grad (dconv) | 198 / 165 (+20%) | 1404 / 1224 (+15%) |
| bf16 conv weight grad (dconv-wgrad) | 161 / 145 (+11%) | 1852 / 1580 (+17%) |
| fp8 conv fwd / data grad (dconv mxf8) | 68 / 56 (+21%) | 479 / 444 (+8%) |
| fp8 weight grad (dconv-wgrad bf16) | 231 / 169 (+37%) | 2677 / 1984 (+35%) |
| fp8 store (store-fp8) | 120-125 / 83-95 (+32-45%) | 393-405 / 279-294 (+37-44%) |
| fp8 weight convert (convw mxf8) | 19 / 10 | 27 / 13 |
| bf16 weight convert (convw) | 4 / 4 | 8 / 7 |

Before this round (same method on the older bench, S=64): bf16 C=64 forward 1274 / 923 (+38%), weight gradient
1330 / 1218 (+9%); fp8 weight gradient 1960 / 1186 (+60%).

What changed:

- Register allocation fails over with the global-load hoisting off (px_isel_noldhoist, PX_NOHOISTRETRY) before the
  other fallbacks. The bf16 forward kernel had hoisted its A fragments ahead of the products, 144 values alive for
  126, and the next tries dropped the packs (4240 copies). Now its loop is 2344 instructions without spills.
- The last fallback leaves out `.minnctapersm` (px_ra_nomincta, PX_NOMINCTATRY) where packs alone do not fit; the
  ELF's register limit attribute is raised to what is named.
- cl_ldscse: an earlier LDS into a plain register is renamed to the pack member a later identical LDS writes
  (PX_NOLDSCSEPK); sub-word LDS (PX_NOLDSCSE8) and repeated `LDSM` of the same address (PX_NOLDSMCSE) are
  shared too.
- cl_addr folds `IADD.64 r, base, imm` and 64-bit copies into LDG/STG offsets (PX_NOCADDRG): 107 adds fewer in
  the bf16 forward kernel. `ld.global.nc` becomes `LDG.E.*.CONSTANT` (PX_NONC).
- cl_shortc also joins `@!a BRA E; <pure arithmetic>; @!b BRA E` and the inverted `@b BRA J; E:` form by a
  PLOP3 in front of the second branch (PX_NOSHORTCP, PX_NOSHORTCI): fp8 dconv-wgrad's staging code has 18 fewer
  branches and BSSY pairs, -4%.
- ra_pipe moves MOV/IADD/LEA to the FMA pipe as IMAD forms where the ALU has more work (PX_NOPIPE2); neutral.
- `.param` declarations of the same name in one body share a slot (the fp8 kernels' frames shrank too).
- Experimental, off: PX_LDOPEN=n caps the outstanding global loads hoisted far; PX_STRETCHLOG.

Still open: own is 8-45% behind ptxas on every conv kernel, so ptxas stays the default. The largest gap is the fp8 path's
weight gradient: its 128 byte loads are used 1-20 instructions after issue (ptxas groups 8-19 and puts 50-180
between). Hoisting does not reach across cl_reorder's 600-instruction stretch limit, and the control bits of our
sched.c cost about 12% on ptxas's own code for that kernel (measured by re-scheduling ptxas's cubin). For the bf16
weight gradient the reverse holds: ptxas's code with our control bits is 8% faster than with ptxas's.

### Fourth round (nwc/sassopt4): a list scheduler, MMA latencies, and the PTX in front

Measured on an RTX 5060 Ti (shared with other jobs) with nwc's examples/convbench, `NWC_GEMM=bf16`,
`NWC_ACT` f32 / fp8 / mx4 as marked, `NWC_PROFILE=1` kernel times, the least of 3 interleaved runs, one schedule
per configuration for all three (nwc's schedule cache is keyed by the graph, not the compiler). Own before (main
e27760a) -> own after / ptxas on the PTX of this branch's mcc, us, and after against ptxas:

| kernel | P64 C16 | P64 C32 | P64 C64 | P128 C32 |
|---|---|---|---|---|
| conv fwd bf16 (f32) | 198 -> 162 / 160 (+1%) | 400 -> 350 / 374 (-6%) | 1403 -> 1305 / 1233 (+6%) | 3017 -> 2613 / 2803 (-7%) |
| conv fwd mx4f8 (mx4) |  | 147 -> 143 / 129 (+11%) |  |  |
| conv fwd mxf8 (fp8) | 68 -> 65 / 56 (+16%) | 128 -> 124 / 117 (+6%) | 477 -> 470 / 443 (+6%) | 1106 -> 1126 / 934 (+21%) |
| conv wgrad bf16 (f32) | 165 -> 150 / 172 (-13%) | 664 -> 526 / 470 (+12%) | 1854 -> 1630 / 1581 (+3%) | 5317 -> 4477 / 4217 (+6%) |
| conv wgrad bf16 (fp8) | 222 -> 184 / 130 (+42%) | 565 -> 538 / 422 (+27%) | 2332 -> 2187 / 1626 (+35%) | 5373 -> 4281 / 3058 (+40%) |
| conv wgrad bf16 (mx4) |  | 595 -> 550 / 429 (+28%) |  |  |
| fp8 store | 89 -> 60 / 55 (+9%) | 149 -> 118 / 115 (+3%) | 287 -> 247 / 230 (+7%) | 1136 -> 925 / 897 (+3%) |
| map |  |  | 357 -> 353 / 350 (+1%) |  |
| mx4 store |  | 152 -> 116 / 110 (+5%) |  |  |

netbench train steps (`NWC_GEMM=bf16`, ms, min of 5): own / ptxas ufsm_tiny 124.8 / 94.1, ultra 204.2 / 197.9,
wind96 284.8 / 236.9 - the gemm kernels these nets spend most in (not in convbench) are further behind.

The weight-convert kernels (convw, a few us) stay 1.5-1.8x ptxas's. During the round each change was also timed
alone by putting cubins in place of a kernel's in one MCUDA_CACHE (MCUDA_PROFILE=10, the same PTX for all):
the list scheduler took the bf16 forward conv from 1479 to 1383 (C=16) and 14978 to 13155 (C=64; ptxas
12327), turning the FMA-pipe copies off took the fp8 stores 2-4% down.

What changed in the SASS back end:

- cl_lsched (PX_SCHEDV=4, now the default for kernels with 16-bit matrix products): a list scheduler for
  cl_reorder's stretches (up to 4000 instructions, PX_STRETCHMAX) with an edge per register-unit dependence
  (RAW by the scheduler's own latencies, global loads 400 cycles - PX_LS_LATG - shared 30 - PX_LS_LATS),
  memory order by cl_mswap, and the registers alive counted per 32-bit unit (cl_ulive: a backward liveness of
  units where any write ends a unit's life). Its priority: the cones of the next 8 loads (PX_LS_K) - what
  computes their addresses - first while the pressure stays 16 below the limit (PX_LS_SOFT); then source
  order, the ready first; at the limit (the RA limit less 16, PX_LS_MARGIN) the instruction that frees most.
  On the C=16 bf16 forward kernel the global loads are 98 instructions from their first reader (median) where
  they were 33; ptxas: 155.
- px_compile makes both orders for such a kernel and keeps the list scheduler's unless its stall sum (sched.c's
  schedule, straight through) is more than 110% of order 3's (PX_LS_PICK): with the new PTX the bf16 and fp8
  weight gradients at C=32/64 were 8-10% slower in the list order, their stall sums 19-20% higher; where the
  sums were within a few percent, the list order was the faster in every kernel timed. Compile time doubles for
  these kernels.
- The limit it schedules to is the one that lets as many blocks run as the order of PX_SCHEDV=3 would
  (px_compile makes that order first, PX_LS_NOOCC): unbounded, fp8 dconv went from 140 registers to 252,
  three blocks to two. Where its order does not fit the registers at all, px_compile tries order 3 before
  giving up the load hoisting (px_isel_nols): the fp8 weight gradient had gone without `.minnctapersm` at 146
  registers, 1.5 times the time. (PX_LS_NOSPILL also gives up an order that fits only with
  spills where order 3 had none; not by default: the C=32 bf16 conv spills 36 times in the list order and is
  9% faster than in order 3.)
- sched.c: a dependent HMMA.16816.F32 reading the accumulator another wrote waits 29 cycles
  (SASS_SCHED_MMADEP; the table had 40), and a load may overwrite an MMA's operand registers 1 cycle after
  it (SASS_SCHED_MMALDANTI; was 10). Rescheduling ptxas's own C=16 forward kernel: stall sum 2282 -> 1954
  (ptxas 1855).
- cl_fold: `IMAD t, x, c, RZ` (or a shift) added to b is `IMAD r, x, +-c, b`, whatever else reads t; 98 in
  the C=16 forward kernel (PX_NOFOLDMU).
- `IMAD.WIDE t, a, b, RZ; IADD.64 r, t, c` -> `IMAD.WIDE r, a, b, c` is on (PX_NOMULADD to leave it).
- PX_SCHEDS2R (off): S2R of %tid / %ctaid do not end a stretch. With it and the IMAD fold above, nwc's act_quant
  test (mx4+sr gn 4->80->24, bf16) gets a wrong weight gradient (an illegal address with PX_SCHEDV=3); either
  alone passes. The cause is not found yet.
- ra_pipe (round 3's moves of MOV / IADD / LEA to the FMA pipe) is off, PX_PIPE2 to have it: without it the fp8
  stores were 3-4% faster, the rest within 1%. Its copies were `IMAD.U32 d, RZ, RZ, a`, a form ptxas does not
  write for sm_120 and for which sched.c had 11-15 cycle stalls.
- `shr.b32` (nwc's fp8 pair decoder writes it in an asm) is selected: nwc's tests did not run with own code.
  So are `%clock64` / `%clock` (CS2R SR_CLOCKLO, as ptxas): nwc's profiler calibrates with a kernel reading it.

In the C front end (mcc's PTX, which ptxas reads too):

- `rem x, +-1` is 0; device code keeps `x * c` a multiplication (the shift-and-add forms were for x86;
  MCC_DEVMULSH). The C=16 forward kernel: ptxas 896 -> 848 instructions, ours 1020 -> 978.
- A choice between truth values is a truth value (ir_is_bool), `b && 1`-like ands with a comparison the
  ranges decide are dropped, and `bool | 1` / `(x | c) != 0` fold to 1: nwc's `!sr || ...` in the fp8 rounding
  was a branch never taken, 32 times in convw mxf8.
- A tree of more than two comparisons read twice is held in a register (selp) instead of made again at each
  reader (MCC_PTREE2).
- For reference, nvcc's PTX for the C=16 forward kernel through ptxas is 1040 instructions (mcc's: 848).

Still open: own is still behind ptxas on the fp8 path's weight gradient (+27-42%: its staging of fp8 pairs,
2272 instructions where ptxas has 2112, and twice the stalls between them), the block-scaled fp8 conv (+6-21%),
the C=64 forward conv (+6%, 36-82 spills in the list order at 126 registers) and the converts, so ptxas stays the
default. PX_SCHEDS2R's wrong result above; mcc's PTX keeps a 128-byte local array in convw mxf8 (32 LDL, ptxas
promotes it); a guarded 64-bit grid-stride loop in the fp8 stores whose range is not seen (the sign corrections
of / and % by 64 stay).

## 5. External sources: what they give

**redplait/denvdis** (code LGPL-2.1).
- Verified: `data12/sm120_1.txt` describes 1,414 instruction classes of
  sm_120 with operand formats, bit ranges, opcodes and properties
  (`MIN_WAIT_NEEDED`, `INSTRUCTION_TYPE`, `VIRTUAL_QUEUE`, operand sizes);
  our independently derived fields agree with it (section 2).
  `data12/sm120_2.txt` has latency tables per resource (register, uniform
  register, predicate, scoreboard, ...) as producer-set by consumer-set
  matrices in three kinds: `TABLE_TRUE` (read after write), `TABLE_OUTPUT`
  (write after write), `TABLE_ANTI` (write after read).
- Verified not useful: `ops/c8.txt`, called a ptxas latency table, holds
  names and string lengths only.
- Not verified: that the latency tables describe Blackwell hardware or
  what ptxas uses. Reading them as "sum of stalls from producer to
  consumer must reach the table value" does not reproduce ptxas: for
  single-precision producers the table equals our measured minimum
  (FMUL->FFMA 4, FMUL->FSETP 5, IMAD->LOP3 5), but for integer producers
  the table says 6 where ptxas uses 4 or 5 (SHF->LOP3 4), for the same
  producers into memory operations 8 where ptxas uses 5, and for compare
  into guard 14 against 13. In the dozen pairs compared the table was
  never below the measurement. Either the model has a per-consumer
  offset we do not know, or ptxas uses other numbers.
- **Licence**: the repository's licence covers the author's code. The two
  data files are NVIDIA's machine description, decrypted from the
  `nvdisasm` binary; the repository's licence cannot grant rights in them.
  They are not in this tree and nothing was copied from them. They were
  used for the comparisons above only.

**blackwell-isa (`sm120.json`) and cubit** (both MIT; read 2026-11-28, one
commit each, nothing of them is in this tree). What the repositories say
about where their parts come from:
- Probed from nvdisasm, like ours: the instruction field maps. Compared
  for 71 mnemonics: 325 of 358 rows have an opcode we have a class for,
  1,399 of 1,532 fields agree, no register operand sits at different
  bits. Differences: the B register of `BSSY` / `BSYNC` / `BREAK` is 4
  bits there and 6 here; the constant-bank offset is one field there and
  two here. They name fields we pin to a value (carry predicates of
  `IMAD` / `LEA` `.X` forms, `ISETP.EX`'s second predicate, half selects
  of `HFMA2` / `HADD2`): candidates for our own probing.
- Measured on hardware (RTX PRO 6000, RTX 5090): the stall floors
  (`stallfix`). They agree with section 4: 4 between arithmetic
  instructions, 13 from a compare to the guard that follows it directly
  (11 and 9 with one and two instructions between, which is the "sums of
  11 and 12 sometimes pass" seen here), stall 0 behaving as a wait for
  everything. One finding we have not measured: an instruction that sets
  a write barrier with stall 1 and bit 109 set, followed at once by the
  instruction that waits on it, reads a stale register; stall 2 is clean.
- Statistics of ptxas output: the producer / consumer pair table of
  cubit (`dep_latency_sm120.json`), the same kind of thing as our
  `gen/sched.py`.
- Taken from inside NVIDIA's binaries, by the repositories' own words
  ("ptxas Ghidra RE", "ptxas scheduler weights", "NVIDIA internal pattern
  names", a table named after a switch case): `pipeline_config`,
  `sched_only`, the per-instruction `opcode_id` / `pipe_class` /
  `ptxas_raw` and latency fields outside the rows marked `hw_measured`,
  the Mercury pattern names, the hardware configuration. Not to be
  imported. cubit's `scheduling_pass.rs` says it is derived from a
  "tungsten" back end that is explained nowhere: origin unknown.
- Use here: an oracle for comparisons; the measured floors may be cited.

**arXiv 2609.18662** (Ma and He, "Automated Instruction Encoding Synthesis
for Modern GPU ISA Compression"). A paper about compressing the encoding,
not a reference for it. Useful statements: 128-bit words with 13 opcode
bits, 4 predicate bits, 22 scheduling bits, 14 unused (consistent with
section 2). Its released tool (MIT) depends on an extraction method that
works up to CUDA 12.8. Nothing on scheduling semantics.

**Older reverse-engineering work** (CuAssembler, TuringAs, Jia et al.,
Huerta et al. arXiv 2503.20481): the source of the field meanings in
section 4; all on Volta to Ampere.

## 6. Regenerating the tables

    export SASS_NVD_CACHE=cache.pkl SASS_NVD_TMP=tmpdir
    python3 sass/corpus.py WORK <ptx and cubins>
    python3 sass/gen/draft.py WORK/rawdb.pkl sass/sm120.hints sass/sm120.def
    make -C sass tables && make -C sass
    sass/sasstool check WORK/rawdb.txt 1

A full derivation takes about 40 minutes with a warm oracle cache and
much longer cold. It is deterministic: rerunning it on the corpus above
reproduces the checked-in `sm120.def` exactly. `sm120.hints` holds the hand knowledge:
substitutions in generated templates for value-dependent spellings.

## 7. Gaps

Encoding:

1. Classes exist only for what the corpus contains: 253 of about 578 opcodes.
2. Pins on bits that were constant in the corpus make some classes narrower
   than the real instruction. New code can hit `SASS_E_UNKNOWN` (2 in
   633,664 held out at `-O1`; 662 in 51,696 for nvcc output before it was
   added). Unknown instructions survive a round trip but cannot be edited.
3. 435 bits that are always 1 and change nothing in the text: unexplained.
4. Text only, encoding unaffected; fuzz differences in 31 classes, all
   forms ptxas did not emit: bfloat16 against half-float immediates under
   `.BF16_V2` (`HFMA2`, `HMUL2`, `HSETP2`, `HMNMX2`, `HADD2`), `.B1`/`.H1`
   selectors of `I2F`/`UI2F`, optional predicate of `R2UR`, operand order of
   `UISETP.EX`, scaled-index and base-less address forms (`LDS`, `STS`,
   `ATOMS`, `ATOMG`, `LDL`, `STL`), B registers above the
   legal range, `WARPSYNC` displacement width.
5. `pm_pred` (bits 102..103) and the batch codes: never emitted by ptxas,
   meaning unknown.
6. The B-register field is 6 bits here, 4 in the description file.
7. Only `sm_120a` PTX was compiled in bulk. `sm_120` differs in header
   bytes on one test; the instruction set was not compared.

Container:

8. The Mercury sections (`.nv.capmerc.text.*`, `.nv.merc.*`) are carried
   as bytes and not decoded. **The driver does not need them** (confirmed,
   driver 595.112, `cuModuleLoadData`, `sass/exp/expa.py`): a cubin with
   them dropped from the section table, zeroed, or filled with garbage
   loads and gives the same results; a cubin whose `.text` was changed
   (one immediate) with those sections left stale runs the changed
   `.text`. Other loaders (a newer driver, `nvJitLink`) were not tried.
9. The zero padding before `.strtab` / `.symtab`: reproduced, not explained.
10. `.nv.compat`, the note sections, `.debug_frame`: carried.
11. `.nv.rel.action` and relocations inside code (calls to external
    functions, global addresses) did not occur; the rela reader handles the
    standard layout only.
12. Payload semantics of most `.nv.info` attributes are taken from their names.

Scheduling:

13. The device experiments used one kernel. They establish direction
    (what is safe), not the latency of each instruction class.
14. How ptxas picks a stall count is not known: the table model of
    section 5 does not reproduce it.
15. When ptxas clears bit 109 is not characterised beyond "always for
    stall above 11, mostly for stall 3..7, almost never for stall 1".
16. When ptxas sets `.reuse` is not characterised (it needs bit 109 set and
    occurs almost only with stall 1 or 2).

## 8. Plan

### Stage 2: a post-pass over ptxas output

Goal: take ptxas's cubin, change instructions, write a cubin the driver
runs. In order:

1. The Mercury question is settled (section 7, item 8): edit `.text`,
   leave or drop those sections.
2. **Same-length edits**: change operands or swap one instruction for
   another in place, copy scheduling fields. Validates the encoder on the
   device with no layout change. A first real use: the register choice of
   a spill reload.
3. **Length-changing edits**: needs a small IR over a function: basic
   blocks from branch targets, `BSSY`/`BSYNC` pairs, `BRX` tables;
   re-resolve pc-relative fields; rewrite the offset-carrying attributes
   (EXIT, COOP_GROUP, INT_WARP_WIDE, INDIRECT_BRANCH_TARGETS), symbol
   sizes, `.debug_frame` ranges, `REGCOUNT` if registers change; pad to the
   section alignment with the `NOP` / `BRA` tail ptxas uses.
4. **Scheduling for edited code**, conservative: keep ptxas's fields on
   untouched instructions; for new or moved ones use a write barrier plus
   wait on every class in the "always takes a barrier" list, and for the
   rest a stall sum to each consumer of at least the largest value ptxas
   itself ever used for that producer/consumer class pair, measured by
   `gen/sched.py` as a maximum instead of a minimum. This costs cycles and is safe only under the
   inferred model; item 1's GPU access should also be used to run a
   deliberately under-stalled kernel and see whether results change.

### Stage 3: own instruction selection, register allocation, scheduling

The encoder side is ready for the 253 opcodes seen. Missing are the
semantics, in rising order of difficulty:

- **Instruction semantics**: the tables say how to spell an instruction,
  not what it computes. For the subset ufsm needs (the 130 mnemonics, far
  fewer in hot code) this is a hand-written table checked by differential
  testing on the GPU against ptxas-compiled PTX.
- **ABI**: parameter block in constant bank 0, `R1` apparently the stack
  pointer (kernels start by loading it from constant bank 0; inferred),
  uniform registers for descriptors, the attribute records of section 3.
  Most can be read off ptxas output for a given signature.
- **Scheduling**: are denvdis's tables enough? **Not as they stand.**
  They give a structure (three dependency kinds per resource, producer
  and consumer sets, which classes need a barrier) and numbers that are
  upper bounds on what ptxas emits in every pair we compared, but we cannot
  reproduce ptxas's stalls from them, they are NVIDIA's data, which we
  should not ship, and nobody has validated them on Blackwell. The practical route:
  build our own latency matrix from ptxas output with `gen/sched.py`
  extended to proper operand roles (from the class table instead of the
  text heuristic) and to write-after-write and write-after-read pairs;
  check it against the description for sanity; then validate on the
  device by lowering one entry at a time until results break. A scheduler
  that satisfies "barrier discipline plus measured minimum stall sums"
  would be as aggressive as ptxas wherever ptxas was aggressive and
  conservative elsewhere.
- **Yield and reuse**: start with never-reuse and ptxas's observed yield
  pattern; both are performance, not correctness, under the inferred model.
