#!/bin/sh
# fastrepro.sh DIR: what mcc writes must not depend on the floating-point options mcc itself was built with. DIR/mcc builds mcc
# twice against the x86-64 Linux library, once with -ffast-math and once without (and, where the machine has a C compiler, cc
# builds it a third time with -Ofast: gcc's start-up code then also sets flush-to-zero); all of them compile a corpus that is
# heavy in floating-point constants - tests/c, tests/fp/consts.c, the math library, strtod, the float emulators - at -O3,
# -O3 -ffast-math and -O0, and every object must be the same bytes. The compiler computes constants with integers (src/sf.c):
# this is the test that nothing of its own arithmetic decides a byte.
D=${1:?DIR}; T=build/fastrepro; rm -rf $T; mkdir -p $T/fast $T/strict $T/cc
LC_ALL=C; export LC_ALL
C="--target=x86_64-linux-gnu -mno-glibc"
$D/mcc $C -ffast-math -o $T/mcc.fast src/*.c || { echo "FAIL fastrepro: building mcc with -ffast-math"; exit 1; }
$D/mcc $C -fno-fast-math -o $T/mcc.strict src/*.c || { echo "FAIL fastrepro: building mcc without it"; exit 1; }
for w in fast strict; do mkdir -p $T/$w.d && mv $T/mcc.$w $T/$w.d/mcc && ln -s "$(cd $D && pwd)/linux-x64" $T/$w.d/linux-x64; done
have_cc=0
if command -v cc > /dev/null 2>&1 && cc -std=c89 -w -Ofast -o $T/mcc.cc src/*.c 2> /dev/null; then
    have_cc=1; mkdir -p $T/cc.d && mv $T/mcc.cc $T/cc.d/mcc && ln -s "$(cd $D && pwd)/linux-x64" $T/cc.d/linux-x64
fi
n=0; bad=0
for f in tests/c/*.c tests/fp/*.c libc/src/math*.c libc/src/strtod.c libc/src/f16.c libc/linux/sys/x86_64/math*.c vm/fp.c cuda/ptxops.c cuda/fpconv.c; do
    for o in "-O3" "-O3 -ffast-math" "-O0"; do
        b=$(basename $f .c)$(echo "$o" | tr -d ' -'); n=$((n + 1))
        for w in fast strict cc; do
            [ $w = cc ] && [ $have_cc = 0 ] && continue
            $T/$w.d/mcc $C -Icuda -Icuda/include -Ivm $o -c -o $T/$w/$b.o $f 2> /dev/null
        done
        [ -f $T/fast/$b.o ] || { bad=$((bad + 1)); echo "FAIL fastrepro: $f at $o does not compile"; continue; }
        cmp -s $T/fast/$b.o $T/strict/$b.o || { bad=$((bad + 1)); echo "FAIL fastrepro: $f at $o: mcc built with -ffast-math writes other code"; }
        [ $have_cc = 0 ] || cmp -s $T/fast/$b.o $T/cc/$b.o || { bad=$((bad + 1)); echo "FAIL fastrepro: $f at $o: mcc built by cc -Ofast writes other code"; }
    done
done
echo "fastrepro: $((n - bad)) of $n objects identical (mcc built with -ffast-math, without$([ $have_cc = 1 ] && echo ', by cc -Ofast'))"
[ $bad = 0 ]
