# mcc

A small, fast, self-hosting C89 toolchain written from scratch in C89:
compiler, assembler, linker, archiver and C library. Target: arm64 macOS.

    make              build mcc with the host compiler, then libc with mcc
    make test         run the test suite            (STAGE=2 tests the self-built compiler)
    make bootstrap    build mcc with itself three times; stages 2 and 3 must be identical

    build/stage0/mcc hello.c -o hello     compile and link
    build/stage0/mcc -c file.c            object file (Mach-O)
    build/stage0/mcc -E file.c            preprocess
    build/stage0/mcc --ir file.c          print the optimised IR
    build/stage0/mcc -fno-strict-aliasing file.c   see "Aliasing" below
    build/stage0/mcc -flto a.c b.c -o prog         see "Link-time optimisation" below
    build/stage0/mcc -finline-limit=N file.c       inline functions of up to N instructions (default 12; 0 turns it off)
    build/stage0/mcc -O0 / -O1 / -O2 file.c        no optimisation / the basic passes (also -O, -Og) / everything (-O2 = -O3 = the default)
    build/stage0/mcc -Os file.c                    prefer small code: less inlining, loops tested once at the top (also -Oz)
    build/stage0/mcc -Ofast file.c                 -O3 -ffast-math, as gcc's (see "Floating point" below)
    build/stage0/mcc -fno-jump-tables file.c       a switch stays a tree of comparisons
    build/stage0/mcc -ffp-contract=fast file.c     a * b + c is rounded once (fmadd); off by default
    build/stage0/mcc -jN a.c b.c c.c               compile up to N files at once (default: one per processor; -j1 for none)
    build/stage0/mcc as file.s -o file.o  assemble
    build/stage0/mcc ld a.o b.o lib.a     link
    build/stage0/mcc ar lib.a a.o b.o     archive

Options: `-o -c -E -D -I -e entry -nostdlib -nostdinc`. mcc finds `include/`
and `lib/libc.a` next to its own binary, or under `$MCC_HOME`.

## How it is put together

    source -> lexer + preprocessor -> parser -> SSA IR -> optimiser
           -> arm64 instruction selection -> register allocation -> machine code
           -> in-memory object -> linker -> signed Mach-O executable

| File | Role |
| --- | --- |
| `src/lex.c`, `src/pp.c` | tokens, source locations, full C89 preprocessor |
| `src/type.c`, `src/parse.c` | types and a one-pass parser that builds IR directly (no syntax tree) |
| `src/ir.c`, `src/ir.h` | target-independent SSA IR, constant folding, printer |
| `src/opt_ssa.c` | stack slots to SSA values, dead code elimination |
| `src/opt.c` | value numbering, memory forwarding (what is known about memory is carried across branches and joined where they meet), control-flow simplification (jump threading, if-conversion to selects), loop-invariant code motion |
| `src/opt_inline.c` | inlining of small functions |
| `src/lto.c` | link-time optimisation: IR in object files, whole-program inlining, removal of unused functions |
| `src/mir.h`, `src/ra.c` | machine IR and a target-independent linear-scan allocator with lifetime holes, loop-weighted spill costs and coalescing of copies |
| `src/arm64.c` | instruction selection (addressing modes, shifted and inverted operands, rotates, bit-field extracts, conditional-compare chains, bit-test branches, jump tables), frames, tail calls, early returns ahead of the frame, tail merging, encoding |
| `src/arm64_asm.c` | assembler |
| `src/obj.c`, `src/macho.c`, `src/link.c`, `src/macho_exe.c`, `src/sha256.c` | objects, archives, linker, executable writer with ad-hoc code signature |
| `libc/` | C89 library; `libc/sys/darwin_arm64.s` is the only OS-specific file |

The IR and everything above it know nothing about arm64 or Mach-O. A new
target supplies instruction selection and encoding (`arm64.c`), a register
description for `ra.c`, and an object/executable format.

## Speed of the generated code

`sh bench/cmp.sh [runs]` builds the kernels of `bench/bench.c` with mcc, with `mcc -O3` and with
`clang -O2`, checks that all three print the same checksums, and prints the least time of each kernel
and the ratios to clang; then it builds mcc's own source into a compiler both ways and compares the
two compiling that source (cycles, least of the runs). Decisions about the optimiser are made from
this table, not from instruction counts.

A switch whose case values lie close together (at least five tests, at least a third of the range in
use) jumps through a table of offsets that sits in the code right behind the jump. A branch on a value
that was just loaded and is used for nothing else stays a branch where it could have been a select:
the processor guesses it and carries on, where a select would make everything after it wait for the
load. `lo <= x && x <= hi` is one unsigned comparison of `x - lo`. Variables that change in a loop
keep one register all the way round: copies whose two sides are never alive together are joined
before registers are handed out, and an increment written ahead of the last use of the old value
(`*p++`) is computed after it.

## Debug information

`-g` (any `-g...` but `-g0`; nvcc's `-lineinfo` / `-G` too) on x86-64 Linux adds DWARF 5 to each object:
`.debug_line` (a row wherever the source location changes, with columns), `.debug_info` (the compile unit
and each function with its address range), `.debug_rnglists`, and `.eh_frame` frame descriptions of the
prologues and epilogues, so gdb, perf, addr2line and backtraces see `file:line` and walk the stack. There
are no variables or types yet. Each IR instruction carries the location of the token the parser was at
when it was made; what the optimiser makes carries none, and the line table goes on with the one before.
In CUDA device code `-g` writes `.file` / `.loc` into the PTX, and mcudahw then asks the driver's compiler
for line information (compute-sanitizer, cuda-gdb). Without `-g` the output is byte-identical. mcc's own
ELF linker keeps the `.debug_*` sections after the image.

## Sanitizers

    mcc -fsanitize=undefined prog.c          # checks that report and go on: FILE:LINE:COL: runtime error: ...
    mcc -fsanitize=undefined -fsanitize-trap=undefined prog.c   # each failed check is a ud2: no run time at all
    mcc -fsanitize=undefined -fno-sanitize-recover=all prog.c   # the first report ends the program (status 1)
    mcc -fsanitize=shift,null -fno-sanitize=null prog.c         # single checks by name, clang's names

`-fsanitize=undefined` (host code, tested on x86-64 Linux; device code is not checked) checks: `signed-integer-overflow` (`+ - *` and
unary `-` of signed int and long, `INT_MIN / -1`), `integer-divide-by-zero`, `shift-exponent` and `shift-base`
(`shift`), `null` and `alignment` (`*p`, `p->m`, `p[i]`; `&*p` and `&p[i]` are not accesses), `bounds` (`a[i]` of an
array of known length; `&a[n]` is allowed; a trailing member array is taken for a flexible one, as gcc and clang do
by default; not variable length arrays), `pointer-overflow` (`p + n` that wraps, or a nonzero offset on a null
pointer), `vla-bound`, `float-cast-overflow`, `bool` (a `_Bool` read that is neither 0 nor 1), `builtin`
(`__builtin_clz` / `ctz` of 0), `unreachable`. `float-divide-by-zero` is there, outside the group, as in clang.
`return` and `enum` (C++ only in clang and gcc), `function`, `vptr`, `object-size`, `nonnull-attribute` and
`returns-nonnull-attribute` are taken and check nothing. The parser puts each check in as it reads the code, a branch
to a block of its own, so the optimiser treats it as any other code; a signed sum is not assumed not to wrap (as
`-fwrapv`) while its overflow is checked. A report is clang's text, once for each place (libc/src/ubsan.c, in the C
library and in `glibc/lib/libmcc.a`, so `-mglibc` works too); a division whose fault was reported goes on with the
divisor 1 instead of dying of it. `-fno-sanitize-recover[=...]`, `-fsanitize-recover[=...]`, `-fsanitize-trap[=...]`,
`-fno-sanitize-trap[=...]`, `-fsanitize-undefined-trap-on-error` are clang's; `unreachable` never recovers.
`UBSAN_OPTIONS=halt_on_error=1` ends the program at the first report, `MCC_UBSAN_LOG=PATH` appends them to PATH.
Cost, mcc compiling its own source: built with all of `undefined` it runs 2.1 times as long, and takes 3.7 times
as long to build. `tests/ubsan.sh` (in `make test`). Compiling tests/c with it found one fault of mcc's own: wide
string literals (`U"..."`) were placed at any byte, not aligned for their elements.

    mcc -g -fsanitize=address prog.c         # x86-64 Linux: glibc (the default) or -static (mcc's C library)

`-fsanitize=address` (src/asan.c puts the checks in, libc/src/asan.c is the run time, in the C library and in
`glibc/lib/libmcc.a`): a shadow byte for each 8 bytes at `(addr >> 3) + 0x7fff8000`. Every load and store whose
address is not a frame slot or an object at a fixed offset is checked, and so are block copies and fills and calls
of `mem*` / `str*` (the library is not instrumented: the bytes they read and write are checked before the call).
The heap (`malloc`, `free`, `realloc`, `calloc`, `aligned_alloc`, `posix_memalign`, `memalign`, `valloc`) has a
64-byte redzone in front holding the block's header and where it was made, at least 32 behind, and a quarantine of
freed blocks (`ASAN_OPTIONS=quarantine_size_mb=N`, default 64). A frame slot whose address escapes gets a 32-byte
redzone behind it. Reports are clang's (`heap-buffer-overflow`, `heap-use-after-free`, `stack-buffer-overflow`,
`attempting double-free`, `bad-free`), with backtraces by the frame pointers (kept under `-fsanitize=address`) as
addresses for `addr2line -e PROG`, and end the program with status 1. Not yet: global redzones, use-after-return,
leak checking, threads' own stacks beyond the main one's frames, recovery, and checks in vector code (vectorising is
off under it). Each check is a call: mcc built with it compiles itself 7.1 times as slowly (14.3 s against 2.0 s),
with the same output; tests/c run clean under it. `tests/asanmcc.sh` (in `make test`).

## Performance remarks

    mcc -O2 -Rperf -c k.c                    # tier 1, fallbacks: one line per remark on stderr
    mcc -O2 -Rperf=all -c k.c                # and tier 3, advisory (MCC_PERF_TIER=all: the same)
    MCC_PERF_REMARKS=1 make                  # the same with no change to the build; =/abs/path appends there
    mcc -fperf-remarks=@ -c k.c -o k.o       # into k.o.remarks

Each line is `function<TAB>tier<TAB>category<TAB>est<TAB>file:line:col<TAB>text; fix: hint<TAB>confidence`
(after `mcc-perf<TAB>` on stderr). function is the symbol as in the PTX (the key tools join measured times on);
est the fraction of time lost when known, else `-`; confidence `pipeline`, or `standalone` for own SASS made by mcc
alone (the run time adds the device library and PX_FAST). The CUDA run time writes its own (own SASS, launches)
to the same MCC_PERF_REMARKS. Nothing is looked at when it is off, and the code is the same either way.

- Tier 1, fallback (the compiler took a slower path than it would have): `sass-refused`, `sass-ra-retry`,
  `sass-list-order-dropped`, `sass-list-order-spills`, `sass-stretch-order3`, `occupancy-mincta-dropped`,
  `local-mem`.
