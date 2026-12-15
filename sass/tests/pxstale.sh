#!/bin/sh
# pxstale.sh: a kernel compiled after another in one process (as nwc's precompile children and the run time compile
# hundreds) must come out as it does alone. zero_vec's table, kept by the function's address, was the last
# function's where the next one stood at the same address: an attention kernel's products added to RZ (winding
# --ref 1.6e-1). tests/pxstale: zeros.ptx (accumulator of zeros) then acc.ptx (the same shape, its accumulator
# loaded); acc's cubin after zeros must be byte for byte its cubin alone. No GPU.
CC=${CC:-cc}
T=${TMPDIR:-/tmp}/pxstale.$$
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
mkdir -p $T/two $T/one
($CC -O2 -w -o $T/pxtool $SRC) || { echo "FAIL: pxstale: pxtool does not build"; rm -rf $T; exit 1; }
SASS_SM=120 $T/pxtool bench $T/two tests/pxstale/zeros.ptx tests/pxstale/acc.ptx > $T/out 2>&1
SASS_SM=120 $T/pxtool bench $T/one tests/pxstale/acc.ptx >> $T/out 2>&1
ok=1
[ -s $T/one/acc.ptx.cubin ] && [ -s $T/two/acc.ptx.cubin ] || { ok=0; echo "FAIL: pxstale: no cubin: $(grep -v '^bench' $T/out | head -2)"; }
[ $ok = 1 ] && ! cmp -s $T/one/acc.ptx.cubin $T/two/acc.ptx.cubin && { ok=0; echo "FAIL: pxstale: acc.ptx compiled after zeros.ptx is not as it is alone (a table of the last function kept)"; }
# and the whole corpus in one process forward and backward: each cubin the same either way (mixmma's answer, kept by the
# function's address, was another function's: M3's fp8 attention backward made without its zeroed accumulators after
# some kernels and with them after others, 24.4 against 21.3 ms on an RTX 5060 Ti)
if [ $ok = 1 ]; then
    mkdir -p $T/fw $T/bw
    L=$(ls exp/px/*.ptx exp/px/ultra/*.ptx)
    R=$(printf '%s\n' $L | awk '{a[NR] = $0} END {for (i = NR; i > 0; i--) print a[i]}')
    SASS_SM=120 PX_FAST=1 $T/pxtool bench $T/fw $L > $T/out 2>&1
    SASS_SM=120 PX_FAST=1 $T/pxtool bench $T/bw $R >> $T/out 2>&1
    for f in $T/fw/*.cubin; do
        cmp -s $f $T/bw/${f##*/} || { ok=0; echo "FAIL: pxstale: ${f##*/} is not the same compiled before and after the corpus's other kernels"; }
    done
fi
rm -rf $T
[ $ok = 1 ] && echo "pxstale: a kernel after another as alone"
[ $ok = 1 ]
