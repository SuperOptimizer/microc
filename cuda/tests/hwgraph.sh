#!/bin/sh
# hwgraph.sh DIR: mcudahw on the card: stream capture and CUDA graphs (cuda/tests/hwgraph/graph.cu). Needs a GPU (SKIP without); run it under the machine's GPU lock.
D=${1:?DIR}; T=build/test/hwgraph; mkdir -p $T
CU="-isystem $D/cudahw/include -include $D/cudahw/include/mcuda_device.h -I$D/cudahw/include"
$D/mcc -mglibc $CU --cuda-arch=${CUDA_ARCH:-860} cuda/tests/hwgraph/graph.cu -o $T/graph $D/cudahw/lib64/libcudart.a -ldl -lpthread -lm > $T/build.log 2>&1 \
    || { echo "FAIL hwgraph: build: $(tail -2 $T/build.log)"; exit 1; }
out=$($T/graph 2>&1); echo "$out"
case "$out" in *SKIP*) exit 0;; *"
ok"*|ok) exit 0;; *) exit 1;; esac
