#!/bin/sh
# pxhost.sh DIR: the own SASS assembler's cubins must not depend on the compiler that built it. DIR/mcc builds pxtool from
# sass/ for x86-64 Linux (as the run time's px is built) and, where the machine has one, cc -O2 builds it again; both make each
# text of tests/pxhost (nwc kernels that differed) and sass/exp/px/ultra a cubin as the run time does (pxtool bench), and
# every cubin must be the same bytes. C leaves the order of a call's arguments unspecified (gcc evaluates them right to left,
# mcc left to right): px_isel's E(..., VR(..), VR(..)) made its temporaries in the other order under gcc, and 124 of ink3d's
# 1,815 kernels came out different. tests/evalorder.py finds such calls in sass/ without building anything (also run here).
D=${1:?DIR}; T=build/pxhost; rm -rf $T; mkdir -p $T/mcc $T/cc
LC_ALL=C; export LC_ALL
bad=0
if command -v python3 > /dev/null 2>&1; then
    python3 tests/evalorder.py sass/*.c || { echo "FAIL pxhost: calls whose arguments have more than one effect (above)"; bad=1; }
fi
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
M=$(cd $D && pwd)/mcc; O=$(pwd)/$T
(cd sass && $M --target=x86_64-linux-gnu -mno-glibc -w -o $O/px.mcc $SRC) || { echo "FAIL pxhost: mcc does not build pxtool"; exit 1; }
command -v cc > /dev/null 2>&1 || { echo "pxhost: no cc here: the scan only"; exit $bad; }
(cd sass && cc -O2 -w -o $O/px.cc $SRC) || { echo "FAIL pxhost: cc does not build pxtool"; exit 1; }
n=0
for f in tests/pxhost/*.ptx sass/exp/px/ultra/*.ptx; do
    grep -q "call.*, __mcuda_" $f && continue   # (the library's functions: the run time links them in)
    $T/px.mcc bench $T/mcc $f > /dev/null 2>&1
    $T/px.cc bench $T/cc $f > /dev/null 2>&1
    b=$(basename $f).cubin; n=$((n + 1))
    [ -f $T/mcc/$b ] || { echo "FAIL pxhost: $f: the mcc build makes no cubin"; bad=1; continue; }
    cmp -s $T/mcc/$b $T/cc/$b || { echo "FAIL pxhost: $f: the cc build's cubin is not the mcc build's"; bad=1; }
done
[ $bad = 0 ] && echo "pxhost: $n texts, the same cubins from pxtool built by mcc and by cc"
exit $bad
