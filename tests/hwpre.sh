#!/bin/sh
# hwpre.sh DIR: mcudahw on the card: __mcuda_precompile of a module made at run time (tests/hwpre/pre.c). Needs a GPU (SKIP
# without); run it under the machine's GPU lock.
D=${1:?DIR}; T=build/test/hwpre; mkdir -p $T
$D/mcc -mglibc -I$D/cudahw/include tests/hwpre/pre.c -o $T/pre $D/cudahw/lib64/libcudart.a -ldl -lpthread -lm > $T/build.log 2>&1 \
    || { echo "FAIL hwpre: build: $(tail -2 $T/build.log)"; exit 1; }
out=$($T/pre 2>&1); echo "$out"
case "$out" in *SKIP*) exit 0;; *"
ok"*|ok) exit 0;; *) exit 1;; esac
