#!/bin/sh
# pxhazard.sh: sass/hazard.c's static check of the scoreboard and stall counts over every kernel the own SASS assembler
# makes of sass/exp/px (and its ultra kernels) and tests/pxstale, for sm_120, sm_89 and sm_103: a reader of a result
# that comes when it comes (load, MUFU, S2R, SHFL, ATOM) must wait for a barrier that stands for it, and a reader of a
# counted result must issue no sooner than the scheduler's own rule (the table's gap, GAP_ANY at most). Any "hazard"
# line fails. A negative case: the same check over a cubin with one wait taken out must find it. No GPU.
CC=${CC:-cc}
T=${TMPDIR:-/tmp}/pxhazard.$$
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
mkdir -p $T/o
(cd sass && $CC -O2 -w -o $T/pxtool $SRC) || { echo "FAIL: pxhazard: pxtool does not build"; rm -rf $T; exit 1; }
bad=0
for sm in 120 89 103; do
    if [ $sm = 120 ]; then P="sass/exp/px/*.ptx sass/exp/px/ultra/*.ptx tests/pxstale/*.ptx"; else P="sass/exp/px/*.ptx tests/pxstale/*.ptx"; fi
    SASS_HAZARD=1 SASS_SM=$sm $T/pxtool bench $T/o $P > $T/out 2> $T/err
    n=$(grep -c '^hazard ' $T/err)
    if [ "$n" != 0 ]; then echo "FAIL: pxhazard: sm_$sm: $n violations"; grep '^hazard ' $T/err | head -5; bad=1; fi
done
# the negative case: tests/pxhazard/neg.cubin is an sm_120 attention kernel with the wait of its first product taken out
SASS_SM=120 $T/pxtool hazard tests/pxhazard/neg.cubin > $T/neg 2>&1
grep -q 'var-read (barriers 0x2 not waited) R148' $T/neg || { echo "FAIL: pxhazard: the wait taken out of neg.cubin is not found"; bad=1; }
rm -rf $T
[ $bad = 0 ] && echo "pxhazard: ok"
exit $bad
