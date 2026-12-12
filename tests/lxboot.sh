#!/bin/sh
# lxboot.sh DIR: the self-hosting check on an x86-64 Linux machine (make bootstrap is the same for macOS), all on
# this machine and all static against mcc's own C library. DIR/mcc (built by cc, with its x86-64 library: make x64)
# builds stage 1; stage 1 builds the C library and stage 2; stage 2 builds the library again and stage 3. Stages 2
# and 3 must be identical, compiler and library; stage 1 should be too (the same sources by the same compiler, run
# as a glibc program and as its own): said, and counted as a failure.
D=${1:?DIR}
T=build/lxboot
if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
    echo "tests/lxboot.sh: this machine is not an x86-64 Linux; nothing run"; exit 0
fi
[ -f $D/linux-x64/lib/libc.a ] || { echo "tests/lxboot.sh: $D/linux-x64/lib/libc.a is not there (make x64)"; exit 1; }
LC_ALL=C; export LC_ALL # src/*.c in one order
rm -rf $T; mkdir -p $T/stage1
$D/mcc --target=x86_64-linux-gnu -mno-glibc -static -o $T/stage1/mcc src/*.c || { echo "FAIL: stage 1"; exit 1; }
sh libc/mklxlibc.sh $T/stage1/mcc $T/stage1 x86_64 > $T/stage1/libc.log 2>&1 || { echo "FAIL: the C library by stage 1"; exit 1; }
for n in 2 3; do
    p=$((n - 1)); mkdir -p $T/stage$n
    $T/stage$p/mcc -mno-glibc -static -o $T/stage$n/mcc src/*.c || { echo "FAIL: stage $n"; exit 1; }
    sh libc/mklxlibc.sh $T/stage$n/mcc $T/stage$n x86_64 > $T/stage$n/libc.log 2>&1 || { echo "FAIL: the C library by stage $n"; exit 1; }
done
st=0
if cmp -s $T/stage2/mcc $T/stage3/mcc && cmp -s $T/stage2/linux-x64/lib/libc.a $T/stage3/linux-x64/lib/libc.a &&
   cmp -s $T/stage2/linux-x64/lib/libc.so $T/stage3/linux-x64/lib/libc.so; then
    echo "bootstrap: stage2 and stage3 are identical"
else
    echo "FAIL: stage2 and stage3 differ"; st=1
fi
if cmp -s $T/stage1/mcc $T/stage2/mcc; then echo "bootstrap: stage1 is identical too"; else echo "FAIL: stage1 differs from stage2"; st=1; fi
exit $st
