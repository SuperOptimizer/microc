#!/bin/sh
# pxdiff.sh CASEDIR: the own-SASS-against-ptxas predicate of a PTX case (k.ptx, case.txt: the format of pxreduce.c).
# k.ptx is made a cubin by our assembler (pxtool bench, as the run time makes a kernel's) and by ptxas, and pxdiff runs
# the entry from both on the same inputs (a GPU). Exit 0: the out buffers agree; 1: they differ, with pxdiff's line
# `out <i> idx <n> own <hex> ref <hex> <model>` on standard output; 2: the case is no case (ptxas refuses the PTX, our
# assembler refuses it, the reference faults, no GPU). The tools are built once from this checkout's sass/ into
# PXDIFF_BIN (default ~/.cache/pxdiff/<the sources' checksum>). CUDA_BIN: ptxas (default /usr/local/cuda-13/bin);
# SASS_ARCH (default sm_120a).
C=${1:?usage: pxdiff.sh CASEDIR}
H=$(cd "$(dirname "$0")" && pwd)
CUDA=${CUDA_BIN:-/usr/local/cuda-13/bin}
ARCH=${SASS_ARCH:-sm_120a}
[ -f "$C/k.ptx" ] && [ -f "$C/case.txt" ] || exit 2
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
B=${PXDIFF_BIN:-$HOME/.cache/pxdiff/$(cd $H && cat $SRC pxdiff.c *.h | cksum | cut -d' ' -f1)}
if [ ! -x $B/pxtool ] || [ ! -x $B/pxdiff ]; then
    mkdir -p $B
    (cd $H && ${CC:-cc} -O2 -w -o $B/pxtool.$$ $SRC && ${CC:-cc} -O2 -w -o $B/pxdiff.$$ pxdiff.c -ldl) || exit 2
    mv $B/pxtool.$$ $B/pxtool && mv $B/pxdiff.$$ $B/pxdiff
fi
T=$(mktemp -d "${TMPDIR:-/tmp}/pxdiff.XXXXXX") || exit 2
$B/pxtool bench $T "$C/k.ptx" > $T/own.log 2>&1
"$CUDA/ptxas" -arch=$ARCH -O3 "$C/k.ptx" -o $T/ref.cubin > $T/ref.log 2>&1
if [ -f $T/k.ptx.cubin ] && [ -f $T/ref.cubin ]; then
    $B/pxdiff "$C/case.txt" $T/k.ptx.cubin $T/ref.cubin "$C"
    r=$?
else
    r=2
fi
rm -f $T/k.ptx.cubin $T/ref.cubin $T/own.log $T/ref.log
rmdir $T
exit $r
