#!/bin/sh
# gspcard.sh DIR [test...]: the CUDA programs of cuda/tests/cuda (NAME.cu, NAME.exp) with mcuda's run time for the GPU and nvrm
# without NVIDIA's kernel driver, on nvrm's made-up card, whose kernels the CPU's engine runs (cuda/tests/gsp/card.c): each
# must print NAME.exp, and the card must have nothing to complain of; then the tests of cuda/tests that want a card
# (hwgraph, hwpre; not hwflags and ctaprof, which are about time). DIR: as cuda/mkcuda.sh MCC DIR hw left it. No GPU.
#   MCC=DIR/mcc      the compiler       JOBS=2   programs at a time       SECS=120  for each
#   GSPCARD_CARDS=2  how many cards there are    GSPCARD_VRAM=16384  MB each has
#   GSPCARD_SKIP     programs left out
# It leaves in DIR/gspcard what any other program can be linked with to run so, after ". DIR/gspcard/env": a toolkit
# like DIR/cudahw's, with the card in its libcudart.a.
#   gspcard.sh DIR lib     only that
D=${1:?DIR}; shift
D=$(cd $D && pwd); MCC=${MCC:-$D/mcc}; S=cuda/tests/cuda; T=${T:-build/test/gspcard}; G=$D/gspcard; I=$G/cudahw/include; L=$G/cudahw/lib64/libcudart.a
mkdir -p $T/out $G/obj $G/fw $G/cache $G/cudahw/lib64 || exit 1
no() { echo "FAIL gspcard: $1"; exit 1; }
[ -d $I ] || cp -R $D/cudahw/include $I
# (the compiler as the tests below call it: with the C library that DIR's run time was built with, MCC's own)
rm -f $G/mcc
cat > $G/mcc <<XEOF
#!/bin/sh
for a; do shift; [ "\$a" = -mglibc ] || set -- "\$@" "\$a"; done
exec $MCC "\$@"
XEOF
chmod +x $G/mcc
cp $D/cudahw/lib64/libcudart.a $L && ar d $L sx_gsp_vfio.o lt.o || no "no $D/cudahw/lib64/libcudart.a"
for f in cuda/ptxexec cuda/ptxops cuda/ptxparse cuda/jit cuda/jitx64 cuda/fpconv cuda/fp_c cuda/tests/gsp/card nvrm/tests/fakecard; do
    $MCC -O2 -fno-strict-aliasing -Icuda -Icuda/include -c $f.c -o $G/obj/$(basename $f).o || no $f.c
done
# cublasLt: our own (NVIDIA's is not here)
$MCC -O2 -DMCUDA_LT_OWN -Icuda -Icuda/include -Icuda/hw -c cuda/hw/lt.c -o $G/obj/lt.o &&
    $MCC -O2 -fmad=false -isystem $I -include $I/mcuda_device.h -c cuda/hw/ltk.cu -o $G/obj/ltk.o || no lt.c
ar rs $L $G/obj/*.o || no "the library"
for l in cublasLt stdc++; do cp $D/cudahw/lib64/lib$l.a $G/cudahw/lib64/; done
# firmware of the right shape, which says nothing to a real card
$MCC -O2 -o $G/mkfw cuda/tests/gsp/mkfw.c && $G/mkfw $G/fw || no mkfw
cat > $G/env <<XEOF
export NVRM_FW=$G/fw NVRM_GSP=1 MCUDA_BACKEND=gpu MCUDA_DRIVER=nvrm MCUDA_SASS=own MCUDA_CACHE=$G/cache
XEOF
[ "$1" = lib ] && exit 0
all=
[ $# -gt 0 ] || all=1
[ $# -gt 0 ] || set -- $(for f in $S/*.cu; do n=$(basename $f .cu); case " $GSPCARD_SKIP " in *" $n "*) ;; *) [ -f $S/$n.exp ] && echo $n;; esac; done)
export MCC S T L I G SECS
one='
t=$0
ga=$(sed -n "1s/.*arch=compute_\([0-9]*a\{0,1\}\),.*/\1/p" $S/$t.cu)
$MCC -O2 -isystem $I -include $I/mcuda_device.h ${ga:+--cuda-arch=sm_$ga} -c $S/$t.cu -o $T/$t.o > $T/out/$t.err 2>&1 &&
    $MCC -o $T/$t $T/$t.o $L -lm -lpthread -ldl >> $T/out/$t.err 2>&1 || { echo "FAIL $t: build: see $T/out/$t.err"; exit 0; }
. $G/env
timeout ${SECS:-120} $T/$t > $T/out/$t.out 2> $T/out/$t.err
r=$?
if [ $r = 0 ] && cmp -s $T/out/$t.out $S/$t.exp; then echo "ok $t"; else echo "FAIL $t: exit $r; diff $T/out/$t.out $S/$t.exp"; fi'
printf '%s\n' "$@" | xargs -P ${JOBS:-2} -n 1 sh -c "$one" > $T/log
if [ -n "$all" ]; then
    for t in hwgraph hwpre; do
        if (. $G/env; sh cuda/tests/$t.sh $G) > $T/out/$t.out 2>&1 && ! grep -q 'SKIP\|FAIL' $T/out/$t.out; then echo "ok $t"; else echo "FAIL $t: see $T/out/$t.out"; fi
    done > $T/log2; cat $T/log2 >> $T/log
fi
grep FAIL $T/log | sort
echo "gspcard: $(grep -c '^ok' $T/log) pass, $(grep -c FAIL $T/log) fail"
! grep -q FAIL $T/log
