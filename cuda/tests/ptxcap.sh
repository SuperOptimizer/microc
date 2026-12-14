#!/bin/sh
# ptxcap.sh DIR: a driver that reads older PTX than the kernels are written in stops the program with one message naming the
# CUDA version it needs (cuda/hw/mod.c job_check_version), instead of one JIT error per kernel. Needs an NVIDIA GPU of sm_120
# and x86-64 Linux. MCUDA_PTXDOWN=1: the texts under the driver's version instead, no message (DIR from make x64 cuda); MCUDA_PTXVER stands in for an older driver: 9.0 is a 13.0-class one.
D=$(cd "$1" && pwd); L=$D/linux-x64/cuda; T=build/ptxcap
CC="$D/mcc --target=x86_64-linux-gnu -mno-glibc"
rm -rf $T; mkdir -p $T/cache
cat > $T/k.cu <<'EOF'
#include <stdio.h>
#include <cuda_runtime.h>
__global__ void add1(int *p) { p[threadIdx.x] += 1; }
int main(void)
{
    int *d, h[32] = {0};
    cudaMalloc((void **)&d, sizeof h);
    cudaMemcpy(d, h, sizeof h, cudaMemcpyHostToDevice);
    add1<<<1, 32>>>(d);
    cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost);
    printf("%d %d\n", h[0], h[31]);
    return cudaGetLastError() != cudaSuccess;
}
EOF
CU="-isystem $D/cuda/include -include $D/cuda/include/mcuda_device.h"
$CC $CU --cuda-arch=1200a -c $T/k.cu -o $T/k.o && $CC -o $T/k $T/k.o -L$L/lib -lcudart -lcublasLt -lstdc++ || { echo "FAIL: ptxcap (build)"; exit 1; }
pass=0; fail=0
check() { # NAME WANT_STATUS WANT_TEXT, after a run into $T/out / $T/err
    if [ "$st" = "$2" ] && grep -q "$3" $T/out $T/err; then pass=$((pass + 1)); else fail=$((fail + 1)); echo "FAIL: ptxcap $1 (status $st)"; cat $T/err | head -3; fi
}
export MCUDA_BACKEND=gpu MCUDA_CACHE=$PWD/$T/cache
./$T/k > $T/out 2> $T/err; st=$?; check native 0 '^1 1$'
# (mcc writes .version 9.0 where a unit needs nothing of 9.1 - this one: a 13.0-class driver runs it as it is; the message
# is a 12.9-class driver's, which reads up to 8.8)
MCUDA_PTXVER=9.0 ./$T/k > $T/out 2> $T/err; st=$?; check cap90 0 '^1 1$'
MCUDA_PTXVER=8.8 ./$T/k > $T/out 2> $T/err; st=$?; check cap88 1 'reads PTX up to 8.8, the kernels are PTX 9.0: they need a driver of CUDA 13.0 or newer'
[ $(grep -c 'mcuda' $T/err) = 1 ] && pass=$((pass + 1)) || { fail=$((fail + 1)); echo "FAIL: ptxcap cap88 (more than the one message)"; }
MCUDA_PTXVER=8.8 MCUDA_LOAD_SOFT=1 ./$T/k > $T/out 2> $T/err; st=$?; check soft 0 'reads PTX up to 8.8'
MCUDA_PTXVER=8.8 MCUDA_PTXDOWN=1 ./$T/k > $T/out 2> $T/err; st=$?; check down 0 '^1 1$'
[ $(grep -c 'mcuda' $T/err) = 0 ] && pass=$((pass + 1)) || { fail=$((fail + 1)); echo "FAIL: ptxcap down (a message)"; }
MCUDA_PTXVER=9.1 ./$T/k > $T/out 2> $T/err; st=$?; check cap91 0 '^1 1$'
echo "ptxcap: $pass passed, $fail failed"
[ $fail = 0 ]
