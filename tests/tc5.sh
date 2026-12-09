#!/bin/sh
# tc5.sh DIR: tcgen05 (sm_100a / sm_103a) on mcuda's CPU run time: tests/tc5/tc5.cu built --cuda-arch=1030a for each kind
# (bf16, e4m3, block-scaled mxf8f6f4, mxf4, mxf4nvf4), a 128 x N x 256 product (N 128 and 256, the B scales of N 256 in two
# chunks) against the C reference; then the arch check: tcgen05 refused for sm_120a, block-scaled mma.sync for sm_103a.
# With a ptxas on PATH (or PTXAS=) the sm_103a modules (tc5.cu, tma.cu) assemble. GPU=1: run them on the device too (sm_100 / 103).
D=${1:?DIR}; T=build/test/tc5; mkdir -p $T
CC="$D/mcc --target=x86_64-linux-gnu -mno-glibc"
CU="-isystem $D/cuda/include -include $D/cuda/include/mcuda_device.h"
L=$D/linux-x64/cuda/lib
[ -f $L/libcudart.a ] || { echo "tc5: skipped (no $L/libcudart.a: make x64 cuda)"; exit 0; }
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { echo "FAIL tc5: $1"; fail=$((fail + 1)); }
P=${PTXAS:-$(command -v ptxas || echo /usr/local/cuda/bin/ptxas)}
for k in 0 1 2 3 4; do
    if $CC $CU --cuda-arch=1030a -DKIND=$k -c tests/tc5/tc5.cu -o $T/k$k.o --ptx-out=$T/k$k.ptx > $T/k$k.log 2>&1 &&
       $CC -static -o $T/k$k $T/k$k.o -L$L -lcudart -lstdc++ -lpthread -lm >> $T/k$k.log 2>&1; then
        for n in 128 256; do
            MCUDA_BACKEND=${BACKEND:-cpu} timeout ${SECS:-600} $T/k$k $n 128 256 0 1 1 > $T/k$k.$n.out 2>&1
            grep -q '^ok' $T/k$k.$n.out && ok || bad "kind $k N $n: $(grep -v '^kind' $T/k$k.$n.out | head -3)"
        done
        [ -x "$P" ] && { "$P" -arch=sm_103a $T/k$k.ptx -o $T/k$k.cubin > $T/k$k.pas 2>&1 && ok || bad "kind $k: ptxas: $(head -2 $T/k$k.pas)"; }
    else bad "kind $k build: $(tail -2 $T/k$k.log)"; fi
done
if [ -x "$P" ]; then
    $CC $CU --cuda-arch=1030a -DKIND=4 -c tests/tc5/tma.cu -o $T/tma.o --ptx-out=$T/tma.ptx > $T/tma.log 2>&1 &&
        "$P" -arch=sm_103a $T/tma.ptx -o $T/tma.cubin >> $T/tma.log 2>&1 && ok || bad "tma.cu: $(tail -2 $T/tma.log)"
fi
# the arch check: tcgen05 is sm_100a..sm_11x's, the block-scaled mma.sync sm_120a's
$CC $CU --cuda-arch=1200a -c tests/tc5/tc5.cu -o $T/x.o > $T/x.log 2>&1 && bad "sm_120a took tcgen05" ||
    { grep -q "needs sm_100a" $T/x.log && ok || bad "sm_120a: $(tail -1 $T/x.log)"; }
printf '%s\n' '__global__ void k(float *d) { float c0 = 0, c1 = 0, c2 = 0, c3 = 0; unsigned a = 1, b = 2;' \
    '  asm volatile("mma.sync.aligned.m16n8k32.row.col.kind::mxf8f6f4.block_scale.scale_vec::1X.f32.e4m3.e4m3.f32.ue8m0 {%0,%1,%2,%3}, {%4,%4,%4,%4}, {%5,%5}, {%0,%1,%2,%3}, %4, {0, 0}, %5, {0, 0};"' \
    '    : "+f"(c0), "+f"(c1), "+f"(c2), "+f"(c3) : "r"(a), "r"(b)); d[0] = c0 + c1 + c2 + c3; }' > $T/bs.cu
$CC $CU --cuda-arch=1030a -c $T/bs.cu -o $T/bs.o > $T/bs.log 2>&1 && bad "sm_103a took the block-scaled mma.sync" ||
    { grep -q "needs sm_120a" $T/bs.log && ok || bad "sm_103a block scale: $(tail -1 $T/bs.log)"; }
echo "tc5: $pass passed, $fail failed"
[ $fail = 0 ]
