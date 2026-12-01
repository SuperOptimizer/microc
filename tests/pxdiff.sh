#!/bin/sh
# pxdiff.sh MCC [FLAGS...]: the optimiser against itself on a real program. sass/'s px (30000 lines: a parser, an
# instruction selector, a register allocator, a scheduler and an assembler for the GPU) is built by MCC at -O0 and
# at -O1, -O2, -O3 and -O3 -march=native, and each build assembles the PTX of ultra's kernels (sass/exp/px/ultra):
# the cubins must be the same byte for byte as the -O0 build's. px has no reason to differ, so a difference is a
# miscompiled px (2026-12-01: two, a phi's argument left behind by opt_cfg_clean after loop unswitching, and a
# parallel copy of phis that read the low half of a counter already written). No GPU and nothing of NVIDIA's is
# needed. On x86-64 Linux, where what MCC makes runs: sh tests/pxdiff.sh build/stage0/mcc   (FLAGS: e.g. -mglibc)
# LEVELS="-O2" narrows the builds compared; a failing text is kept in build/test/pxdiff with both cubins.
MCC=${1:?usage: pxdiff.sh MCC [FLAGS...]}; shift
case $MCC in /*) ;; *) MCC=$(pwd)/$MCC;; esac
D=$(pwd)/build/test/pxdiff; T=$(pwd)/sass/exp/px/ultra
SRC="pxtool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c"
mkdir -p $D || exit 1
build() { # build NAME LEVEL...: px by MCC at that level, the files side by side
    n=$1; shift; mkdir -p $D/$n; objs=; pids=
    for f in $SRC; do
        (cd sass && $MCC $FLAGS "$@" -w -c $f -o $D/$n/${f%.c}.o) & pids="$pids $!"
        objs="$objs $D/$n/${f%.c}.o"
    done
    for p in $pids; do wait $p || return 1; done
    $MCC $FLAGS -o $D/$n/px $objs
}
FLAGS="$*"; fail=0; texts=
for f in $T/*.ptx; do
    grep -q "call.*, __mcuda_" $f || texts="$texts $(basename $f .ptx)" # (elem: needs the device library beside it)
done
build O0 -O0 || { echo "FAIL: pxdiff: px does not build at -O0"; exit 1; }
for t in $texts; do $D/O0/px elf $D/O0/$t.cubin $T/$t.ptx > /dev/null 2>&1 & done; wait
for l in ${LEVELS:--O1 -O2 -O3 -O3,-march=native}; do
    n=$(echo "$l" | tr -d ',=-'); set -- $(echo "$l" | tr ',' ' ')
    build $n "$@" || { echo "FAIL: pxdiff: px does not build at $*"; fail=1; continue; }
    for t in $texts; do $D/$n/px elf $D/$n/$t.cubin $T/$t.ptx > /dev/null 2>&1 & done; wait
    bad=
    for t in $texts; do
        [ -s $D/O0/$t.cubin ] && cmp -s $D/O0/$t.cubin $D/$n/$t.cubin || bad="$bad $t"
    done
    if [ -z "$bad" ]; then echo "ok pxdiff $* ($(echo $texts | wc -w) texts)"; else echo "FAIL: pxdiff $*:$bad (the cubins differ from -O0's)"; fail=1; fi
done
exit $fail
