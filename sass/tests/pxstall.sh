#!/bin/sh
# pxstall.sh: a register choice that never ends is given up, and the kernel is compiled another way. tests/pxstall/stall.ptx is a
# known fault of px_ra.c's: every round puts as many values into the frame as the one before, for ever, in every order px_cc
# tries but the last. It is a direct conv's kernel of one of nwc's random graphs, tests/pxstall/graph.txt (seed 1209 of the
# `nwc fuzz -c` of 25 Dec 2026; `NWC_GEMM=bf16 nwc fuzz --replay graph.txt` runs it), cut from 4461 lines by removing what
# does not matter. Until then the compile hung.
# Looked at here: it ends, with a cubin, and says why (PX_RASTALL, PX_SPILLLOG). A later px_ra.c that finds registers for it needs
# no giving up: then the last check goes, and the case stays. No GPU.
CC=${CC:-cc}
T=${TMPDIR:-/tmp}/pxstall.$$
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
command -v timeout > /dev/null 2>&1 || { echo "pxstall: skipped (no timeout)"; exit 0; }
mkdir -p $T/o
($CC -O2 -w -o $T/pxtool $SRC) || { echo "FAIL: pxstall: pxtool does not build"; rm -rf $T; exit 1; }
SASS_SM=120 PX_FAST=1 PX_SPILLLOG=1 timeout 300 $T/pxtool bench $T/o tests/pxstall/stall.ptx > $T/out 2>&1
rc=$? ok=1
[ $rc != 124 ] || { ok=0; echo "FAIL: pxstall: not compiled in 300 s"; }
[ $ok = 0 ] || [ -s $T/o/stall.ptx.cubin ] || { ok=0; echo "FAIL: pxstall: no cubin (exit $rc): $(tail -1 $T/out | cut -c1-200)"; }
[ $ok = 0 ] || grep -q 'the registers do not fit' $T/out || { ok=0; echo "FAIL: pxstall: nothing was given up: is the fault mended? Then this check can go"; }
rm -rf $T
[ $ok = 1 ] && echo "pxstall: a register choice without an end given up, the kernel compiled another way"
[ $ok = 1 ]
