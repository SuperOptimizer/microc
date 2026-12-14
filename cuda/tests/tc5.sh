#!/bin/sh
# tc5.sh DIR: tcgen05 and TMA (sm_100a / sm_103a) on mcuda's CPU run time: cuda/tests/tc5/tc5.cu built --cuda-arch=1030a for each kind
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
    if $CC $CU --cuda-arch=1030a -DKIND=$k -c cuda/tests/tc5/tc5.cu -o $T/k$k.o --ptx-out=$T/k$k.ptx > $T/k$k.log 2>&1 &&
       $CC -static -o $T/k$k $T/k$k.o -L$L -lcudart -lstdc++ -lpthread -lm >> $T/k$k.log 2>&1; then
        for n in 128 256; do
            MCUDA_BACKEND=${BACKEND:-cpu} timeout ${SECS:-600} $T/k$k $n 128 256 0 1 1 > $T/k$k.$n.out 2>&1
            grep -q '^ok' $T/k$k.$n.out && ok || bad "kind $k N $n: $(grep -v '^kind' $T/k$k.$n.out | head -3)"
        done
        [ -x "$P" ] && { "$P" -arch=sm_103a $T/k$k.ptx -o $T/k$k.cubin > $T/k$k.pas 2>&1 && ok || bad "kind $k: ptxas: $(head -2 $T/k$k.pas)"; }
    else bad "kind $k build: $(tail -2 $T/k$k.log)"; fi
done
# CUDA_VISIBLE_DEVICES on the CPU's run time: a job given the second GPU (=1) still has the one device; -1 hides it
if [ -x $T/k0 ]; then
    CUDA_VISIBLE_DEVICES=1 MCUDA_BACKEND=cpu timeout ${SECS:-600} $T/k0 128 128 256 0 1 1 > $T/vis1.out 2>&1
    grep -q '^ok' $T/vis1.out && ok || bad "CUDA_VISIBLE_DEVICES=1 on the CPU: $(head -2 $T/vis1.out)"
    CUDA_VISIBLE_DEVICES=-1 MCUDA_BACKEND=cpu timeout ${SECS:-600} $T/k0 128 128 256 0 1 1 > $T/vis0.out 2>&1
    grep -q '^ok' $T/vis0.out && bad "CUDA_VISIBLE_DEVICES=-1 on the CPU: a device" || ok
fi
# TMA: box loads / stores (3-D, partly outside, every swizzle, the bytes expected before and after), a 1-D bulk copy;
# the tcgen05 GEMM fed by TMA (tma.cu, 2 x 2 tiles of 128 x 256, K 512) for each kind
if $CC $CU --cuda-arch=1030a -c cuda/tests/tc5/tmap.cu -o $T/tmap.o --ptx-out=$T/tmap.ptx > $T/tmap.log 2>&1 &&
   $CC -static -o $T/tmap $T/tmap.o -L$L -lcudart -lstdc++ -lpthread -lm >> $T/tmap.log 2>&1; then
    MCUDA_BACKEND=${BACKEND:-cpu} timeout ${SECS:-600} $T/tmap > $T/tmap.out 2>&1
    grep -q '^ok' $T/tmap.out && ok || bad "tmap: $(head -3 $T/tmap.out)"
else bad "tmap build: $(tail -2 $T/tmap.log)"; fi
for k in 0 3; do
    if $CC $CU --cuda-arch=1030a -DKIND=$k -c cuda/tests/tc5/tma.cu -o $T/tma$k.o > $T/tma$k.log 2>&1 &&
       $CC -static -o $T/tma$k $T/tma$k.o -L$L -lcudart -lstdc++ -lpthread -lm >> $T/tma$k.log 2>&1; then
        MCUDA_BACKEND=${BACKEND:-cpu} timeout ${SECS:-600} $T/tma$k 256 256 512 2 1 > $T/tma$k.out 2>&1
        grep -q '^ok' $T/tma$k.out && ok || bad "tma kind $k: $(grep -v '^tma kind' $T/tma$k.out | head -3)"
    else bad "tma kind $k build: $(tail -2 $T/tma$k.log)"; fi
