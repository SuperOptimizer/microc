#!/bin/sh
# pxasm.sh: texts our SASS assembler (pxtool bench, as the run time makes a kernel's cubin) once got wrong; each in
# tests/pxasm must become a cubin, and where it has a `// expect: WORD` line and nvdisasm is here (CUDA_BIN, default
# /usr/local/cuda-13/bin), the cubin's disassembly must have that word. No GPU; the CUDA toolkit only for the expects.
CC=${CC:-cc}
T=${TMPDIR:-/tmp}/pxasm.$$
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
DIS=${CUDA_BIN:-/usr/local/cuda-13/bin}/nvdisasm
mkdir -p $T
(cd sass && $CC -O2 -w -o $T/pxtool $SRC) || { echo "FAIL: pxasm: pxtool does not build"; rm -rf $T; exit 1; }
n=0; bad=0
for f in tests/pxasm/*.ptx; do
    n=$((n + 1))
    $T/pxtool bench $T $f > $T/out 2>&1
    b=$(basename $f)
    [ -s $T/$b.cubin ] || { bad=$((bad + 1)); echo "FAIL: pxasm: $b: $(grep -v '^bench' $T/out | cut -c41-)"; continue; }
    w=$(sed -n 's#^// expect: ##p' $f)
    if [ -n "$w" ] && [ -x "$DIS" ] && ! "$DIS" $T/$b.cubin | grep -q "\b$w\b"; then bad=$((bad + 1)); echo "FAIL: pxasm: $b: no $w"; fi
done
rm -rf $T
[ $bad = 0 ] && echo "pxasm: $n texts assembled"
[ $bad = 0 ]
