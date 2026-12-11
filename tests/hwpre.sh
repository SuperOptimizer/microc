#!/bin/sh
# hwpre.sh DIR: mcudahw on the card: __mcuda_precompile of a module made at run time (tests/hwpre/pre.c). Needs a GPU (SKIP
# without); run it under the machine's GPU lock.
# (the run time of `make cuda`, DIR/cuda: the CPU's and the GPU's in one libcudart.a, as nwc links it; DIR/cudahw where an
# older build made one of its own)
D=${1:?DIR}; T=build/test/hwpre; mkdir -p $T
C=$D/cuda; [ -f $C/lib64/libcudart.a ] || C=$D/cudahw
$D/mcc -static -isystem $C/include tests/hwpre/pre.c -o $T/pre -L$C/lib64 -lcudart -lpthread -lm > $T/build.log 2>&1 \
    || { echo "FAIL hwpre: build: $(tail -2 $T/build.log)"; exit 1; }
out=$($T/pre 2>&1); echo "$out"
case "$out" in *SKIP*) exit 0;; *"
ok"*|ok) exit 0;; *) exit 1;; esac
