#!/bin/sh
# selfrepro.sh DIR: mcc's output must not depend on the compiler that built mcc. DIR/mcc (built by cc, as stage 0 is) builds mcc
# against glibc (DIR/mcc.self, beside it so that it finds its headers); both compile every src/*.c at -O3 and at -O0 for x86-64 and
# the objects must be identical. Catches what x64self's "stage1 == stage2" catches (an order C leaves open, read differently by cc
# and by mcc: e.g. two calls that make IR as arguments of one call), in seconds and on one machine.
D=${1:?DIR}; T=build/selfrepro; rm -rf $T; mkdir -p $T/c $T/s
$D/mcc -mglibc -o $D/mcc.self src/*.c -lm || { echo "FAIL selfrepro: building mcc with mcc"; exit 1; }
n=0; bad=0
for o in -O3 -O0; do
    for f in src/*.c; do
        b=$(basename $f .c); n=$((n + 1))
        $D/mcc --target=x86_64-linux-gnu -mno-glibc -c $o -o $T/c/$b.o $f 2> /dev/null
        $D/mcc.self --target=x86_64-linux-gnu -mno-glibc -c $o -o $T/s/$b.o $f 2> /dev/null
        cmp -s $T/c/$b.o $T/s/$b.o || { bad=$((bad + 1)); echo "FAIL selfrepro: $b.c at $o: mcc built by mcc writes other code"; }
    done
done
rm -f $D/mcc.self
echo "selfrepro: $((n - bad)) of $n objects identical"
[ $bad = 0 ]
