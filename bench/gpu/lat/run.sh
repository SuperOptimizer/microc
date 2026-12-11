#!/bin/sh
# run.sh [MCC_INSTALL]: lat.cu (dependent-chain latency and independent throughput of one instruction class a kernel, clocks
# per instruction from clock64) built static against an mcc install, then run with mcc's own SASS and with the driver's
# (ptxas). For the per-arch scheduler tables (sass/schedtab*.c). MCUDA_PTXDOWN=1 for drivers older than PTX 8.5 (CUDA 12.4).
D=${1:-$HOME/.local/mcc}; shift 2>/dev/null
H=$(cd "$(dirname "$0")" && pwd)
O=${TMPDIR:-/tmp}/mcc-lat.$$
mkdir -p $O && cd $O || exit 1
$D/mcc -O2 -static -isystem $D/cuda/include -include $D/cuda/include/mcuda_device.h -c $H/lat.cu -o lat.o &&
    $D/mcc -static -o lat lat.o -L$D/cuda/lib64 -lcudart -lpthread -lm || exit 1
for m in own driver; do
    echo "== MCUDA_SASS=$m"
    MCUDA_BACKEND=gpu MCUDA_SASS=$m ./lat "$@" 2>&1
done
rm -f lat lat.o && rmdir $O
