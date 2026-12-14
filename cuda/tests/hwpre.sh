#!/bin/sh
# hwpre.sh DIR: mcudahw on the card: __mcuda_precompile and __mcuda_load of a module made at run time (cuda/tests/hwpre/pre.c). Needs a GPU (SKIP
# without); run it under the machine's GPU lock.
# (x86-64 Linux: the run time `make x64 cuda` builds, DIR/linux-x64/cuda, the CPU's and the GPU's in one libcudart.a, as nwc
# links it; DIR/cudahw where an older build made one of its own)
D=${1:?DIR}; T=build/test/hwpre; mkdir -p $T
if [ -f $D/linux-x64/cuda/lib/libcudart.a ]; then
    L=$D/linux-x64/cuda
    $D/mcc --target=x86_64-linux-gnu -mno-glibc -I$L/include cuda/tests/hwpre/pre.c -o $T/pre -L$L/lib -lcudart -lpthread -lm > $T/build.log 2>&1 \
        || { echo "FAIL hwpre: build: $(tail -2 $T/build.log)"; exit 1; }
else
    $D/mcc -mglibc -I$D/cudahw/include cuda/tests/hwpre/pre.c -o $T/pre $D/cudahw/lib64/libcudart.a -ldl -lpthread -lm > $T/build.log 2>&1 \
        || { echo "FAIL hwpre: build: $(tail -2 $T/build.log)"; exit 1; }
fi
out=$($T/pre 2>&1); echo "$out"
case "$out" in *SKIP*) exit 0;; *"
ok"*|ok) exit 0;; *) exit 1;; esac