- Tier 3, advisory, CPU: `not-vectorized` (the vectoriser's reason), `not-inlined` (a call in a loop, and why),
  `div-in-loop`, `fdiv-in-loop`, `local-in-memory`, `spill`.
- Tier 3, device code: `uncoalesced`, `bank-conflict` (n-way), `no-vector-width`, `idx64-in-loop` (over 5% of the
  loops' instructions), `fp64`, `int-div`, `divergent-branch`, `atomic-same-address`, `redundant-load`,
  `local-array-dynamic`, `no-mma` (float sums of products round a loop), `no-cp-async`, `no-ldmatrix`,
  `occupancy-smem`, `occupancy-regs`, `sass-libcall`; at launch: `grid-tail`, `occupancy-smem`.

tests/perf.sh checks them on tests/perf/.

`MCUDA_PROF=1`: the CUDA run time times each launch with events (no synchronisation) and at exit writes a line
per (kernel, grid, block, dynamic shared memory) to `MCUDA_PROF_OUT` (absolute path, appended; else stderr):
`mcuda-prof kernel launches total_ms min_us grid block regs smem_static smem_dyn occ_theory occ_achieved bytes sass`
(tab-separated, after a `#mcuda-prof v1` header; `-` where not known). Launches in a graph's capture are counted, not
timed (a program replaying graphs: turn replay off to time each kernel, nwc's `NWC_GRAPH=0`).

## Aliasing

The optimiser assumes the C rule that an object is accessed through its own
type or as characters: a store through an `int *` is taken not to change
what a `long *`, a pointer-to-pointer or a `double *` reads, unless both
addresses are visibly the same. Code that reads memory through a cast to an
unrelated pointer type needs `-fno-strict-aliasing`.

`while` and `for` loops are compiled as a guard followed by a bottom-tested
loop, so the condition is parsed twice.

## Parallel compilation

When several `.c` files are given, each is compiled in a child process and
its object comes back through a pipe (with `-c` the child writes the file).
Results are taken in command-line order, so the output does not depend on
timing, and the code is the same as with `-j1`; only the order of the
symbol table differs. Building mcc itself takes about a third of the time.
Linking and `-flto` code generation are still serial.

## Code size

Small `static` functions get code of their own only if some call was not
inlined or their address is used. A function has one copy of its epilogue,
which the other returns jump to. Inlining trades size and compile time for
speed: `-finline-limit=0` gives the smallest output.

Blocks that go to the same place and end with the same instructions share
one copy of them. Neighbouring loads or stores of neighbouring fields
become one `ldp` or `stp`. A constant or address already in a register is
reused in the blocks that follow without a join. Identical string literals in a source file are stored
once. A call in return position whose arguments fit in registers becomes a
jump. `-Os` goes further at some cost in speed.

## Frames

A function with a frame of up to 504 bytes and no outgoing stack arguments
does not set up `x29`; it still saves the caller's `x29` and `x30`, but a
frame-pointer backtrace skips it. Leaf functions with nothing to save have
no frame. When a function starts with a test that leads straight to a
return (`if (!p) return 0;`), the frame is made after that test.

## Link-time optimisation

With `-flto` the compiler stops after parsing: each function goes into the
object as IR (section `__MCC,__ir`; `.mcc.ir` in ELF), and its symbol is
defined at its record there (Mach-O: a one-instruction placeholder). Data is emitted as usual. When such objects reach the linker
(`mcc`, `mcc ld`, straight from source or from `.o` and `.a` files, mixed
freely with ordinary objects), they are merged into one object and compiled
there:

- functions are compiled callees first, so small functions are inlined
  across source files, `static` ones included;
- a function called from exactly one place in the whole program, and whose
  address is not taken, is inlined there up to a much larger size and gets
  no code of its own;
- functions that nothing reaches from the entry point, from ordinary
  objects or from initialised data are left out.

`-flto` objects can only be linked by mcc. Under `-mglibc` (x86-64 Linux,
where the system's `cc` does the final link) mcc reads its objects back,
compiles the IR ones as one and hands `ld` the result. Given them directly,
`ld` stops at "defined in discarded section `.mcc.ir`" (the section is
SHF_EXCLUDE); `ld -r` keeps the IR for a later mcc link. Functions with inline
assembly and weak definitions are compiled at once, not kept as IR
(tests/ltoglibc.sh, `make test-lto`). An archive member compiled with `-flto` is always loaded
(its unused functions are still dropped). The C library can be built this
way too (`libc/mklibc.sh` with `-flto -c`); `make` does not do so by default.

## Assumptions

`[[assume(e)]]` (C23), `__builtin_assume(e)`, `__builtin_unreachable()` and
`__builtin_assume_aligned(p, n)` say what holds where they stand; `e` is not
evaluated (one that writes or calls is ignored, with a warning). With the
branches a place is reached by, they give each integer value bounds, low bits
known to be zero and "a power of two" (src/opt.c, `opt_range`; device code can
add what it knows of `threadIdx` and the like with `opt_range_seed`). On
x86-64 at `-O1` and up: comparisons and branches the bounds decide go, a
division or remainder by a power of two of a value known not negative is a
shift or a mask, a division by a value assumed to be a constant or a power of
two is that constant's sequence or a shift by its `ctz`, a loop whose count is
assumed is unrolled like one whose count is written (tests/x64c/assume.c).
`MCC_NOASSUME=1` reads none, `MCC_NORANGEAPPLY=1` makes nothing of them.

`-fcheck-assume` (or, for one function, `[[mcc::check_assume]]` /
`__attribute__((check_assume))`) turns every assumption of host code into a
test where it stands and concludes nothing from it: a false one writes
`FILE:LINE: assumption failed: EXPR` to standard error and aborts
(`unreachable` and `aligned to N` stand for EXPR in the other two forms;
tests/x64c/assume_chk.c). The program otherwise computes what it computes
without the option.

## Profile-guided optimisation

    mcc -fprofile-generate -o prog-gen *.c    # every block counts its executions
    ./prog-gen typical-input                  # writes (or adds to) mcc.prof at exit
    mcc -fprofile-use -o prog *.c             # rebuild from the counts

`-fprofile-use=FILE` and the `MCC_PROFILE` environment variable of the
instrumented program name a file other than `mcc.prof`. Counts from several
runs add up. A function is matched by source path (as given on the command
line) and name, and its counts are used only if it still has the same number
of blocks; anything else compiles as if there were no profile. Programs that
leave through `_exit` or a signal write nothing, and instrumented processes
that exit at the same moment can lose each other's counts.

The counts drive three things (src/prof.c attaches them to blocks right after
parsing; `Block.freq` carries them through the passes and through `-flto`):

- layout: blocks are chained along the most-taken edges so the common path
  falls through, and blocks that never ran go to the end of the function;
- register allocation: spill weights come from real counts, not loop depth;
- inlining: call sites that never ran inline only trivial callees, hot ones
  (within 1/1024 of the busiest block; `-fhot-shift=N`) take callees of up to
  40 instructions (`-finline-hot=N`) where the usual limit is 12.

On mcc compiling itself, trained on that same job: 3.3% fewer cycles, 5.9%
with `-flto` as well (code grows 7% and 25%: the price of the hot inlining).

On ufsm under `-mglibc` (2026-11-15: its 78 single-thread CPU test lines,
cycles:u, best of two; trained on one pass of the same suite) neither pays:
plain 1016.9 G cycles, `-flto` 1062.6 (+4.5%: test_zcache +22%,
test_phase_interp +17%, one spatial-augment part -28%), `-fprofile-use`
1014.3 (-0.25%, per test -6% .. +8%), both 1034.4 (+1.7%). The instrumented
build ran ~32x slower. ufsm keeps both off under mcc.

## Floating point

Everything in this tree is built with `-ffast-math` - the compiler, the C library, mbox, the tools, the CUDA run
time - and code meant to be compiled by mcc should be written to be right under it. `make FP=strict` (or `FPFLAGS=`
before a `mk*.sh`) builds it all with IEEE arithmetic instead; both must pass every test. The rule covers host code
and device code alike (for the device, `--cuda-fast-math`; see the CUDA sections).

**What the options mean.** `-ffast-math` (and `-Ofast`) is the full set: `-fassociative-math` (sums and products
may be reordered: vector reductions), `-freciprocal-math` (`x / c` may be `x * (1 / c)`), `-fno-signed-zeros`,
`-ffinite-math-only`, `-fno-math-errno`, `-ffp-contract=fast` (`a * b + c` may be rounded once), and it defines
`__FAST_MATH__` and `__FINITE_MATH_ONLY__=1` (0 otherwise). `-funsafe-math-optimizations` is the first three, as
gcc's. `-fno-fast-math` takes all of it back. `-frounding-math` compiles every function as under
`#pragma STDC FENV_ACCESS ON`. `-fno-trapping-math`, `-fno-signaling-nans`, `-fcx-limited-range` and
`-fexcess-precision=` are accepted and change nothing (no operation traps, complex arithmetic is the plain formulas,
no value is kept wider than its type). mcc does not set flush-to-zero at start-up; a program that wants it sets
MXCSR itself (ultra does, first thing in `main`).

**The one rule that makes fast-math safe to live with:** the options license changes to *comparisons and
arithmetic* only. A value that is merely carried - assigned, selected by `?:`, loaded, stored, passed, returned,
or read as bits - is never changed and never "undefined", NaN and infinity included. (gcc mostly behaves this way;
clang does not: it may drop an infinity that flows through `?:`.) So under `-ffinite-math-only` the compiler may
decide `x - x` is 0 and `!(a > b)` is `a <= b`, but a NaN stored in an array is still there to be found. One kind
of comparison is exempt as well: a value against itself, or against an infinite constant, is a classification
test, and no option lets the compiler decide it (`FP_FINITE` in `src/ir.h`). Every transformation in the compiler asks the function's own bits (`Func.fp`: `FP_REASSOC`,
`FP_CONTRACT`, `FP_RECIP`, `FP_NSZ`, `FP_FINITE`, `FP_RN`; `src/ir.h`), never the options, and functions whose
bits differ are not put in line in one another.

**Classification tells the truth.** `isnan`, `isinf`, `isfinite`, `fpclassify`, `signbit`, `isunordered` and
`isless` ... `islessgreater` of `<math.h>` answer correctly for a caller built with `-ffinite-math-only`. The
library's `__isnan` ... `copysign` test the representation (magnitude against infinity's, as integers). In line,
`isnan`, `isinf` and `isfinite` are the exempt comparisons above (`x != x`, `x == ±inf`, `-inf < x < inf` with the
infinities made from their bits): the same answers, and a form the vectoriser has (a loop counting NaNs is 19 times
faster than with the integer form, which has no vector bit cast yet). Code of our own uses these names or the
bits, never a hand-written `x != x`, `x - x == 0`, a negated comparison to catch NaN, or `-x` to make a negative
zero: those are only safe here, not under gcc or clang.

**Strict regions.** A function whose results depend on IEEE arithmetic - a compensated sum, rounding by adding
2^52, an error-free product, a formula that defines a file format - says so, and is compiled that way under any
options. All spellings give the same thing, per function (a pragma inside a body makes that whole function strict):

    __attribute__((optimize("no-fast-math")))             gcc's; also "fp-contract=off", "fast-math"
    #pragma GCC optimize("no-fast-math")                   with #pragma GCC push_options / pop_options
    #pragma float_control(precise, on [, push])           clang's and MSVC's; (precise, off), (push), (pop)
    #pragma STDC FP_CONTRACT OFF                           contraction only
    #pragma clang fp contract(off) reassociate(off)
    #pragma STDC FENV_ACCESS ON                            strict, and the rounding mode and flags are live: nothing
                                                           inexact is computed at compile time, no operation is shared,
                                                           moved out of a loop or dropped, rint is a call each time

In this tree: `libc/src/mathimpl.h` (the whole math library), `strtod.c`, `f16.c`, `vm/fp.c`, `cuda/ptx.h` (the PTX
engine: a GPU's arithmetic operation by operation) and `cuda/cublaslt.c`. `tests/c/fpstrict.c` checks every
spelling at `-O3 -ffast-math`, and that the unmarked functions beside them are in fact fast.

**The compiler's own arithmetic decides nothing.** Constants are folded with integers (`src/sf.c`: IEEE binary32
and binary64 on bit patterns, checked against the machine on millions of operand pairs), hexadecimal constants are
rounded once the same way, and identities are read from the constants' bits. So mcc built with `-ffast-math`,
without it, or by `cc -Ofast` (whose start-up sets flush-to-zero) writes the same bytes: `make test-fastrepro`
(309 objects from a constant-heavy corpus), and the three-stage self-host is unchanged. `tests/c/fpconst.c` prints
60 awkward constants; they are gcc's and clang's.

What `-ffast-math` does to code today: vector reductions of sums, maxima and minima; fused multiply-add; division
by a constant or a loop-invariant as a product; `x + 0.0`, `0.0 - x`; `sqrt` in line. It does not yet reassociate
straight-line code or fold comparisons under `-ffinite-math-only`; code must not count on that.

## -O3

`-O2`, `-O3` and no option at all are one level: everything that makes code faster (`-O1` and `-Og`: the basic
passes; `-Os` / `-Oz`: what does not make code bigger; `-Ofast`: this with `-ffast-math`). Against the basic
pipeline it spends more:

- the value-numbering and control-flow passes repeat until nothing changes
  (3.5% more compile work for 0.4% less code on mcc itself);
- without a profile, block frequencies are guessed (loops run eight times;
  branch directions from the kind of test and what each side does, weights
  fitted to profiles of mcc itself, right for 63% of executed branches where
  the profile is right for 81%) and used like a profile's for layout and
  spill weights: 0.8% fewer cycles on mcc for 1.1% more code;
- loops are vectorised (src/opt_vec.c). The shape handled is a one-block
  loop whose memory accesses all move on by one element each time round,
  through an index (`a[i]`) or through pointers that are stepped (`*d++ =
  *s++`). The body may do element by element arithmetic (`+ - * & | ^`,
  negation and shifts by constants on 8 to 64-bit integers, `+ - * /` and
  negation on float and double, conversions between integers and floating
  point of the same width), compare elements and choose between values on
  the result (`a[i] > 0 ? a[i] : 0`), use values from outside the loop
  (also ones the loop re-reads from memory each time, such as the bound in
  `i < v->n`: the guard checks they are not among the elements written) and
  the loop counter itself (`a[i] = i * k`), and gather the elements into an
  integer sum or a running maximum or minimum (four vectors side by side),
  or bytes and shorts into an `int` sum. The loop may count with `i < n` or
  `i != n` (signed or unsigned), `while (n--)`, `while (n-- > 0)`, `do ...
  while (--n)`, or `p < end` / `p != end`. A copy of the loop working in
  16-byte vectors (two per iteration, four for sums) with NEON runs first,
  guarded by run-time checks that there are enough iterations and that the
  arrays written do not overlap the others; the original loop finishes the
  rest. Floating-point sums are vectorised only with `-ffast-math`, since
  adding in another order changes results.

`-fvec-report` says, for every candidate loop, whether it was vectorised and
if not, what stood in the way.

On such kernels (4096 elements) the gain is 4x to 18x, level with clang -O2:

                 mcc    mcc -O3   clang -O2
    saxpy        218       46        45  ms
    int sum      198       23        23
    int mul-add  259       60        57
    byte add     213       12        10
    double       203       92        91

The 128-bit values exist in the IR only after the vectoriser (type `v128`,
lane kind in `Ins.mem`); functions that have them are not offered to the
inliner. The register allocator never spills them (the pass limits how many
a loop may need).

## Building Linux

mcc is also a complete toolchain for building the Linux kernel (arm64) and a
user space for it, with no tool from the system involved:

    make tools                    the Linux and host C libraries, mbox and mvm, all compiled by mcc
    make test-tools               tests of the shell and the tools (rootfs/tests/box) and of the virtual machine (tests/vm)
    build/stage0/bin/             every tool by name; put only this on PATH

| needed by the build            | provided by                                                     |
|--------------------------------|-----------------------------------------------------------------|
| cross compiler, assembler      | `mcc` as `aarch64-linux-gnu-gcc` (GNU C dialect, ELF objects)   |
| linker with linker scripts     | `mcc` as `aarch64-linux-gnu-ld`                                 |
| ar, nm, objcopy, strip, objdump| `mcc` under those names                                         |
| make                           | `mcc make` (src/make.c): GNU make 4.3 work-alike with a job server |
| lex, yacc                      | `mcc lex`, `mcc yacc` (src/mlex.c, src/myacc.c): flex and bison work-alikes |
| host compiler (fixdep, kconfig, modpost, dtc, ...) | `mcc --hosted`: a POSIX C library over raw Darwin system calls |
| sh                             | `mbox sh` (rootfs/box/sh.c): a POSIX shell                             |
| a machine to boot the result   | `mvm` (vm/): an arm64 virtual machine, see below                |
| awk, sed, grep, find, bc, expr, xargs, sort, tr, cut, od, dd, cmp, diff, comm, sha1sum, sha256sum, install, rm, mkdir, mv, cp, ln, cat, ... | `mbox` (rootfs/box/): about eighty tools in one binary |
| tar, gzip, bzip2, zstd, xz, zip, unzip | `mbox` too, each written here from the format's description (below) |

`mbox` is built by `mcc --hosted` from the strict C89 sources in `rootfs/box/`. Its
shell runs the tools in the same process image after `fork` (no `exec`), runs
`#!/bin/sh` and `#!/usr/bin/awk -f` scripts itself, and takes `/bin/NAME` and
`/usr/bin/NAME` to mean its own tool when it has one. `mcc make` uses the `sh`
installed beside it for recipes. The host C library's `system` and `popen` use
the `sh` on PATH.

The archivers are mbox's own, both ways, and pass the data through in pieces, so a file of any size takes the
same memory (the format's window: 32 KB for gzip, a block for bzip2, up to 8 MB for zstd and xz as written here,
what the file asks for when reading):

| tool | writes | reads |
| --- | --- | --- |
| `tar` | ustar with GNU long names, sizes of 8 GB and more as GNU's binary numbers; `-z` `-j` `-J` `--zstd`, `-a` by the archive's name; `--exclude=`, `--owner=`, `--group=`, `--mtime=` | ustar, GNU and pax (`path`, `linkpath`, `size`); the compression is recognised from the archive's first bytes, also on a pipe; runs of zeros become holes; `--strip-components=`; a name with `..` is not unpacked |
| `gzip`, `gunzip`, `zcat` | deflate with hash chains, one Huffman code per block (`-0`: stored) | any deflate stream; several members; CRC and length checked |
| `bzip2`, `bunzip2`, `bzcat` | blocks of 100 to 900 KB, sorted by prefix doubling (slow: about 1.5 MB/s) | any bzip2 file but the "randomised" blocks of versions before 0.9.5; block and stream CRCs checked |
| `zstd`, `unzstd`, `zstdcat` | a small compressor of our own: hash-chain matches, Huffman literals, the predefined FSE tables for the sequences; a window of 512 KB to 8 MB by level, checksum always. About gzip's ratio, not the reference tool's | every valid frame: all block and literal kinds, all four table modes, repeated offsets, skippable frames, several frames, the checksum; windows up to 128 MB (the reference tool's limit without `--long`); no dictionaries |
| `xz`, `unxz`, `xzcat` | a small LZMA encoder of our own (the longest match or the last distance again, coded as it comes) in LZMA2 chunks; one block, CRC-64; dictionary 1 to 8 MB by level | LZMA2 with any `lc`/`lp`/`pb` and dictionary; several blocks and streams, padding; the checks none, CRC-32, CRC-64 and SHA-256, the headers, index and footer all verified; the BCJ and delta filters are refused by name |
| `zip`, `unzip` | deflate or stored (`-0`), directories with `-r`, symbolic links as links, Unix modes and times, zip64 when a member or the archive passes 4 GB; the archive is always written anew | stored and deflated members, zip64, data descriptors, modes, links, times; `-l`, `-t`, `-d DIR`, members by pattern; CRC and length of every member checked; a name with `..` is not unpacked; no encryption, no other methods |

A damaged or cut-short file is refused with status 1, and the file being written is removed. `tests/tools/arch.sh`
(`make test-rootfs-tools`, on an x86-64 Linux machine that has the usual tools) checks all of this against GNU tar,
gzip, bzip2, xz, zstd and Info-ZIP in both directions, with every level of theirs, cut and altered files, and with
`BIG=1` 5 GB through each compressor in a process limited to 300 MB, a 9 GB member in a tar and a 4.5 GB one in a zip.

Files between machines go through the ssh client's standard input and output (the transport stays Dropbear's; nothing
here does cryptography), by two tools of mbox:

- `msync [-a] [-r] [-l] [-p] [-t] [-v] [-n] [--delete] [-e SSH] SRC... DEST` is used as rsync is: a source that ends in `/`
  gives its contents, another gives itself; `[USER@]HOST:PATH` on either side; a file whose size and time are the
  source's is left alone; `--delete` removes from the directories copied what the source has not; `-n` says what would
  be done. It is not rsync and does not talk to one: it starts itself on the far side (`ssh HOST msync --server`;
  `--msync-path=` names it, `-e` or `MSYNC_RSH` the ssh command) and the two speak a protocol of their own: the
  source's list (kind, mode, time, size, name), back the numbers of the files wanted, then those files whole, each
  with an XXH64 of its bytes. A file arrives beside its place and is moved there when it is whole and its checksum is
  right; runs of zeros travel as their length and become holes. No block deltas (a changed file is sent whole), `-z`
  is taken and compresses nothing, hard links are not kept as such. Between two directories of one machine the two
  sides are two processes that talk the same way.
- `scp [-r] [-p] [-q] [-P PORT] [-i KEY] [-S SSH] SRC... DEST` speaks the old scp (rcp) protocol with the `scp -t` /
  `scp -f` it starts on the far side, which is what OpenSSH's and Dropbear's servers run, and is that far side itself
  (so another machine's `scp -O` can copy to and from the image). It does not speak sftp: a server that has no scp
  program is told apart (`it has no scp program to talk to`) and the status is 1. The image's `scp` is this one, not
  Dropbear's.

A transfer that is cut off goes on where it stopped: what arrived stays as `.msync.NAME.part`, and the next run
sends only the rest when the source still begins with those bytes (`--no-partial` to keep nothing). `-z` sends each
file as a Zstandard stream of our own; `--exclude`, `--include`, `--exclude-from` are rsync's first-match rules;
`--progress` / `-P` print how much, how fast and how long still for each file. Both sides must be the same msync
(the protocol is numbered and says so when they are not).
`tests/tools/sync.sh` runs both against a Dropbear server of ours on the loopback: trees with links, empty
directories, odd names and a 4.5 GB file that is nearly all hole, both directions, changes and `--delete`; scp
with ours on both sides, with OpenSSH's scp on the far side, and with OpenSSH's scp on the near side.

`patch` applies unified diffs (`diff -u`, `git diff`): `-pN`, `-R`, `-N`, `-d`, `-i`, `-o`, `--dry-run`; a hunk is looked
for where it says, then farther away, then with one or two outer context lines left out; new and removed files, a
patch that is in already, and hunks that fit nowhere (`FILE.rej`, status 1) are handled (`rootfs/tests/box/patch.sh`).

Beyond what a build needs, mbox has the tools one types in the first hour on a machine just reached (`rootfs/box/more.c`,
`rootfs/box/net.c`, `rootfs/box/sums.c`, `rootfs/box/sys.c`), each with the options people use with the usual tool of its name: `stty`,
`clear`, `reset`, `tput`, `tty`; `top` (`-b -n -d`, `M` / `P` / `q` at a terminal), `uptime`, `lscpu`, `pidof`, `killall`;
`chown`, `chgrp`, `mkfifo`, `sync`, `time`, `watch`, `tree`; `hexdump`, `xxd` (with `-r`), `strings`, `file`, `base64`,
`cksum`, `md5sum` / `sha1sum` / `sha224sum` / `sha256sum` / `sha384sum` / `sha512sum` with `-c`; `printenv`, `yes`,
`tac`, `nl`, `paste`, `split`, `column`, `more` (which is `less`); `ip addr|link|route` and `ifconfig` (they show,
they change nothing), `ping`, `nc`, `dmesg`, `mount` / `umount`, `getent`; `wget`, which is curl under wget's most
used options; and `rsync`, which only says that it is not here and what `msync` does instead. `tests/tools/gnu.sh`
runs those that GNU coreutils, util-linux and the like also have beside them (2,000 command lines, the same output
and status); `tests/tools/pod.sh` checks the rest, the terminal ones through a pseudo-terminal.

`grep` takes what GNU grep takes in daily use: `-E -F -i -v -w -x -c -l -L -q -s -n -b -H -h -o -Z -m N`, context
(`-A -B -C`, `-N`) with `--` between groups, `-r` / `-R` with `--include`, `--exclude`, `--exclude-dir`, binary files
(`-a`, `-I`), `--color`, the long names, options after the operands. `tests/tools/grep.sh` runs 785 command lines
through it and through this machine's GNU grep and wants the same output and status.

`date -d` and `touch -d` read a date as people write it (`2026-12-01 14:30`, ISO 8601 with a zone, `Dec 1 2026`,
`@SECONDS`, `yesterday`, `2 days ago`, `next month`); `date` has `-I`, `-R`, `--rfc-3339`, `-r FILE`, `%N`, `%:z`;
`touch` has `-t`, `-r`, `-a`, `-m`, `-h`, `-c`. `cmp` (`-s -l -b -n -i`) and `diff` compare blocks: files of any
size that are the same, or that differ when only that is asked (`cmp -s`, `diff -q`, `diff -r` over equal trees),
are never loaded. `tests/tools/gnu.sh` runs these beside GNU coreutils and diffutils (some 500 command lines).

`less` is a pager of our own (`rootfs/box/less.c`; `view` is `vi` read only): the input is read as far as the screen needs,
so the head of a long pipe shows at once; `-F` (what fits one screen is printed and that is all), `-R` (colour
sequences go through), `-X`, `-S`, `-N`, `-i` / `-I`, `+G`, `+N`, `+/PATTERN`, the options in `LESS` (git's `FRX`),
several files (`:n`, `:p`); searches with `/`, `?`, `n`, `N` (extended regular expressions, matches shown reversed);
`F` waits for more of a file that grows. `tests/tools/less.sh` types at it through a pseudo-terminal.

With linux-5.15 and busybox-1.36 unpacked on a case-sensitive volume, the
scripts in `linux/tools/` (not part of this tree) do the following; `jail.sh`
runs a build inside a sandbox that refuses to execute anything under `/bin`,
`/usr`, `/sbin`, `/opt`, `/Library`, `/System` or `/Applications`:

    sh linux/tools/jail.sh linux/tools/mb7.sh -j10       kernel: 17 s on ten cores
    sh linux/tools/jail.sh linux/tools/bbmake7.sh -j10   busybox: 5 s
    build/stage0/bin/sh linux/tools/boot7.sh             root file system (the kernel's gen_init_cpio), then mvm

Both builds give the same generated files as builds that use the system's
make, shell and tools (GNU make, flex, bison, Apple's sh, sed, awk, ...), bar
the time stamps. The kernel boots in mvm into the busybox built the same
way and runs a script of about sixty commands; the output is what qemu shows. The whole is repeatable with
`MCCDIR=build/stage2`, the toolchain compiled by itself; `make bootstrap` and
`make test-tools` also pass when run by `mcc make` and `mbox` inside the sandbox.

### mvm

`mvm` (vm/, 5200 lines of C89, built by `mcc --hosted`) is the machine the
kernel runs on: RAM, up to eight CPUs, a GICv2, a PL011 console on the
terminal, the generic timers, PSCI and virtio devices, described to the guest
by a device tree that mvm writes itself. It takes qemu's spelling of the
options it shares with it:

    mvm [-m megabytes] [-smp cpus] [-accel hvf|emu] -kernel Image [-initrd file] [-append "command line"]
        [-disk image]... [-net] [-fwd hostport:guestport]... [-share dir | -share-ro dir] [-rng] [-vcon]
        [-gpu] [-res WxH] [-headless] [-screenshot file] [-play script] [-d]

There are two CPUs behind it. `-accel emu` interprets A64: EL0 and EL1, the
stage-1 MMU with a software TLB, exceptions, system registers, exclusives,
scalar floating point and the Advanced SIMD subset that compilers emit for
plain C. It counts time in executed instructions and skips ahead when the
guest idles with nobody at the keyboard, so a run is repeatable to the
instruction; it does about 70 million instructions a second and boots the
kernel to the end of the busybox script in under two seconds. `-accel hvf`
runs the guest on the real CPU through Hypervisor.framework, the macOS
counterpart of KVM, and comes back to mvm for devices, PSCI calls and
idling. The default is hvf when the host permits it, else emu. Ctrl-A x
leaves an interactive session.

With `-smp N` the guest has N processors, started through PSCI. Under hvf
each is a thread of the host (the pthread functions come from libSystem like
the hypervisor's), and one lock guards the devices. The interpreter runs them
in turn on one thread, 20000 instructions at a time, so a run with several
CPUs is still repeatable.

The devices are virtio ones behind the MMIO transport (vm/virtio.c):

- `-disk FILE`: a disk (`/dev/vda`, ...) kept in a file of the host.
- `-net`: a network card, with the network behind it in vm/net.c. The guest
  is alone on 10.0.2.0/24 as 10.0.2.15 (DHCP says so); mvm answers ARP and
  pings to the gateway 10.0.2.2, and carries the guest's TCP connections and
  UDP packets over ordinary sockets of the host, so nothing needs privilege.
  10.0.2.2 is the host's loopback, 10.0.2.3 the name server of the host's
  /etc/resolv.conf, port 7 of the gateway echoes. `-fwd 8080:80` makes port
  8080 of the host's loopback reach port 80 of the guest.
- `-share DIR`: a directory of the host, by the 9P2000.L protocol (vm/p9.c):
  `mount -t 9p -o trans=virtio,version=9p2000.L host /mnt`. Names cannot
  leave the directory and the host follows no symbolic links for the guest.
- `-rng`: entropy from the host's /dev/urandom (`/dev/hwrng`).
- `-vcon`: a virtio console (`console=hvc0`) in place of the PL011 one.

- `-gpu` (or `-res WxH`): a screen, a keyboard and a pointer (vm/gpu.c:
  virtio-gpu in two dimensions, virtio-input), shown in a window (vm/gui.c).
  The window is Cocoa's, opened from C89 through the Objective-C runtime
  with `-framework Cocoa`; closing it or Command-Q turns the machine off.
  `-headless` leaves the window out, `-screenshot FILE` writes the screen
  as a BMP at the end, and `-play FILE` feeds a script of key presses,
  pointer movements and screenshots, which is how the screen is tested.

On that screen Linux shows its console (`console=tty0`), or `mdesk` (rootfs/desk/,
700 lines of C89 built by mcc for Linux): a desktop that draws on /dev/fb0
with the kernel's console font, with windows to drag, raise and close, a
terminal running the shell on a pseudo-terminal, and a system monitor.
`linux/tools/desk.sh` boots into it; `linux/tools/desktest.sh` drives it
without a window on both kinds of CPU, typing a command into its terminal.

`linux/tools/devtest.sh` boots a kernel that has the drivers with two CPUs
and all five devices on both kinds of CPU and compares what the guest
reports: a file system made, filled and remounted on the disk; files created,
renamed, linked and removed in the shared directory; a DHCP lease, pings,
three megabytes through a TCP connection and back, a refused connection.

Using the hypervisor took two additions to mcc's Mach-O linker, since an mcc
program otherwise imports nothing: `-framework NAME` (or `--dylib=PATH`) loads
a library and binds the symbols left undefined to it through stubs, and
`--entitlement=KEY` puts an entitlement into the ad-hoc code signature.

`tests/vm` is a bare-metal guest, built with mcc's cross tools: batches of
about 300 instruction forms run on pseudo-random inputs and folded into one
number per batch, then exceptions, the timer and interrupt controller, and a
visit to EL0 behind page tables with permission faults. `make test-tools` runs
it on both CPUs, and the interpreter must print what the real CPU prints.

What is still the system's: the kernel that all of this runs on (and its
Hypervisor.framework when `-accel hvf` is used).
Not in mvm: floating-point exception flags and rounding modes other
than to-nearest, the SIMD instructions mcc does not generate; IPv6, IP
fragments and listening on other than the loopback address; owners, device
nodes and extended attributes in the shared directory (files are root's);
3-D acceleration, the hardware cursor and resizing of the screen.
mcc passes and returns structures of floating-point members its own way, not
the platform's, so such calls into system libraries need a detour (vm/gui_arm64.s).
Limits: the hosted library has no signal handlers and its local
time is UTC; `bzip2` only compresses; `bc` is integer-only; the shell has no
job control, aliases or interactive mode; busybox's documentation targets want
perl's pod2text, which is absent (the makefile ignores that).

## Threads, thread-local storage and atomics

For Linux programs (`--target=aarch64-linux-gnu`) the compiler and its C
library support threads. `make test-threads` runs tests/thr in mvm, on the
real CPU with four processors and on the interpreter with two.

Atomics. `_Atomic` (qualifier and `_Atomic(T)`), `<stdatomic.h>`, and the GNU
`__atomic_*` and `__sync_*` built-ins work for objects of 1, 2, 4 and 8 bytes
on every target. Reading or assigning an `_Atomic` object, `++`, `--` and the
compound assignments are atomic and sequentially consistent, as C11 requires.
In the IR an atomic operation is an `OP_CALL` flagged `IF_ATOMIC` whose
"callee" is a constant naming the operation, the size and whether the order
is relaxed; the back end expands a load to `ldar`, a store to `stlr` and
everything else to an `ldaxr`/`stlxr` loop (ARMv8.0: no LSE instructions, no
library calls). Relaxed loads and stores are plain ones. Operators that the
loop cannot do in one instruction (`*=`, shifts, floating point, `_Bool`) are
a compare-and-swap loop. Not atomic: `_Atomic` structures and anything not of
those four sizes (accepted, and accessed plainly). The weak compare and
exchange is the strong one; acquire and release are sequentially consistent.

Thread-local storage. `_Thread_local`, `thread_local` and `__thread`, static
or extern, at file or block scope, go to `.tdata` and `.tbss`. Only the
local-exec model exists on arm64 (everything is linked statically there; x86-64 Linux has the others, see
"Dynamic linking"): the address is
`OP_TLS`, which becomes `mrs x, tpidr_el0` and two `add`s with the
`TLSLE_ADD_TPREL_HI12` and `LO12_NC` relocations. The linker lays the two
sections out as one `PT_TLS` segment and resolves the offsets for variant 1
(the thread pointer, a 16-byte block, then the image at its alignment).

Threads. libc/linux has `<pthread.h>`, `<semaphore.h>` and `<sched.h>`:
threads (made with `clone` on stacks from `mmap` with a guard page; one
mapping holds guard, stack, the thread's descriptor and its thread-local
data), mutexes (normal, recursive, error checking; timed), condition
variables, read-write locks, barriers, once, keys with destructors, spin
locks, semaphores, all on futexes. `errno` is per thread. The library takes
its own locks only once a second thread has been made: `malloc` keeps a small
cache of free blocks per thread and locks the heap behind it; every stream
has a recursive lock (`flockfile`); `rand`, `atexit`, `getenv`/`setenv` and
the stream table have one each. Missing: cancellation (`pthread_cancel`
fails with ENOSYS), `<threads.h>`, robust and priority-inheriting mutexes,
process-shared objects; `strtok`, `asctime` and their kind keep static state.

## Third-party libraries for Linux programs

`rootfs/mkulibs.sh MCC DIR` (or `make ulibs`) builds, with mcc and the tools in `DIR/bin` only, the libraries a
larger Linux program such as ufsm links, and installs them in `DIR/linux/ext/include` and `DIR/linux/ext/lib`:

| library | from | notes |
| --- | --- | --- |
| `libz.a` | zlib 1.4 | |
| `libzstd.a` | zstd 1.5.7 | no assembly; `ZSTD_MULTITHREAD` (with `THREADS=0`: one thread, and a request for workers is accepted and ignored) |
| `libblosc.a` | c-blosc 1.21.6 with lz4 1.9.4 inside | codecs blosclz, lz4, lz4hc, zlib, zstd; generic (scalar) shuffle |
| `libjpeg.a` | libjpeg-turbo 2.1.5.1, plain C | the libjpeg v8 API, as Debian and Ubuntu build it |
| `libcurl.a` | curl 8.11.0 | HTTP/1.1 and HTTPS; no HTTP/2 (asking for it is accepted and gives HTTP/1.1); IPv4; BearSSL is inside, so `-lcurl` is enough |
| `libbearssl.a` | BearSSL 0.6 | curl's TLS (1.0 to 1.2); certificates are checked against `/etc/ssl/certs/ca-certificates.crt` in the guest |
| `libcrypto.a` | `libc/ext/crypto` (ours) | only `openssl/evp.h`'s digest calls, over our own SHA-256 |
| `xxhash.h` | xxHash 0.8.3 | header only; compiles as it is, in its scalar path |

    sh libc/ext/fetch.sh                     # download, check sha256 (libc/ext/SOURCES.txt), unpack under build/ext
    make ulibs && make test-ulibs            # THREADS=0 make ulibs: zstd, blosc and curl without pthreads
    mcc --target=aarch64-linux-gnu prog.c -lcurl -lblosc -lzstd -ljpeg -lcrypto -lz    # the driver looks in DIR/linux/ext by itself

Nothing of the libraries' own build systems is run: the config headers are written by hand (`libc/ext/jpeg`,
`libc/ext/curl`), the file lists are in the script, and the few source changes are `sed` lines there (each
checks that it applied). `tests/ulibs.sh DIR` builds `tests/ulibs/t_*.c` and runs them in one boot of mvm:
round trips, streams and images made by the Mac's tools (`tests/ulibs/gen.py`), SHA-256 and XXH3 vectors,
and libcurl's easy, multi and share interfaces with range requests over HTTP and HTTPS against a small
server of our own (`tests/ulibs/tls_server.c`). The guest has no clock: a program that checks
certificates needs the date set first (`date -s @SECONDS`).

## CUDA: a PTX backend and a CPU run time

mcc compiles CUDA sources (`.cu`) by itself: the host part to arm64 as usual, the device part to NVIDIA's
PTX, which is kept as text inside the object file. No NVIDIA software is involved, and the PTX has never
been given to NVIDIA's assembler or a real GPU: what runs it is our own, `cuda/`, **mcuda**, a replacement
for `libcudart` and `libcublasLt` whose one device is the CPU, interpreting the PTX.

    make cuda && make test-cuda              # cuda/mkcuda.sh: headers to DIR/cuda/include, libraries to DIR/cuda/lib64
    mcc elf nvcc -O3 -c kernels.cu -o kernels.o      # the driver under nvcc's name: nvcc's own options are accepted
    mcc elf gcc main.o kernels.o -L DIR/cuda/lib64 -lcudart -lcublasLt -lstdc++ -lm -lpthread
    mcc --hosted -isystem DIR/cuda/include -include DIR/cuda/include/mcuda_device.h k.cu DIR/host/cuda/lib/libmcuda.a   # on the Mac

**The language.** A `.cu` file is read as a subset of C++ (`opt_cxx` in `src/parse.c`), chosen by what
real kernels use: function and class templates (kept as tokens and instantiated on use, with deduction,
defaults, non-type parameters, overloads picked by conversion cost), references, lambdas (inlined),
`constexpr` functions and variables evaluated at compile time, constructors with member initialisers,
static member functions and nested types, default arguments, `auto`, namespaces (transparent),
`extern "C"`, `std::lock_guard`, brace initialisation in assignments and returns. There are no
exceptions, no virtual functions, no destructors beyond lock guards, no standard library beyond the few
headers in `cuda/devinc`. A function that is called but not declared is an error.

**Device code.** `__global__` and `__device__` functions are compiled to SSA like any other and then
written by `src/ptx.c` instead of the arm64 backend: one PTX register per value, structured memory as
`ld`/`st`, calls as `call.uni`, `__shared__` variables as `.shared`, the mathematical library as PTX
instructions where there is one and as calls of run-time functions (`__mcuda_expf`) where not. Inline
assembly in device code is PTX (`asm("popc.b32 %0, %1;" : "=r"(r) : "r"(x))`), and that is how
`cuda/devinc/mcuda_device.h` (included before every `.cu` file) defines what nvcc knows without a header:
barriers, warp shuffles and votes, atomics (`atom.*`), bit operations, rounding-mode arithmetic,
`cuda_fp16.h`'s half type over `_Float16`. A launch `k<<<grid, block, shared, stream>>>(args)` becomes a
call of `__mcuda_launch(&module, "name", grid, block, shared, stream, argv)`. A variable at file scope
that device code reads is the host's object: the module carries a table of such names and addresses.
On Linux every object also puts its module's address into the section `mcuda_modules`, which the run
time walks, so that a kernel may be launched from another translation unit than the one that defines it.
Device code is never vectorised.
`__CUDA_ARCH__` is defined for the whole unit (860, or from nvcc's `-arch=sm_NN` / `-gencode`), because a
unit is read once, not once for each side as nvcc does; so a function for both sides takes its device
form, and host code can come to call what nvcc reserves for the device. The atomic functions therefore
work on the host too (as the plain operation): they ask `__builtin_mcuda_device()`, which the PTX
backend answers with 1, dropping the other arm, and the arm64 backend with 0. PTX assembly that ends up in
the host's copy of a function for both sides traps if it is reached.
The PTX is written with the interpreter in mind: a comparison is computed where its result is used,
blocks fall through, `threadIdx` and its like are read from their registers, and a value carried round a loop
shares a register with its next value where that needs no liveness analysis.
A product and the sum it feeds become one `fma` (nvcc's `-fmad`, on unless `-fmad=false`), by the rules a
real GPU was found to follow (NVIDIA's PTX compiler fuses too, so its PTX does not tell): a product is
fused when every use of it is an addition or subtraction in its own block, straight or negated; of two
products in one sum, the one LLVM's reassociation ranks lower; and a sum of floats made in double and
narrowed at once is a float sum. `cuda/tests/cuda/fmad.cu` has 36 shapes of this, bit for bit as the GPU has
them. A product and its sum in different blocks (nvcc first turns small branches into selects) are not fused.

**The run time** (`cuda/`, strict C89 like the rest): `ptxparse.c` reads PTX into a compact code,
`ptxexec.c` and `ptxops.c` interpret it: the threads of a block are run in turn, each until it ends or
must wait for the others (a barrier, a warp-synchronous instruction), and blocks are spread over host
threads. `rt.c` is the `cuda*` API (device memory is host memory, streams and events are bookkeeping),
`driver.c` the `cu*` driver API, `cublaslt.c` the matrix products of cublasLt, `algo.c` sorting. The
device presents itself as an RTX 3090 (sm_86). A thread that goes wrong stops the launch with a message
naming the kernel, the block and thread, and the line of the PTX.

The sums of a floating-point `mma` are made in double precision and rounded to the nearest once, which is
closer to the true sum than a GPU's: the hardware cuts every term and the result toward zero, and how it
cuts differs between its generations, so portable programs cannot depend on those bits. With
`MCUDA_MMA_HW=1` in the environment (or `mc_mma_hw(1)` of `cuda/mc.h`) the engine makes them bit for bit as
an sm_120 device does, in every floating-point shape: f16, bf16 and tf32 operands, f32 and f16 sums, e4m3,
e5m2, and the block-scaled kinds (mxf8f6f4 with e4m3, e5m2, e2m3, e3m2 and e2m1 elements, mxf4, mxf4nvf4).
`cuda/tests/cuda/mmahw.py` states the model, `cuda/tests/cuda/hw/mma.txt` holds the 18688 words of the device it
was found from, and `h_mma.ptx` runs them all. It costs time: a loop that is all m16n8k16 of f16 runs 2.2
times as long (the other shapes, rare in practice, go through C and are slower still). Without the switch
only what costs nothing is the hardware's: a NaN is 0x7fffffff and a zero sum is +0. Sums with an infinity
or a NaN among the terms are the same in both modes. (`MCUDA_MMA=0` is something else: it turns off the
assembly routines for these sums, for testing.)

**Tests.** `cuda/tests/cuda.sh DIR`: PTX files run by the engine against expected output (`g_*.ptx` were
generated from reference semantics by `cuda/tests/cuda/gen.py`), the run time's C interface, a whole CUDA
program, and `diff.cu`, in which the same functions (integer and floating arithmetic of every width,
conversions, NaNs, halves, control flow, structures, arrays, bit operations) run as device code and as host
code and must agree, with warp operations and atomics checked against their definitions; on the Mac and in
a Linux guest.
The programs that are plain CUDA have their expected output from hardware: `cuda/tests/cuda/gpu.sh` builds them
with NVIDIA's nvcc on a machine with a GPU (`CUDA_SSH="ssh ..."`) and compares, or with `UPDATE=1` writes
the `.exp` files; mcc's build of the same source on mcuda must then print the same. Each is small and aimed
at one thing programs need: `fmad` (fusing), `tc` (tensor cores as inline PTX: `mma` of fp16, bf16, tf32 and
int8, `ldmatrix`, `cp.async`), `mx` (e4m3 / e2m1 conversions and the block-scaled `mma` of sm_120a), `intr`
(some 60 functions with one right answer summed over special and random operands, the approximate ones held
to a few units in the last place, shuffles, reductions and votes of a warp, atomics), `lt` (cublasLt
products of every type and layout used), `api` (streams, events, asynchronous and two-dimensional copies,
page-locked and managed memory, large shared memory, the errors of impossible launches), `cxx` (templates,
`if constexpr`, lambdas, records by value, vector types), `shared`, `symbol`, `diff`. An RTX PRO 4000
Blackwell (driver 595, CUDA 13.2) gave the present expectations.

**ufsm.** The reason for all this was building [ufsm](https://github.com/SuperOptimizer/ufsm) (160 C23
files, 165 CUDA files, about 2500 kernels) unmodified, with `mcc make` driving its own Makefile:

    sh libc/ext/fetch.sh && make tools ulibs cuda
    mcc make -C ufsm ARCH=86 CCACHE= HOSTCC="mcc elf gcc" NVCC="mcc elf nvcc" CUDA=DIR/cuda
         # with `ld` -> `mcc elf ld` and a pkg-config that prints the -I and -l of DIR/linux/ext on the PATH

The binaries run in mvm on our kernel and libc. For that the C side of the compiler learned what
ufsm's C23 uses (`[[gnu::...]]` attributes, `constexpr`, `nullptr`, `typeof`, multi-dimensional variable length arrays that are given back at the end of their scope,
`thread_local`, atomics, `#pragma once`, `__builtin_*g` bit functions), and the Linux libc `rand()` gives
the GNU library's sequence, which tests with fixed seeds depend on.

### On the GPU of a Mac

On macOS the run time uses the Mac's own GPU through Metal (`cuda/metal.c`, `cuda/msl.c`; `cuda/mkcuda.sh` builds the
host library with `-DMC_METAL`). It is not a second run time: the same `libmcuda.a`, in which

- device memory comes from one arena that Metal sees without a copy (`cudaMalloc`, `cudaMallocManaged`, module
  globals);
- a kernel's decoded PTX is translated to the Metal Shading Language at its first launch and compiled by the
  system; grid and block become thread groups and their threads, `__syncthreads` a thread-group barrier, shared
  memory thread-group memory. Branches are written as ifs and loops where they have that shape, otherwise as a
  switch in a loop;
- what Metal cannot express runs in the CPU engine on the same memory, kernel by kernel, with one line on stderr
  that says why: double precision, the warp-synchronous instructions (shuffles, votes, `mma`), 64-bit `atom`,
  arithmetic on halves, rounding modes other than to nearest, `printf`;
- launches are queued and not waited for. What is queued has run before any function of the run time reads or
  frees device memory or returns the last error, and in `cudaDeviceSynchronize` / `cudaStreamSynchronize`, which
  return the error of a kernel that failed, as on any GPU. A program that reads `cudaMalloc` memory through the
  pointer without one of these sees what was there before. While managed memory is allocated every launch waits;
- `cublasLtMatmul` on floats and halves in device memory (any mix, transposes, batches, bias and ReLU, beta with
  C) is computed on the GPU by Metal Performance Shaders between two kernels of ours, queued like a launch;
  smaller products and the other types by Accelerate's `sgemm`. Neither adds in the order `cublasLt.h` gives, so
  results differ from the CPU's in the last bits (`MCUDA_BLAS=exact`: the CPU's loop).

Float results follow Metal's mathematical library and not the CPU engine's bit for bit; `erf`, `expm1`, `log1p`,
`cbrt`, `hypot` and `fdim`, which Metal has not, are the translation's own, within a few units in the last place.
The Neural Engine is not used: it runs whole networks that Core ML has compiled, not a kernel or a product.

    MCUDA_BACKEND=cpu|metal   cpu: never the GPU; metal: a kernel that cannot run there is an error
    MCUDA_VERBOSE=1           the device, and each kernel as it is compiled
    MCUDA_METAL_ARENA=n       megabytes of the arena (default: the largest buffer the device allows)
    MCUDA_METAL_SRC=dir       the Metal source of each kernel, to dir/NAME.metal
    MCUDA_METAL_CHECK=0       no check of device accesses against the arena's bounds
    MCUDA_METAL_ASYNC=0|1     0: every launch waits; 1: launches are queued also while managed memory is allocated
    MCUDA_METAL_STRUCT=0      every function with the switch in a loop
    MCUDA_BLAS=exact|accelerate|mps, MCUDA_MPS_MIN=n   which library multiplies, and from how many multiplications the GPU

On an M4 (`LINUX=0 sh cuda/tests/cuda.sh build/stage0`: 87 of 90, the three that fail fail on the CPU of a Mac too:
`h16rt`, `lfacts`, `lfbad`): a 256^3 stencil kernel 2.6 to 2.9 ms a launch (at 128^3 the CPU engine took 496 ms a launch, the GPU 2.7); a
launch that does next to nothing 0.04 ms; `cublasLtMatmul` of halves 1.5 to 2.7 TFLOP/s on products of a ViT's
size; `bench/gpu/vitblock.cu`, one ViT block of 1024 tokens, 768 wide, 12 heads, 12.5 ms (the CPU engine at a
sixteenth of the size: 963 ms against 2.8). `make tools` does not build on macOS yet (mbox and desk want headers
Darwin's C library lacks): `sh libc/mkhostlibc.sh`, `sh cuda/mkcuda.sh` and the tests are run directly.

### On a real GPU

`cuda/hw` is a second run time with the same interface to compiled code (`__mcuda_register`,
`__mcuda_launch`) that hands mcc's PTX to NVIDIA's driver: it opens `libcuda.so.1`, links the modules of the
units that share device functions or objects together with a library of device functions (`cuda/hw/dev`,
compiled by mcc to PTX), keeps the compiled result in `~/.cache/mcudahw` (`MCUDA_CACHE`), launches with
`cuLaunchKernel`, and forwards cublasLt to the real library. A unit compiled with `mcc --cuda-sass=own` (or
any program run with `MCUDA_SASS=own`) gets its kernels' code from our own assembler instead, `sass/` built
into the run time, and the driver only loads and launches it (`sass/docs/sass-sm120.md` section 4e; x86-64 Linux,
sm_120; a kernel our assembler refuses is given to the driver's compiler instead, and said so, unless
`MCUDA_SASS_STRICT=1`, which stops there; each logged to stderr and appended to `MCUDA_SASS_FALLBACKS` when set). `MCUDA_VERBOSE=1` reports what is compiled and
every error, with `MCUDA_TRACE=1` every launch. The driver is a shared library of the GNU C library, so
programs for it are built in the compiler's glibc mode on x86-64 (below). What a GPU insists on and a CPU
does not, and the code generator therefore observes:

- a load or store must be aligned to its width: block copies and clears carry the alignment of their type
  and use nothing wider (a long one is a loop in place);
- memory of the host is not the device's: a structure too large for registers is passed to a kernel by
  value (`.param .align 8 .b8 p[n]`, copied into the kernel's frame), not as the address of the caller's
  copy as between host functions;
- `-use_fast_math` (`--cuda-fast-math`) is honoured as nvcc does it: single precision operations flush to
  zero (`.ftz`), divide and take square roots with the approximate instructions. It goes further than nvcc:
  a device function (not one that is host code as well) is compiled as with `-ffast-math`, every liberty
  taken (no NaN or infinity, the two zeros alike, sums reordered, reciprocals), so `x < y ? x : y` is
  `min.f32`; the host code of the unit keeps what `-ffast-math` and its parts say.

ufsm (ARCH=120, sm_120a block-scaled tensor cores included) built this way on an RTX PRO 4000 Blackwell
trains, resumes and predicts: its `tests/test_pipeline_cli.py` passes, a prediction from a given checkpoint
is byte for byte that of the nvcc build, and with the input built on the host (`--gpu-input 0`) so are the
losses of the first training steps. Where it is not identical: the choice of which of two products a sum is
fused with follows nvcc in the cases the tests cover, not in all (one voxel in 4096 of an augmentation
kernel differs by one unit of a half float), and the device's mathematical functions are mcc's own, not
NVIDIA's. `cuda/tests/cuda/gpumcc.sh` runs the tests of `cuda/tests/cuda` this way.

**Speed of device code.** What a kernel costs on the GPU is decided by how many registers each thread needs
and how much of its state stays in memory, so device code is treated differently from host code:

- `#pragma unroll` (optionally with a count) is done in the parser: the tokens of the loop are kept and read
  once for each value of the counter, which is a constant while they are read; a loop whose condition is not
  constant then stays a loop. Short `for` loops that count to a constant are unrolled the same way unasked
  (at most 32 times, and 600 instructions as measured by reading the body once into blocks that are never
  run), as nvcc does; a loop that starts at `threadIdx` is unrolled as guarded copies whether or not the pragma stands before it (with the
  pragma it used to stay a loop, silently: ultra's `mm_k`), and device code is told when a `#pragma unroll` leaves a loop
  (`cuda/tests/cuda/tidunroll.cu`);
- the launch facts of a `[[mcc::static]]` kernel's instance (what the front end finds to be the same number at
  every launch of it: grid x y z, block x y z, shared bytes) are used by the PTX back end: `gridDim` / `blockDim`
  members that are facts are those numbers before the kernel is optimised (a division by `blockDim.x` is a shift),
  `threadIdx` / `blockIdx` are known to be below them, `.maxntid` is the block when all three are facts, and the
  entry carries the line `// mcuda-facts MASK: grid X Y Z block X Y Z shared N` (`cuda/tests/cuda/lfacts.cu`;
  `MCC_NOLAUNCHFACTS`: off). Both run times read that line (`cuda/facts.h`) and stop the program at a launch that
  differs, naming the kernel and the numbers (`cuda/tests/cuda/lfbad.cu`: a row read twice at the launch with two answers);
- `__restrict__` on the pointer parameters of kernels and device functions is honoured as on the x86-64 host (the
  optimiser's object roots, `alias_prepare` in `src/opt.c`): a store through another pointer does not make what
  was read or written through a restrict parameter be read again (`cuda/tests/cuda/restrict.cu`; `MCC_NODEVRESTRICT`:
  off). On ultra's kernels as they stand it changes next to nothing (conv.cu: 10 instructions of 46,867);
- `__builtin_assume(e)` is accepted (host C, C++ and device code; `e` is not evaluated, and nothing is concluded
  from it yet), and `__builtin_trap()` in device code is the PTX instruction `trap` (it was a call of `abort`,
  which no device code defines). A trap ends the kernel and with it the context: on a card the launch and every
  later call return error 719 and nothing on the device can be read afterwards, so it is no way to report
  anything (`cuda/tests/cuda/assume.cu`, `cuda/tests/cuda/trap.cu`);
- local arrays and structures that are only read and written at constant places are split into one local
  per place (`opt_split` in `src/opt_ssa.c`), which the ordinary promotion then turns into values; a place
  read as a float and written as an integer is converted with a move between register classes (`OP_BITCAST`);
- loop-invariant code is not moved out of loops (the GPU's assembler moves what is worth it; values hoisted
  out of a kernel's outer loop are alive through all of it and made the assembler spill kilobytes per thread);
- the address of a local or a global object is computed where it is read, and a constant added to an address
  is folded into the load or store;
- a kernel's parameter that is a structure arrives as doublewords that are values, put together in a local
  that is split like any other, so its members are registers and not loads from a copy on the stack; a load
  through a reference bound to one of several locals (`c ? a : b`) becomes the choice between what each
  holds (`select_loads`), since the chosen address would keep them all in memory;
- an address in shared memory (a `__shared__` object's plus or minus whole numbers) is worked out in 32 bits
  from the low halves of its indices and read with `ld.shared`/`st.shared`, as nvcc does: a 64-bit register
  costs a thread two, and the kernels that keep their tiles in shared memory needed four times as many;
- a 64-bit division whose operands both fit 32 bits is done as a 32-bit one (tested where it runs), and a
  branch around a few cheap instructions becomes a select more readily than in host code;
- a kernel's pointer parameters are addresses of global memory, and so is what is reached from them by adding
  whole numbers or choosing: loads, stores and atomic operations through them say `global` (an atomic add on
  memory of unknown kind is a test of the kind and a loop);
- a structure by value handed to a function that is put in line is copied to a local that is split, and a place
  wider than the alignment of the memory it is copied from is cut into whole numbers that can be read there;
- the 64-bit product of two 32-bit numbers (an index times a size) is one `mul.wide`, a choice of the smaller
  or larger of two numbers is `min`/`max`, a 32-bit division by a constant multiplies with `mul.hi`, and
  `a && b` on two cheap tests is one branch;
- sums are put in the order that lets them share: `c ? x + j : x + k` is `x + (c ? j - k : 0) + k`, a constant
  in a sum goes to the outside of it, and out of an `int` index of a pointer (`p[i + k]`: an `int` sum does not
  wrap), where it becomes part of the address;
- the pair of halves (`__half2`) is multiplied and added as the pair it is (`fma.rn.f16x2` and the like);
- pointers inside a kernel's structure parameters are of global memory too, and the inference starts at the
  pointer parameters, so that a number counted up from 0 is never taken for one; `__ldg` is the read of memory
  that nothing writes (`ld.global.nc`, of two and four numbers at once for the vector types), and a local
  object's memory is read and written as local (`ld.local`, `st.local`);
- a branch whose arms hold only arithmetic becomes selects also when the arithmetic is a call that is one PTX
  instruction (`fmaf` and the like) or is itself a select, so `c ? (g ? fma(...) : x) : 0` is two selects and
  no branch; `and`/`or` of comparisons stay in predicate registers (`and.pred`) and are not made numbers first;
- what is known about how large a number can be (`umax_of`: masks, shifts, small products) lets
  `(long)(x + k)` be `(long)x + k`, with `(x + k) * c` multiplied out, so addresses that differ by a constant
  share one sum and the constant is part of the address; sums are kept in one operand order, and the value
  numbering also numbers what its own folding creates;
- a whole number that is cheap to work out and is made in one block and read in another is worked out again
  where it is read, so that it holds no register in between: always when it is a value plus, masked by or shifted
  by a constant (`xrem_mark` in `src/ptx.c`), and when it is a small tree of sums, products, shifts and selects
  whose leaves are alive at every place it is read in any case (`xrem_live`: liveness of those leaves only).
  Once per stretch of code without a label. A kernel's per-thread constants (row offsets, addresses of its
  rows) otherwise each hold a register through the main loop, and the assembler spills: the producer loop of
  the weight-gradient kernel had 75 registers' worth of them against nvcc's 36 and was 23% slower for it.
  Addresses in shared memory are left alone. `MCC_NOXREM=1` turns all of this off, `=3` the trees, `=2`
  all but the widening of 32-bit numbers;
- a load through `c ? &a : &b` is always the choice between two loads, whatever else is done with `a` and `b`
  (the two are read where the load stood);
- a float rounded to a 16-bit float and then stored as one is rounded once.
- `extern template` is honoured, so a unit does not instantiate again the kernels another unit provides.
- device functions are inlined up to 300 IR instructions and 400 blocks (`-finline-dev=N`, `-finline-devblk=N`,
  `MCC_INLINEDEV`, `MCC_INLINEDEVBLK`; it was 12 / 48, as for the host): a call left in a kernel passes its arguments and an
  object whose address it takes through local memory (ufsm's training kernels: 23.4 s against 19.3 s on an RTX 4060 laptop GPU);
- a load at a known place of a read-only table of the unit is the constant stored there (`MCC_NOCLOAD`);
- the vector types have CUDA's alignment (`__half2` 4, `float2` / `int2` / `uint2` 8, `float4` / `int4` / `uint4` 16), a copy of
  one through a pointer is one `ld` / `st.v2` / `.v4`, and loads or stores of one base at consecutive places whose address is known
  to be aligned to the whole are one vector instruction (`MCC_NOVEC`);
- the constant of an index into shared memory is part of the load: `sR + (x + 320) * 2 + y` in each copy of an unrolled loop
  is one address for all the copies and `[%r35+640]`, `[%r35+656]`, ... (`sh_index` in `src/ptx.c`): an index that is a sum with
  a constant is made wider with the constant outside wherever only the low half of the result is read (an address in shared
  memory is 32 bits, so the sum need not be known not to wrap), and the constant then goes out through the shifts, products and
  sums after it. ultra's `mm_k` (fp16 products of its optimiser): the stretch of 32 products 125 -> 100 instructions as ptxas
  makes them, 121 -> 97 as our own assembler does; nvcc's text gives 92; and a shift inside the index meets the one for the
  element's size (an index times 8 of 2-byte elements: one shift by 4) (`MCC_NOSHIDX`; `cuda/tests/cuda/shidx.cu`);
- a 16-bit float that is only widened and narrowed again is its bits as they were (`MCC_NOH16`);
- a loop from threadIdx that the threads run unequally often (`for (e = threadIdx.x; e < 4096; e += 288)` under
  launch_bounds(288): 14 or 15 times) is a loop of 4 or 8 copies taken while a whole round is left, then a guarded copy
  for the threads that have one more, so the copies' loads are in flight together (nwc's weight-gradient staging,
  RTX 5080 laptop: 1.40 -> 1.30 ms; `cuda/tests/cuda/tidpu.cu`; `MCC_NOTIDPU`: off). An early move on a loop's way back no
  longer changes a register that a sum made again past the loop's exit reads (`moves_early`);
- the ranges of the PTX back end (`range_fold`) cover 64-bit values too (a tile counted in `int64_t` and taken apart
  with / and %), remainders by a constant (0 .. c - 1), `x - (x & -2^k)`, multiples of 2^k, a counter whose way back
  is `e + K < N`, and threadIdx below launch_bounds; a comparison they decide is its result and its branch goes one
  way (`opt_dev_cleanup`). nwc's staging tests coordinates that are always inside the tensor: its weight gradient
  1.30 -> 1.21 ms, nvcc's build 1.24 (`cuda/tests/cuda/rangecmp.cu`; `MCC_NORANGECMP`, `MCC_NORANGE64`, `MCC_NORANGE2`: off);
- `MCC_LICMPHI=N` (an experiment, off by default): loops whose head carries at most N values have their 64-bit values and
  divisions computed before them (`MCC_LICMCOST=0`: every pure value); at 16 one of ufsm's kernels was 31 % slower and none faster;

`MCC_NOUNROLL`, `MCC_NOAUTO`, `MCC_NOSPLIT`, `MCC_NOSH32`, `MCC_NOIFC`, `MCC_NOCHAIN`, `MCC_NOWIDE`, `MCC_NOMINMAX`,
`MCC_NOSELK`, `MCC_NOGLOBAL`, `MCC_NOLOCAL`, `MCC_NOIFCALL`, `MCC_NOPRED`, `MCC_NODIST`, `MCC_NOASMCO`, `MCC_LICM` (`=2`: all but what costs nothing in the loop) in the environment turn these
off (or the hoisting on) for experiments; `MCC_SLOTCHECK` checks after the passes that no instruction addresses a local that was
given up. `ptxas -v` on a `--ptx-out` file shows the spills per kernel without a GPU. On the pipeline fixture
(150 training steps, RTX PRO 4000 Blackwell) ufsm built by mcc trains at about 498 samples a second, nvcc's
build at about 555; without these changes it was 86. ufsm's own `bench_f4conv` times each convolution kernel
by itself and prints a hash of what it wrote, the same in both builds: the sum over all of it is 1.08 times
nvcc's at 64 voxels a side and 1.07 at 16 (the weight gradient that was 1.2 times slower is level). In the
training run the kernels, each timed between two synchronisations (`MCUDA_PROFILE=1`), add up to the same
time in both builds, and still the run is a tenth slower: with nvcc's PTX put in place of mcc's for one kernel
at a time (`MCUDA_SUBST`) four small kernels give back 1 to 1.5 percent each, the rest less.

On real data (the PHerc1299 scan at 9.6 um read over HTTP, the `wind96` checkpoint) the two builds predict
the same thing: of 157 million voxels of a 384 x 640 x 640 box 1591 differ, by one level of 255, in 5.4 s
against 5.0; and forty training steps on that scan against its published surface labels give the same
losses to four places. That training waits for its loader, and there mcc's host code is behind: reading
labels (a binary range decoder, one bit at a time) takes 1.7 times gcc's time, reading CT 2.7 times, since
the codec's AVX2 kernels are not used (`-DVOLCOMP_NO_AVX2`: mcc's `<immintrin.h>` is exact but element by
element), so the loader delivers about half the samples a second.

## x86-64 Linux

`--target=x86_64-linux-gnu` (a compiler that runs on x86-64 Linux targets it by default): `src/x64.c` selects
from the same IR into the same machine IR and register allocator as arm64, with its own encoder (loads folded
into operands, read-modify-write instructions, short branches); `src/x64_asm.h` is an AT&T-syntax assembler
(integer, SSE2 and system instructions, a kernel's among them, and 16- and 32-bit code by `.code16`, `.code32`) for
`.s` files, top-level and inline assembly. For kernels: `-mgeneral-regs-only` keeps every vector register untouched
and refuses floating point, `-fno-omit-frame-pointer` gives each function an rbp frame, `mcc elf ld -T script` places
the image and keeps its debug information (`-S` drops it); micros boots from such a build. Arguments follow the
System V classification, `va_list` included, so objects interoperate with gcc's. The Linux libc is the same
source with its own start-up, system calls and thread-local layout.

    make x64                               # the libc: DIR/linux-x64/{include,lib}
    export X64_SSH="ssh -p PORT user@host" # an x86-64 Linux machine to run on ("local" on one)
    make test-x64                          # tests/c in five variants, tests/thr, inline assembly, the assembler
                                           # against gas, the calling convention against gcc both ways
    make test-x64-self                     # mcc cross-built, then building itself there: stage 2 = stage 3,
                                           # and = the cross-built one; test-x64-pgo: also with a profile
    make test-asan                         # make test and test-x64 with a stage 0 that checks itself: the address
                                           # and undefined-behaviour sanitizers, and every growing table moved on
                                           # each addition (a stale pointer into the instructions is then seen
                                           # wherever the tests go). 16 minutes, so not part of `make test`: run
                                           # it before a push that touches src/opt*.c, parse.c, ptx.c or ir.c.
                                           # ASAN_SURVEY=1 sh tests/asan.sh TARGETS: any build, all complaints
    make ulibs-x64 test-ulibs-x64          # the third-party libraries and their tests
    make fuzz-x64 FUZZ_FIRST=1 FUZZ_COUNT=200   # random programs against the machine's C compiler

**With the GNU C library.** `--sysroot=DIR` (or `-mglibc`; the default of a compiler that was itself built
this way, `-mno-glibc` for the other) compiles against the headers under DIR/usr/include, with a few of the
compiler's own in front of them (`libc/glibc/include`: `long double` is `double` here, so the library's
long-double functions are redirected; C++ is shown the declarations written for an old GCC, without
overloads). The link is done by the machine's `cc -no-pie` for now, with `glibc/lib/libmcc.a` (what compiled
code calls unasked) added. `make test-x64-glibc`: mcc cross-built against the library builds itself there
to a fixed point and runs tests/c and tests/thr natively.

Not there: vector code and SSE intrinsics (the vectoriser is off), x87 and AVX, `long double` wider than `double` (so not
gcc's), link-time optimisation in the ELF linker (either Linux target). Its code runs mcc itself about 1.2
times slower than gcc -O2's.

### Dynamic linking

The linker, the C library and the compiler do dynamic linking, all of it ours: no GNU C library and no `ld.so` is
linked, loaded or needed (x86-64 Linux only). **What `mcc` links when nothing is said** follows the system: where our
loader is installed at its fixed place, `/usr/lib/ld-mcc-x86_64.so.1` (the root file system of `rootfs/mkhostfs.sh`, below:
every program in it is dynamically linked), and the compiler has its `libc.so`, programs are linked dynamically;
anywhere else (a build tree, a compiler installed under a home directory, a cross build) statically: one file, no
loader, nothing to find at run time. `-static` and `-dynamic` say it either way, `MCC_DYNAMIC=1` / `0` in the
environment sets the default.

    mcc -fPIC -shared -o libx.so x.c        # a shared object
    mcc -dynamic -o prog main.c -L. -lx     # a dynamically linked program at a fixed address
    mcc -pie -o prog main.c -L. -lx         # the same, loadable anywhere (-fPIE / -fPIC are accepted with it)
    MCC_DYNAMIC=1 mcc -o prog main.c        # dynamic as the default of one build; -static overrides
    mcc elf interp prog [PATH]              # the interpreter a program names; with PATH: set, in place
    mcc -static-pie -o prog main.c          # static and loadable anywhere: no loader, it relocates itself
    make test-dyn                           # tests/dyn.sh (SELF=0: without the long ones, ORACLE=0: without gcc,
                                            # GPU=1: also cuInit, a context and NVML through NVIDIA's libraries)

**The pieces.** `DIR/linux-x64/lib/libc.so` is the whole C library (libc, libm, pthread, dl in one, as `libc.a` is)
*and* the loader (it is linked like a static position-independent program and relocates itself):
`ld-mcc-x86_64.so.1` beside it is a link to it. The interpreter a program names is, in this order: what
`-Wl,--dynamic-linker=PATH` says; `MCC_INTERP` of the link's environment; `/usr/lib/ld-mcc-x86_64.so.1` if that is
there; else the loader beside the compiler's own `libc.so`, by its full path. So a program linked with `-dynamic`
in a build tree, or by a compiler installed as `~/.local/mcc/mcc` (which has `linux-x64/lib/libc.so` and the loader
link beside it: nothing in a system directory, no root), runs on that machine as long as that directory is there; it
is not a program to copy elsewhere, which is why such a compiler links statically unless asked. A program built
outside the root file system for it gets the fixed name when it is put there (`mcc elf interp`; `rootfs/mkhostfs.sh` does
it): the linker leaves 256 bytes for the name, so the file is then byte for byte what a link with the fixed name gives,
and the image does not depend on the directory it was built in. `make desk-install DEST=DIR` (`rootfs/mkinstall.sh MCC DIR`, a
new directory) installs such a compiler: `DIR/mcc` statically linked, `DIR/linux-x64` with `libc.a`, `libc.so` and
the loader link, `DIR/cuda`, `DIR/VERSION`; it checks that what it links is static by default, that `-dynamic` works,
and that both programs run. (The root file system's own `/usr/mcc` is dynamically linked and names the fixed loader:
it is not a compiler to copy out to another machine.) Run as a command it loads a program:
`ld-mcc-x86_64.so.1 [--library-path DIRS] [--preload OBJECTS] [--list] PROGRAM [ARGS]`. A shared object is looked for
in `LD_LIBRARY_PATH`, the `DT_RUNPATH` / `DT_RPATH` of the object that needs it (`-Wl,-rpath,DIR`; `$ORIGIN`),
then `/usr/lib` and the usual system directories. `LD_PRELOAD` and `LD_LIBRARY_PATH` are not read by set-id programs.

**The compiler.** `-fPIC` / `-fpic`: a global that may be defined elsewhere is reached through the GOT, calls go
through the PLT, and a global function is not put in line (`-fno-semantic-interposition`, `-fvisibility=hidden`,
`__attribute__((visibility("hidden" | "protected" | "default")))`). `-fPIE` changes nothing: the code is RIP-relative
anyway. Thread-local storage: local-exec in programs, initial-exec (`-ftls-model=initial-exec`, or an `extern
__thread` of a program), general-dynamic under `-fPIC`; local-dynamic is not generated (the linker and loader take
it from other compilers' objects). `__attribute__((constructor))` and `((destructor))`.

**The linker** (`src/eld.c`; `mcc elf ld`, or through the driver with `-Wl,`): shared objects as inputs, `-l` finds
`libNAME.so` before `libNAME.a` in a dynamic link (`-static`, `-Bstatic` / `-Bdynamic`), `-shared`, `-pie`,
`-soname`, `-rpath`, `--dynamic-linker`, `-E` / `--export-dynamic` (`-rdynamic`), `-Bsymbolic`,
`-Bsymbolic-functions`, `--version-script` / `--dynamic-list` (for the names they export; no versions), `-z`
options accepted. It writes `PT_INTERP`, `PT_DYNAMIC`, `.dynsym` / `.dynstr`, a GNU hash table and a SysV one, PLT and
GOT, copy relocations for a program's references to a shared object's data, `PT_TLS`, `PT_GNU_RELRO` (the whole
GOT: binding is always immediate, `DT_BIND_NOW`), `PT_GNU_STACK`, and the relocations `RELATIVE`, `64`, `GLOB_DAT`,
`JUMP_SLOT`, `COPY`, `TPOFF64`, `DTPMOD64`, `DTPOFF64`.

**The loader** (`libc/linux/src/dl.c`, one file for all of it): maps the graph of `DT_NEEDED` breadth first,
resolves in that order (so a program's or a preloaded object's definition comes first: interposition; weak
references; protected and hidden names; `IRELATIVE` from other compilers' objects), runs constructors in order of
dependence and destructors in reverse after the `atexit` functions, keeps `_r_debug` for debuggers (gdb lists the
objects). `dlopen` (`RTLD_NOW`, `RTLD_LAZY` (= now), `RTLD_GLOBAL`, `RTLD_LOCAL`, `RTLD_NODELETE`, `RTLD_NOLOAD`),
`dlsym` (`RTLD_DEFAULT`, `RTLD_NEXT`), `dlclose` (reference counts; the object and what only it needed go with the last
one), `dlerror`, `dladdr`, `dl_iterate_phdr` (`<link.h>`). Thread-local storage: the objects there at the start have
fixed places below the thread pointer; one loaded later gets a block per thread on first use (`__tls_get_addr`), or,
if it reads offsets from the thread pointer, a place in a surplus kept for that in every thread, running ones included.

**One loader, two worlds.** A static program's `dlopen` is the same code, and so is loading an object built for the
GNU C library (NVIDIA's driver: "The GPU from a static program" below): such an object (it needs `libc.so.6` and its
companions, or asks for symbol versions) has its imports answered from the table of `libc/linux/src/glibcabi.c`,
whoever loads it. So a dynamically linked program of ours can load `libcuda.so.1` too, and a static one can load a
shared object of ours (which then uses the program's C library, not a second one).

**Not there.** Symbol versioning (`libc.so` has none and needs none; version scripts only pick what is exported);
lazy binding; `DT_TEXTREL`; `ifunc`s made by mcc (the loader applies other compilers'); prelinking,
`LD_AUDIT`, `LD_DEBUG` (`MCC_DLDEBUG=1` says what is loaded where), `dlmopen` name spaces, `dlinfo`; any target but
x86-64 Linux. `libc.so` binds its own calls to itself (`-Bsymbolic-functions`): a program's `malloc` is used by the
program and other objects, not by the library's own callers of it. An object built for the GNU C library is never
unloaded. Link-time optimisation and dynamic linking do not combine. Known limits, not yet done: the library
relocates itself twice at the start of a program (118 thousand instructions; once would do if its thread-local
objects had their final place from the beginning); the room an object loaded by `dlopen` took in every thread's
fixed thread-local area is not given back by `dlclose` (the surplus, 2 KB, can run out after many loads of
initial-exec objects); that `LD_LIBRARY_PATH` and `LD_PRELOAD` are ignored by set-id programs is written and read
through, not tested (it takes a set-id binary, so root).

**What it costs and saves.** A program loses the 0.13 to 0.3 MB of C library it had in it; `libc.so` is 0.45 MB
once. hello: 142 KB static, 10 KB dynamic. In the root file system, KB static (`STATIC=1`) / dynamic: mcc 2,533 / 2,409;
mbox 1,059 / 899; bash 1,615 / 1,448; curl 1,116 / 946; git 6,183 / 6,022; Dropbear 1,435 / 1,282; gpuinfo 304 / 15;
dlcheck 156 / 23; the whole `hostfs.tar` with all of them and the CUDA run time 36.6 MB / 36.2 MB, the dynamic one
with the static rescue mbox (1.06 MB) in it. Starting a program costs more: one that does nothing runs 2 thousand
instructions of its own and 88 thousand of the kernel's when static, 118 thousand and 224 thousand when dynamic (the
library is mapped and relocates itself and the program: about 950 relocations, twice, for the move into the first
thread's area), which was 0.21 against 0.35 ms of processor time per `exec` on a busy 32-thread desk. A build does
not show it: `make -j12` of ultra (41 compilations and a link, by the image's make, sh and mcc) took 1.7 to 2.3 s
with the static tools and 1.7 to 1.9 s with the dynamic ones, three runs each. Tests in dynamic mode: `make test-dyn`
(above); `rootfs/tests/hostfs.sh` on the default image 75 checks (62 on the `STATIC=1` one), where the image's mcc builds
shared objects and itself, to its own bytes; mbox, curl, git, bash and Dropbear linked dynamically pass `rootfs/tests/box.sh`
(12) and `tests/tools.sh` (ssh included) as the static ones do; ultra built in the image with its default flags
passes its tests there, the ones on the GPU through NVIDIA's libraries included.

## hostfs: a container root file system

`rootfs/mkhostfs.sh MCC OUTDIR` (or `make hostfs`, into `build/hostfs`) makes a root file system for x86-64 Linux
containers in which every program is built by mcc from this tree and linked dynamically against our own C library:
`/usr/lib/libc.so`, which is also the loader, `/usr/lib/ld-mcc-x86_64.so.1` (a link to it: the interpreter every
program names) and `/usr/linux-x64/lib/libc.so` (a link: what the image's compiler links against, by default; see
"Dynamic linking"). One program is there statically linked as well, `/usr/bin/mbox.static`: the shell and tools for
the day `libc.so` is missing or broken (`/usr/bin/mbox.static sh`; `mbox.static cp ...`). The third-party libraries
and the CUDA run time are static archives. `STATIC=1` (`make hostfs STATIC=1`): everything statically linked, no
shared object and no loader in the image, as it used to be; its mcc then links statically.
`OUTDIR/rootfs`, the same as `OUTDIR/hostfs.tar` (the archive is written by mbox's `tar`, with owner root and
one fixed time, so the same tree gives the same bytes), and a `Dockerfile` (`FROM scratch`, `ADD hostfs.tar /`).
About 12 MB. Nothing in it comes from a distribution. Two things in it are not this tree's: the list of
certificate authorities, which is data, and ssh, which is Dropbear built here by mcc from its source (both below).
It builds on macOS and, since 2026-11-28, natively on an x86-64 Linux machine too: there `mcc --hosted` (the build machine's own
tools, mbox) is an x86-64 Linux program against our Linux C library, static (`MCC_HOSTED_DARWIN=1`: the Darwin flavour as before),
`libc/mkhostlibc.sh` builds `linux-x64` instead of the Darwin library, mvm (macOS only) is left out, and the third-party libraries are
built with `-mno-glibc` (an mcc that runs on glibc would otherwise build them against glibc). The image's `pkg-config` answers
CMake's FindPkgConfig too (`--libs-only-l`, `--cflags-only-I`, `--variable=`, ...) and finds its prefix from where it is, so an
unpacked rootfs serves as a build sysroot on another machine (ufsm's `cmake --preset hostfs`).

| path | what |
| --- | --- |
| `/usr/mbox` | the shell and the tools (`rootfs/box/`); `init` and `tar` were added for this |
| `/usr/mcc` | the compiler, assembler, linker, binutils, make, lex, yacc |
| `/usr/bin` | every tool by name (links to the two programs); `gcc`, `ld`, `ar`, `nm`, `nvcc`, ... and `pkg-config` are two-line scripts; `/bin` and `/sbin` are links to it |
| `/usr/linux-x64` | the C library (`include`, `lib/crt1.o`, `lib/libc.a`) and the third-party libraries (`ext`) |
| `/usr/cuda` | `include`: what a `.cu` file includes; `lib64/libcudart.a`: the CUDA run time, which runs kernels on the GPU when NVIDIA's driver is there and on the CPU otherwise (with a `libcublasLt.a` and a `libstdc++.a` that hold nothing) |
| `/usr/dropbearmulti` | ssh: Dropbear's server, client, `dropbearkey` and `scp` (not ours, built here from source: below), and `/usr/bin/start-ssh` |
| `/usr/bin/curl` | the curl command-line tool, 8.11.0 as the libcurl in `ext` (not ours: built here by mcc from its source, `rootfs/mkcurl.sh`, nothing patched; `make hostfs` builds it when `build/ext/curl-8.11.0` is there): HTTP and HTTPS through BearSSL, checked against the certificate file below; `-L`, `-C -`, `-r`, `-O`, `-w` ... as upstream, no HTTP/2, no built-in manual. `tests/tools/curl.sh` (`make test-rootfs-tools [NET=1]`, on an x86-64 Linux machine): 14 checks against `tests/ulibs/tls_server.c` on the loopback (wrong authority, wrong name, redirect, range and resume) and 6 against public servers |
| `/usr/bin/git`, `/usr/libexec/git-core`, `/usr/share/git-core`, `/etc/gitconfig` | git 2.56.1 (not ours: built here by mcc from its source, `rootfs/mkgit.sh`, nothing patched; `make hostfs` builds it when `build/ext/git-2.56.1` is there, which `libc/ext/fetch.sh` fetches). Its own Makefile is run, by `mcc make` and mbox's `sh` with only our tools on `PATH`; no Perl, Python, Tcl, gettext, expat, OpenSSL or Rust. HTTPS is `git-remote-https` over the libcurl in `ext` (smart HTTP fetch and push; the certificate file below); ssh goes through the image's `ssh` (Dropbear's client: `/etc/gitconfig` says `ssh.variant = ssh`, so `ssh://host:port/` works, and `core.sshCommand = /usr/libexec/git-core/git-ssh`, a few lines of shell that leave out the `-o SendEnv=GIT_PROTOCOL` that client does not know) and the far side's `git-upload-pack` / `git-receive-pack`, which are here too. Not in it: `git send-email`, `svn`, `p4`, `cvs*`, `instaweb`, `daemon`, `http-backend`, `imap-send`, `shell`, `scalar`, gitk and git-gui; the pager and the editor are mbox's `less` and `vi`. 19 MB. Tests: `tests/tools/git.sh` (34 checks: a repository's daily work, clone / fetch / push over `file://`, over ssh between Dropbear's client and server on the loopback, and with `NET=1` over HTTPS from a public server, with a wrong authority refused); of git's own suite, run by mbox's `sh` with mbox's tools, `t0*` to `t14*` (156 scripts, 10 of them skipped whole for want of Perl and the like): every test passes that is not marked a known breakage upstream (8,923 pass, 69 known breakages) |
| `/usr/bin/dlcheck` | what a driver's libraries import that our `dlopen` has not (below) |
| `/etc/passwd`, `group`, `hosts` | root alone; `/tmp`, `/root`, `/proc`, `/sys`, `/dev` are empty |
| `/etc/ssl/certs/ca-certificates.crt` | the certificate authorities HTTPS trusts (libcurl's default file; `/etc/ssl/cert.pem` is a link to it). **The one file that is data from outside this tree**: a copy of `CACERTS=file` (PEM), by default the build machine's own `/etc/ssl/certs/ca-certificates.crt` (Linux) or `/etc/ssl/cert.pem` (macOS: 128 certificates, readable by anyone; the keychain's list, `security find-certificate -a -p /System/Library/Keychains/SystemRootCertificates.keychain > roots.pem`, also needs no rights and can be given as `CACERTS=roots.pem`). `CACERTS=none` leaves it out. Nothing is downloaded; `rootfs/mkhostfs.sh` prints the file's SHA-256, and the same file gives the same archive |

`init [COMMAND...]` is the image's entry point: it runs the command (default `/bin/sh`), waits for every
orphan a process 1 inherits, passes TERM, INT, HUP and QUIT on to the command and leaves with its status.
`sh` at a terminal prompts and runs each command when it is whole (no history, no job control).

    make hostfs                             # build/hostfs/{rootfs,hostfs.tar,Dockerfile}
    docker import build/hostfs/hostfs.tar mcc-hostfs     # or: docker build -t mcc-hostfs build/hostfs
    X64_SSH="ssh user@host" X64_DIR=dir make test-hostfs [UFSM=path/to/ufsm] [GPU=1 [UFSM_GPU_TESTS=test_nn]]

`rootfs/tests/hostfs.sh` needs no Docker and no root: on the x86-64 machine it unpacks the archive, checks with that
machine's `readelf` that every ELF file in it is a static executable or a relocatable object (no interpreter,
no dynamic section) or a program whose interpreter is our loader and that needs only our `libc.so`, or that
library, and runs `rootfs/tests/hostfs/smoke.sh` inside it through bubblewrap (`bwrap --bind rootfs /
--unshare-all --as-pid-1`), started by the image's `init`: the tools, a C program, one with threads, make with
`ar` and `ld -r`, a program linking every third-party library through `pkg-config`, a CUDA unit compiled,
linked with `-lcudart` and its kernel run, and mcc building itself to the bytes of the installed `/usr/mcc`. With `UFSM=dir`, ufsm's tests
that need no GPU are built there by ufsm's own Makefile and run (`rootfs/tests/hostfs/ufsm.sh`).

mcuda on x86-64 (`make x64 cuda` builds it into `DIR/linux-x64/cuda`; `make test-x64-cuda` runs the tests of
`cuda/tests/cuda.sh` on the x86-64 machine) is the interpreter alone: what is assembly on arm64 is C over the C
library there (`cuda/fp_c.c`), the sums of `mma` are the plain C ones, and there is no translator to machine
code, so kernels run slowly.

### The GPU from a static program

(And from a dynamically linked one, which is what the image's programs are now: the same code in `libc.so`.)
The image has no GNU C library and no `ld.so`, and NVIDIA's driver library `libcuda.so.1` is a shared object
made for both. Three pieces of ours stand in, and nothing of NVIDIA's is in the image: the container run time
brings the driver's libraries and device nodes, as it does for any image.

- **`dlopen` in the C library** (x86-64 Linux, `libc/linux/src/dl.c`): maps a shared object into the static
  program, relocates it, runs its initialisers, and answers `dlsym`. What the object imports from `libc.so.6`,
  `libm`, `libdl`, `libpthread`, `librt` is our library itself, by name from a table (`glibctab.c`, about 270
  names: what `libcuda.so.1` and `libnvidia-ptxjitcompiler.so.1` of drivers 615 and 620 import or ask for: 620 wanted `rename`, `wcslen` and `dladdr` more), with the GNU
  library's spellings and layouts where they differ (`glibcabi.c`: `__xstat`, `__isoc99_sscanf`, `sigaction`,
  `strerror_r`, `posix_spawn`, `nftw`, `shm_open`, ...). It is not a general dynamic linker: an object with
  thread-local storage is refused with a message (so NVIDIA's `libnvidia-nvvm`, `libcublasLt`, `libnvidia-ml`
  do not load, and are not needed), symbol versions are ignored, nothing is unloaded. A missing name shows in
  `dlerror` (and with `MCC_DLDEBUG=1`, which traces every request) and is a line to add to the table.

  **A new driver is checked before it is tried** with `dlcheck` (`libc/linux/dlcheck.c`; in the image
  `/usr/bin/dlcheck`, on the build machine `make dlcheck` gives `build/dlcheck`). It reads the libraries'
  dynamic symbols and lists the undefined ones that the table has not, the strong ones (each makes `dlopen`
  fail) and the weak ones (they are 0 when the object runs) apart, and says when an object has thread-local
  storage; its status is 0 when `dlopen` will take them. In a container that has the driver, no argument is
  needed (it looks where the loader looks); elsewhere, name copies of the two files:

      $ dlcheck            # or: build/dlcheck libcuda.so.620.70.06 libnvidia-ptxjitcompiler.so.620.70.06
      /usr/lib64/libcuda.so.620.70.06
        strong: 245 undefined, 0 that this C library has not
        weak: 4 undefined, 3 that this C library has not:
          _ITM_deregisterTMCloneTable
          ...
      dlcheck: 2 objects, 370 undefined symbols: 0 strong and 6 weak ones are missing (dlopen will take them)

  Driver 620.70 imported three names that 615.71 had not (`rename`, `wcslen`, `dladdr`), and that is how
  they were found: the weak three (`_ITM_*`, `__gmon_start__`) are missing in any program and are meant to be.
  Objects are looked for in `LD_LIBRARY_PATH`, then `/usr/lib/x86_64-linux-gnu`, `/usr/lib64`, `/lib64`,
  `/usr/lib`, `/usr/local/nvidia/lib64` ... (there is no `ld.so.cache`); when `libcuda.so.1` is nowhere, a
  `libcuda.so.<version>` in those directories is taken: NVIDIA's container run time mounts the driver's
  libraries under their full names (`libcuda.so.615.71.10`) and leaves the short ones to a hook that runs
  `ldconfig`, which the image neither has nor needs. The test binds them under the full names alone.
  `malloc` now returns blocks aligned to 16 bytes, which the driver's code (like any compiled for the ABI)
  takes for granted.
- **mcudahw on our C library** (`cuda/hw`, the run time on the driver's API that was built with glibc before):
  `cuInit`, the PTX that mcc wrote given to `cuModuleLoadData` (the driver's compiler is
  `libnvidia-ptxjitcompiler.so.1`, loaded the same way), launches, memory, streams. Compiled kernels are kept
  in `~/.cache/mcudahw` (`MCUDA_CACHE`).
  `cublasLtMatmul` is a kernel of our own (`cuda/hw/ltk.cu`: 16 x 16 tiles through shared memory), not
  NVIDIA's cuBLAS: it supports what the CPU's does (`cuda/include/cublasLt.h`) and rounds the same way, so
  the two give the same bits (`rootfs/tests/hostfs/ltcmp.cu`: 20 products of fp32, fp16 and bf16 matrices,
  transposed, batched, with bias and relu). It is a plain kernel, far from cuBLAS in speed on large matrices.
- **One `libcudart.a` with both run times** (`cuda/mux`): every global name of the CPU's run time gets `mcpu_`
  before it and of the GPU's `mgpu_` (`symprefix.c` rewrites the objects' symbol tables), and each public
  function (`cuda*`, `cublasLt*`, `cu*`, `__mcuda_*`) is two instructions that jump through a slot. At the
  first call the GPU's run time is taken if `libcuda.so.1` loads and `cuInit` finds a device, the CPU's
  otherwise; `MCUDA_BACKEND=cpu` or `gpu` decides instead, `MCUDA_VERBOSE=1` says which it is. A driver
  that is there and fails is not taken for a machine without one: when `libcuda` is found and does not load
  (a name the table lacks, thread-local storage, a relocation the loader has not) or its `cuInit` gives an
  error other than "no device", the CPU's run time is used but one line on standard error says so, always:
  `mcuda: the driver (libcuda.so.1) is here but cannot be loaded: undefined symbol: rename
  (/usr/lib64/libcuda.so.620.70.06 wants it); the CPU run time is used instead (MCUDA_BACKEND=gpu makes this
  an error, MCUDA_BACKEND=cpu chooses the CPU without asking the driver)`; and under `MCUDA_BACKEND=gpu` the
  program stops there with status 1. With no driver at all nothing is said. A program that
  never calls CUDA loads nothing. The driver API by name (`cuMemAlloc`, ...) is the CPU run time's alone;
  on the GPU a program gets the driver's functions from `cudaGetDriverEntryPointByVersion`, as ufsm does.

`GPU=1` makes `rootfs/tests/hostfs.sh` bind the machine's two driver libraries (read-only) and `/dev/nvidia*` into the
image the way NVIDIA's container run time does and run `rootfs/tests/hostfs/gpu.sh` there: `cuInit` and the devices'
names through `dlopen`, a kernel on the GPU and the same program on the CPU, the cublasLt comparison, and
with `UFSM_GPU_TESTS` tests of ufsm. On two RTX 3090 (drivers 615.71 and 620.70, under bubblewrap) all 65 checks pass
(with ufsm's and ssh's), and again under Docker (below);
ufsm's `test_nn` takes 5 s on the GPU (498 s on the CPU's run time). `GPU=1 make test-x64-cuda` runs the
programs of `cuda/tests/cuda` on the GPU: 41 pass; `mx` (for sm_120a) and `ldg` (it reads a `uint2` at an address
that is a multiple of 4 but not of 8, which `ld.global.nc.v2.u32` does not take on a real device) are left out.

### ssh

The image's ssh is **Dropbear, which is not ours** (Matt Johnston's, MIT licence): the second thing in the
image, after the certificate authorities, that this tree did not write. It is built from its source by mcc
against our C library like everything else (`rootfs/mkssh.sh MCC DIR`; `make hostfs` runs it when
`build/ext/dropbear-2026.90` is there, and otherwise builds an image without ssh and says so in its last
line; `make hostfs SSH=1` makes that an error): `/usr/dropbearmulti`, one program that is `dropbear` (the server),
`dbclient` / `ssh` (the client), `dropbearkey` and `scp`. Its `configure` and makefiles are not run:
`libc/ext/dropbear/config.h` is what configure would find, written by hand, and `localoptions.h` what the
image wants. For it the C library got the users and groups of `/etc/passwd` and `/etc/group` (`getpwnam`,
`getgrnam`, `initgroups`, ...: `libc/linux/src/pwgrp.c`), which the headers declared and nothing defined.

The release is fetched once, by hand, and checked before it is unpacked:

    curl -O https://matt.ucc.asn.au/dropbear/releases/dropbear-2026.90.tar.bz2      # into an empty directory
    curl -O https://matt.ucc.asn.au/dropbear/releases/SHA256SUM.asc
    sha256sum dropbear-2026.90.tar.bz2   # 16be820347723271b0fea6049ffeed6d6680d7429c65406d8af37776393a0250, as SHA256SUM.asc lists it
    gpg --verify SHA256SUM.asc           # good signature of F734 7EF2 EE2E 07A2 6762 8CA9 4493 1494 F29C 6773
                                         # ("Dropbear SSH Release Signing"; the key is releases/dropbear-key-2015.asc)
    tar -xjf dropbear-2026.90.tar.bz2 -C build/ext

Keys only: the server takes no passwords and the client offers none (both are compiled out). No key is in
the image. `start-ssh [PORT]` starts the server for root: it adds the public keys in `$PUBLIC_KEY`,
`$SSH_PUBLIC_KEY` or `$AUTHORIZED_KEYS` to `/root/.ssh/authorized_keys` (which may also be mounted), refuses
to start without one, takes the host's keys from `/etc/dropbear` if any are mounted there and otherwise makes
an ed25519 one at this first start, and returns; so a container that should be reachable runs
`start-ssh && exec its-command`. (`PUBLIC_KEY` is the name RunPod's own images read, from memory: not checked.)

`rootfs/tests/hostfs/ssh.sh` runs in a second bubblewrap container whose network is its own and empty, so the server
listens on a loopback nobody else can reach: a key pair is made, the server started by `start-ssh`, and the
client logs in by `dbclient` and by `ssh`, runs a command, gets its status, copies a file with `scp`; another
key is refused and no password is asked for. It runs as a user that is not root, because in a user namespace
made without privilege nobody may set groups, which the server does for root before starting root's shell:
root's login is shown under Docker (below). For a session with a terminal (`dbclient -t`, and a login shell
typed into) the test builds a small program that gives the client a pseudo-terminal; that found that mbox
did not know itself under the name `-sh`, which is how a server starts a login shell.

### Under Docker

`DOCKER=1` makes `rootfs/tests/hostfs.sh` (`make test-hostfs DOCKER=1 GPU=1 ...`) build the image from its
`Dockerfile` on the machine and run the same scripts in real containers as well: `init` is process 1 and
passes the command's status on; the smoke test; with `GPU=1` the GPU checks under `docker run --gpus all`,
with nothing bound by hand; ssh as root in a container with `--network none`. Images and containers are named
`mcc-hostfs-test*` and removed. With Docker 29.1 and NVIDIA's container toolkit on two RTX 3090 (driver
615.71, and again 620.70): 152 checks pass, 75 under bubblewrap and 77 under Docker; ufsm's `test_nn` takes 5 s there too.

What NVIDIA's run time puts into this image, as seen there with driver 620.70.06 (no `nvidia` runtime was
registered with Docker, no `/etc/docker/daemon.json`; the toolkit had written a CDI specification,
`/var/run/cdi/nvidia.yaml`). With 615.71.10 it was the same but for the version in the names and one library
fewer in each column:

| | `--gpus all` (or `--gpus device=N`) | `--device nvidia.com/gpu=all` (or `=N`: CDI) | `--runtime=nvidia` |
|---|---|---|---|
| works | yes | yes | no: "unknown or invalid runtime name: nvidia" (it is not registered) |
| libraries | `/usr/lib64`, 21 names | `/usr/lib/x86_64-linux-gnu`, 69 names | |
| `libcuda`, `libnvidia-ptxjitcompiler` | mounted as `libcuda.so.620.70.06`; the link `libcuda.so.1` is made | the same | |
| devices | `/dev/nvidiactl`, `nvidia-uvm`, `nvidia-uvm-tools`, and `nvidia0`, `nvidia1` (those asked for) | those, `nvidia-modeset`, `/dev/dri/card*`, `renderD*`, `by-path` | |
| environment | `NVIDIA_VISIBLE_DEVICES=all` (or the number) | `NVIDIA_VISIBLE_DEVICES=void`, `NVIDIA_CTK_LIBCUDA_DIR=/usr/lib/x86_64-linux-gnu` | |
| `ld.so` | an `/etc/ld.so.cache` | an `/etc/ld.so.cache` and two files in `/etc/ld.so.conf.d` | |
| other | `/usr/bin/nvidia-smi` and four more programs (they need glibc: they do not run here), firmware (`gsp_*.bin`), `/proc/driver/nvidia` (`gpus`, `params`, `registry`, `version`) | the same programs, firmware with `ucodes_*.bin` too, all of `/proc/driver/nvidia` | |

The GPU checks pass under each of the two that work, with both devices and with one (`--gpus device=1`,
`--device nvidia.com/gpu=1`). The number in `--gpus device=N` is NVIDIA's, not the number of the node: after
the reboot into 620.70 `--gpus device=0` brought `/dev/nvidia1`.

The image has no `ldconfig` and no `/etc/ld.so.conf`; both ways bring their own, and the short names and the
cache appear all the same. Our `dlopen` reads no cache: it finds the libraries in either directory, by the
short name or, were the link missing, by the full one. Without any of these options the same program runs on
the CPU, and says nothing unless asked (`MCUDA_VERBOSE=1`: `mcuda: the CPU run time (no driver or no device:
error 35)`).

Not in it: the time zone database (`TZ` in POSIX's form, `EST5EDT,M3.2.0,M11.1.0`, is understood; a name like `Europe/Paris` is UTC), python (ufsm's suite runner and some of its tests),
sftp. Not tried: RunPod (what its run time injects is taken to be what `--gpus all` does; the name of the
variable that carries the public key is from memory).

## The C standard: -std

`-std=NAME` takes every name gcc and clang have for a C standard; another name is an error that lists them.

| standard | alone (`__STRICT_ANSI__`) | with GNU's additions | `__STDC_VERSION__` |
|---|---|---|---|
| C89 | `c89` `c90` `iso9899:1990` `-ansi` | `gnu89` `gnu90` | not defined |
| C89 with the 1994 amendment | `iso9899:199409` | | `199409L` |
| C99 | `c99` `c9x` `iso9899:1999` `iso9899:199x` | `gnu99` `gnu9x` | `199901L` |
| C11 | `c11` `c1x` `iso9899:2011` | `gnu11` `gnu1x` | `201112L` |
| C17 | `c17` `c18` `iso9899:2017` `iso9899:2018` | `gnu17` `gnu18` | `201710L` |
| C23 | `c23` `c2x` `iso9899:2024` | `gnu23` `gnu2x` | `202311L` |
| the next one | `c2y` | `gnu2y` | `202500L` |

With no `-std` C is `gnu23` (as in gcc 15; clang 22 defaults to `gnu17`). It was `gnu89` here until December 2026:
a program that needs what C99 and C23 took away (K&R parameter lists, `f()` that takes any arguments, implicit
`int`, a function called without a declaration, `bool` / `true` / `false` / `nullptr` / `constexpr` /
`static_assert` / `thread_local` / `alignas` / `typeof` as its own names) is built with `-std=gnu89` or
`-std=gnu17`. `.cu` units are not affected (mcc's C++ is one dialect). Third-party sources built by the `mk*.sh`
scripts get an explicit `-std=` in their script when they need an older language (c-blosc: `-std=gnu17`; bash and
git: `-std=gnu99`); a library added later that does not build under gnu23, or that assigns through or discards
`const`, gets the same there, never a weaker default.
The last `-std` on the command line is the one. `-std=c++NN` and `gnu++NN` are taken for C++ sources; mcc's C++ is
one dialect.

What depends on the standard:

- **keywords.** `inline` from C99 on and in every GNU mode; `restrict` from C99 on; `asm` in the GNU modes only;
  `typeof` in the GNU modes and from C23 on; `bool`, `true`, `false`, `nullptr`, `constexpr`, `alignas`, `alignof`,
  `static_assert`, `thread_local`, `typeof_unqual` from C23 on (before that they are a program's names, or
  `<stdbool.h>`'s macros). The spellings with underscores (`__inline__`, `__asm__`, `__typeof__`, `__restrict`,
  `_Bool`, `_Alignas`, `_Static_assert`, `_Thread_local`, `_Generic`, ...) are there in every mode.
- **C99 on:** a call of an undeclared function and a declaration without a type are errors
  (`-fpermissive`, `-Wno-error=implicit-function-declaration`, `-Wno-error=implicit-int` make them warnings again).
  `//` comments and hexadecimal floating constants; before C99 they are GNU's.
- **C11 on:** `u"..."`, `U"..."`, `u8"..."`; before C11 they are GNU's.
- **C23:** `f()` declares a function of no arguments, a K&R definition is an error, `true` and `false` are of type
  `bool`, `1'000'000`, `u8'a'`, `auto x = ...`.
- **C23 `constexpr` objects** (and in `.cu` units): `constexpr cvd NET[3] = {...};` is const, internal to the unit,
  and a named constant: `NET[1].ci` (a member; and, beyond C23, an element at a constant subscript, to any depth) is
  a constant expression wherever C wants one (array lengths, `static_assert`, `case`, enumerators, bit-field
  widths, other `constexpr` initializers) and is the number itself in the generated code at every level. The
  initializer must be constant and hold the object's value exactly (`constexpr unsigned char c = 300;`,
  `constexpr float f = 0.1;` are errors); a pointer must be null. `tests/static.sh` (in `make test`).
- **`constexpr` functions** (an extension in C, from C23 on; and in `.cu` units, for host and device code):
  `constexpr size_t woff(int i) { ... }` is this unit's own, like `static inline`. A call with constant arguments
  is worked out by the compiler (`src/cx.c`, an interpreter of the function's IR as it was read): it must be
  where C wants a constant (array lengths, `static_assert`, `case`, enumerators, the initializer of a `constexpr`
  object, also a whole structure: `constexpr tiling T = tiles_of(64, 64, 64);`), and is anywhere else it can be;
  with values of the run it is an ordinary call of the compiled function, which gives the same. The body may have
  loops, locals, arrays and structures, pointers into what the evaluation made and into `constexpr` objects and
  strings, calls of other `constexpr` functions (recursion too), `memcpy` / `memset`, bit counts, `[[assume]]`
  (checked). Integers are computed by the optimiser's own folding, `float` / `double` (`+ - * /`, comparisons,
  conversions) in IEEE round to nearest. Everything undefined ends the evaluation and is said, with its place and
  the chain of calls: `error: call of 'layout' is not a constant expression` / `note: a read of 'g_nsm', which is
  no constexpr object; in layout` (signed overflow, division by zero, shifts, a read or write outside an object,
  of an object without a value, through a null pointer, after its function returned, a call of another function,
  an address in the result). Limits: 2^26 steps (`-fconstexpr-steps=N`), calls 256 deep, 16 MiB of objects, 1 MiB
  of result. Not yet: a call among the arguments that chooses between two structure results (`c ? f(1) : f(2)`)
  is an ordinary call.
- **`[[mcc::static]]` parameters** (also `__attribute__((mcc_static))`; C and `.cu`, host functions, `__device__`
  functions and `__global__` kernels): `void conv_s(const cvs s [[mcc::static]], uint8_t *arena, ...) { ... }` is
  not one function but one for each value of `s` the unit calls or launches it with. The definition is kept as
  its tokens; for each different value the body is read once more, as an ordinary function without that
  parameter, in which `s` is a `constexpr` object of the value: `s.k` sizes arrays, stands in `static_assert`,
  `case` and `#pragma unroll` counts, and every read of it is the number in the code. Each instance is checked on
  its own (an error says `note: in the instance of 'conv_s' for s = {.ci = 48, ...}`); a body that is wrong for a
  value never used is not looked at. The parameter is the first one, by value, a number or a structure or array
  of numbers (no pointers). The argument is a constant (a `constexpr` object, an element of a constant table at
  a constant index, the result of a `constexpr` call, a constant number) or `T[i]`, a row of a `constexpr` or
  `static const` table at an index of the run: then there is an instance for every row and the site takes its
  function (a launch: the kernel's name) from a table of them, one load. Equal values (member by member) share
  an instance. An instance is named after the function, `$S` and 16 hexadecimal digits, the FNV-1a hash of the
  value's members in the order they are declared: `conv_s$S39a845f2149180ac`, for a kernel its PTX `.entry` name.
  `mcc --static-map` prints each instance's name, its value as an initializer, and the table rows that have it.
  Such a function has no address and is called only in the unit that defines it, after its definition; it cannot
  be a template (its static parameter is what the template's parameters were for). More than 256 instances of one
  function: a warning. A kernel instance needs no `cudaFuncSetAttribute` for its dynamic shared memory (which
  would want its address): mcudahw's launch raises that limit itself. Of each kernel instance's launches the
  compiler notes what they all have in common where it is written as a constant (grid x, y, z, block x, y, z,
  shared bytes: `conv_s<<<g, 256, 64>>>(...)` at every site gives block 256, 1, 1 and 64 bytes), for the PTX back
  end (`--static-map` shows it in a fourth column, `?` where the sites differ or the number is the run's). A launch
  parameter that names the value with the argument's own tokens is read again for each instance with that
  instance's value in their place: `conv_s<<<dim3(nt, CONV[j].nbo), 256, CONV[j].nch > 1 ? 1152 : 640>>>(CONV[j],
  ...)` with `j` of the run gives each row's kernel its own grid y and shared bytes (a `dim3(x, y, z)` written out
  is read number by number). The tokens must be the same (`CONV[j]` and `CONV[j]`, not `CONV[j]` and `CONV[i]`
  with `i == j`, nor a pointer to the row), and the argument must give the same row each time it is evaluated: in a
  launch, an argument that calls a function at run time, assigns, or has `++` or `--` is an error (a constexpr call
  with constant arguments is a constant, not a call). What is not seen there, a row variable changed between the
  launch parameters and the argument, is left to the run time's comparison of the launch with the facts.
- **the standard alone (`cNN`):** `__STRICT_ANSI__` is defined (the GNU C library's headers then declare only what
  that standard has, unless `_GNU_SOURCE` or the like is defined); trigraphs are read (before C23, which has none;
  `-trigraphs` and `-fno-trigraphs` say so for any mode); `unix` and `linux` are not macros.

Taken in every mode, as gcc and clang do without `-pedantic`: `[[attributes]]`, `#elifdef`, binary constants, mixed
declarations and statements, variable length arrays, designated initialisers, compound literals, `long long`,
`_Static_assert`, `_Generic`, the builtins. `-pedantic` and `-pedantic-errors` are accepted and add no diagnostics.
A plain `inline` definition is an external definition in every mode (GNU89's rule, `__GNUC_GNU_INLINE__`): C99's
rule, under which it is not, is not implemented.

`tests/std.sh` (in `make test`): what a program sees under each of the 30 names, the words that are identifiers
under each standard, and 23 programs that a standard brought or took away, each as gcc 15 and clang 22 have it.

## Known gaps

- Structures are always passed and returned by reference. This differs from
  the platform ABI for structures of 16 bytes or less, so such calls cannot
  be mixed with clang-compiled code. Narrow stack arguments use 4-byte slots.
- Programs load libSystem (the kernel requires it) but import nothing: libc
  makes raw system calls, which Apple does not promise to keep stable.
- No debug information, no dynamic linking (Mach-O; x86-64 Linux has both). Thread-local storage and threads
  only for Linux programs.
- Diagnostics stop at the first error.
- Optimiser: no division by constants other than powers of two, no scalar
  replacement of aggregates, no induction-variable strength reduction, no
  interval splitting in the register allocator (a spilled value lives in
  memory for its whole life; about 1% of values, nearly all in a handful of
  very large functions). Memory forwarding stops at loops and at joins
  other than a plain if/else whose sides store nothing. A branch only
  teaches the optimiser that a value is zero or non-zero (so a repeated
  test folds); it learns no ranges.
- `signal` handlers and `system` are stubs; time functions are UTC only;
  math functions are accurate to a few ulp, not correctly rounded.
- One target so far (arm64 macOS).
