#!/bin/sh
# pxasm.sh: texts our SASS assembler (pxtool bench, as the run time makes a kernel's cubin) once refused; each in
# tests/pxasm must become a cubin. No GPU, no CUDA toolkit.
CC=${CC:-cc}
T=${TMPDIR:-/tmp}/pxasm.$$
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
mkdir -p $T
(cd sass && $CC -O2 -w -o $T/pxtool $SRC) || { echo "FAIL: pxasm: pxtool does not build"; rm -rf $T; exit 1; }
n=0; bad=0
for f in tests/pxasm/*.ptx; do
    n=$((n + 1))
    $T/pxtool bench $T $f > $T/out 2>&1
    b=$(basename $f)
    [ -s $T/$b.cubin ] || { bad=$((bad + 1)); echo "FAIL: pxasm: $b: $(grep -v '^bench' $T/out | cut -c41-)"; }
done
rm -rf $T
[ $bad = 0 ] && echo "pxasm: $n texts assembled"
[ $bad = 0 ]