done
# the persistent GEMM (tmp.cu): 3 CTAs walking 9 tiles, two accumulators; a cluster of one (barrier.cluster, the multicast
# forms); ptxas takes its 2 x 2 cluster form
for k in 0 1; do
    if $CC $CU --cuda-arch=1030a -DKIND=$k -DCM=1 -DCN=1 -DCL=1 -c cuda/tests/tc5/tmp.cu -o $T/tmp$k.o > $T/tmp$k.log 2>&1 &&
       $CC -static -o $T/tmp$k $T/tmp$k.o -L$L -lcudart -lstdc++ -lpthread -lm >> $T/tmp$k.log 2>&1; then
        MCUDA_BACKEND=${BACKEND:-cpu} timeout ${SECS:-600} $T/tmp$k 128 384 256 3 1 3 > $T/tmp$k.out 2>&1
        grep -q '^ok' $T/tmp$k.out && ok || bad "tmp kind $k: $(grep -v '^tmp ' $T/tmp$k.out | head -3)"
    else bad "tmp kind $k build: $(tail -2 $T/tmp$k.log)"; fi
done
if [ -x "$P" ]; then
    $CC $CU --cuda-arch=1030a -DCM=2 -DCN=2 -DCL=4 -c cuda/tests/tc5/tmp.cu -o $T/tmc.o --ptx-out=$T/tmc.ptx > $T/tmc.log 2>&1 &&
        "$P" -arch=sm_103a $T/tmc.ptx -o $T/tmc.cubin >> $T/tmc.log 2>&1 && ok || bad "tmp.cu 2 x 2: $(tail -2 $T/tmc.log)"
    "$P" -arch=sm_103a $T/tmap.ptx -o $T/tmap.cubin > $T/tmap.pas 2>&1 && ok || bad "tmap: ptxas: $(head -2 $T/tmap.pas)"
    $CC $CU --cuda-arch=1030a -DKIND=4 -c cuda/tests/tc5/tma.cu -o $T/tma.o --ptx-out=$T/tma.ptx > $T/tma.log 2>&1 &&
        "$P" -arch=sm_103a $T/tma.ptx -o $T/tma.cubin >> $T/tma.log 2>&1 && ok || bad "tma.cu: $(tail -2 $T/tma.log)"
fi
# the fp8 mma.sync (no such instruction on sm_10x: f16 and HMMA there)
if $CC $CU --cuda-arch=1030a -c cuda/tests/tc5/q8.cu -o $T/q8.o > $T/q8.log 2>&1 &&
   $CC -static -o $T/q8 $T/q8.o -L$L -lcudart -lstdc++ -lpthread -lm >> $T/q8.log 2>&1; then
    MCUDA_BACKEND=${BACKEND:-cpu} timeout ${SECS:-600} $T/q8 > $T/q8.out 2>&1
    grep -q '^ok' $T/q8.out && ok || bad "q8: $(head -3 $T/q8.out)"
else bad "q8 build: $(tail -2 $T/q8.log)"; fi
# the arch check: tcgen05 is sm_100a..sm_11x's, the block-scaled mma.sync sm_120a's
$CC $CU --cuda-arch=1200a -c cuda/tests/tc5/tc5.cu -o $T/x.o > $T/x.log 2>&1 && bad "sm_120a took tcgen05" ||
    { grep -q "needs sm_100a" $T/x.log && ok || bad "sm_120a: $(tail -1 $T/x.log)"; }
printf '%s\n' '__global__ void k(float *d) { float c0 = 0, c1 = 0, c2 = 0, c3 = 0; unsigned a = 1, b = 2;' \
    '  asm volatile("mma.sync.aligned.m16n8k32.row.col.kind::mxf8f6f4.block_scale.scale_vec::1X.f32.e4m3.e4m3.f32.ue8m0 {%0,%1,%2,%3}, {%4,%4,%4,%4}, {%5,%5}, {%0,%1,%2,%3}, %4, {0, 0}, %5, {0, 0};"' \
    '    : "+f"(c0), "+f"(c1), "+f"(c2), "+f"(c3) : "r"(a), "r"(b)); d[0] = c0 + c1 + c2 + c3; }' > $T/bs.cu
$CC $CU --cuda-arch=1030a -c $T/bs.cu -o $T/bs.o > $T/bs.log 2>&1 && bad "sm_103a took the block-scaled mma.sync" ||
    { grep -q "needs sm_120a" $T/bs.log && ok || bad "sm_103a block scale: $(tail -1 $T/bs.log)"; }
echo "tc5: $pass passed, $fail failed"
[ $fail = 0 ]
