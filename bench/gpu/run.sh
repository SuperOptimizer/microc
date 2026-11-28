#!/bin/sh
# sh bench/gpu/run.sh BUILD [KERNEL]: kern.cu built by mcc (on mcudahw, the GPU's run time) and by nvcc, both run
# on this machine's GPU; a table of the times per launch and whether the outputs agree. Wants NVIDIA's driver,
# and nvcc (NVCC, or /usr/local/cuda/bin/nvcc) for the second column. The two PTX texts and nvcc's machine code
# are left in build/gpubench (mcc.ptx, nvcc.ptx, nvcc.sass) for reading side by side.
#   MCC_...=1 in the environment reaches mcc (the kill switches of src/ptx.c): a way to time one change.
#   TRIES=N   rounds per kernel in a run (the best counts; default 5);  RUNS=N   runs of each program (default 3)
set -e
D=$1; K=${2:-all}
T=build/gpubench
L=$D/linux-x64/cuda
NVCC=${NVCC:-/usr/local/cuda/bin/nvcc}
mkdir -p $T
CC="$D/mcc --target=x86_64-linux-gnu -mno-glibc"
$CC -isystem $D/cuda/include -include $D/cuda/include/mcuda_device.h -I$L/include -Icuda --ptx-out=$T/mcc.ptx -c bench/gpu/kern.cu -o $T/kern.o
$CC -o $T/kern-mcc $T/kern.o -L$L/lib -lcudart -lcublasLt -lstdc++
# (a GPU's clock moves between runs by some 8 %: the two programs take turns RUNS times, and a kernel's time is its least)
best() { awk '{ k = $1; if (!(k in t)) { o[++n] = k; t[k] = $2; r[k] = $4 " " $5 } else if ($2 < t[k]) t[k] = $2 }
              END { for (i = 1; i <= n; i++) printf "%-8s %9.1f us  %s\n", o[i], t[o[i]], r[o[i]] }' "$@"; }
if [ -x $NVCC ]; then
    $NVCC -O3 -w -o $T/kern-nvcc bench/gpu/kern.cu
    $NVCC -O3 -w -ptx -o $T/nvcc.ptx bench/gpu/kern.cu
    $(dirname $NVCC)/cuobjdump -sass $T/kern-nvcc > $T/nvcc.sass 2>/dev/null || :
fi
: > $T/mcc.all; : > $T/nvcc.all
r=0
while [ $r -lt ${RUNS:-3} ]; do
    MCUDA_BACKEND=gpu MCUDA_CACHE=$PWD/$T/cache $T/kern-mcc $K ${TRIES:-5} >> $T/mcc.all
    [ -x $NVCC ] && $T/kern-nvcc $K ${TRIES:-5} >> $T/nvcc.all
    r=$((r + 1))
done
best $T/mcc.all > $T/mcc.out
if [ -x $NVCC ]; then
    best $T/nvcc.all > $T/nvcc.out
    paste $T/mcc.out $T/nvcc.out | awk 'BEGIN { printf "%-8s %10s %10s %7s  %s\n", "kernel", "mcc us", "nvcc us", "ratio", "output" }
        { same = ($4 == $9) ? "same" : ($5 == $10 ? "same sum" : "DIFFERS " $5 " " $10)
          printf "%-8s %10.1f %10.1f %7.2f  %s\n", $1, $2, $7, $2 / $7, same }'
else
    cat $T/mcc.out
fi
