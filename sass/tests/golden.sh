#!/bin/sh
# golden.sh [-u]: the lowering's goldens. pxtool (built here by $CC) makes a cubin of every text of exp/px, exp/px/ultra
# and tests/pxstale for sm_120, sm_89 and sm_103 (PX_FAST=1, as nwc runs it), and each cubin's sha256 must be the line
# of tests/golden/sums. A change to the code a kernel gets shows here: check it on a GPU (pxdiff, nwc's gate), then
# write the new sums with -u and commit them with the change.
CC=${CC:-cc}
T=${TMPDIR:-/tmp}/golden.$$; mkdir -p $T
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
($CC -O2 -w -o $T/pxtool $SRC -lm) || { echo "FAIL: golden: pxtool does not build"; rm -rf $T; exit 1; }
for sm in 120 89 103; do
    mkdir -p $T/$sm
    for f in exp/px/*.ptx exp/px/ultra/*.ptx tests/pxstale/*.ptx; do
        PX_FAST=1 SASS_SM=$sm $T/pxtool bench $T/$sm $f > /dev/null 2>&1
        b=$(basename $f).cubin
        if [ -f $T/$sm/$b ]; then s=$(sha256sum < $T/$sm/$b | cut -c1-64); else s=refused; fi
        echo "$sm $f $s"
    done
done > $T/sums
if [ "$1" = -u ]; then mkdir -p tests/golden; cp $T/sums tests/golden/sums; echo "golden: $(wc -l < $T/sums) sums written"; rm -rf $T; exit 0; fi
if cmp -s $T/sums tests/golden/sums; then echo "golden: $(wc -l < $T/sums) cubins as before"; rm -rf $T; exit 0; fi
diff tests/golden/sums $T/sums | grep '^[<>]' | head -10; echo "FAIL: golden: $(diff tests/golden/sums $T/sums | grep -c '^>') cubins differ (tests/golden.sh -u to accept)"
rm -rf $T; exit 1
