#!/bin/sh
# asanrt.sh DIR [test...]: mcuda, the CUDA run time that runs PTX on the CPU (cuda/), built by the system's compiler
# with the address and undefined-behaviour sanitizers, against cuda/tests/cuda as cuda/tests/cuda.sh runs it on this machine:
# every NAME.ptx by ptxt, rt_test, and every NAME.cu compiled by DIR/mcc (-mglibc) and linked with that run time;
# each must print NAME.exp and no sanitizer may complain. x86-64 Linux with the GNU C library (the run time's three
# names from mcc's own library are in cuda/tests/cuda/asanshim.c). What the kernels do is run by the engine, so a kernel
# that reads outside its memory is seen only if the result changes (a neighbour here is not what it is elsewhere).
#   CC=cc   the system's compiler
D=${1:?DIR}; shift
S=cuda/tests/cuda; T=build/test/asanrt
mkdir -p $T/obj
C="${CC:-cc} -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g -O1 -w"
ASAN_OPTIONS=detect_leaks=0:${ASAN_OPTIONS:-}; UBSAN_OPTIONS=print_stacktrace=1:${UBSAN_OPTIONS:-}
export ASAN_OPTIONS UBSAN_OPTIONS
objs=
for f in cuda/*.c libc/src/f16.c $S/asanshim.c; do
    o=$T/obj/$(basename $f .c).o
    $C -fno-strict-aliasing -Icuda -Icuda/include -c $f -o $o || { echo "asanrt: cannot build $f"; exit 1; }
    objs="$objs $o"
done
$C -Icuda -Icuda/include -o $T/ptxt $S/ptxt.c $objs -lm -lpthread &&
$C -DRT_TEST_ENGINE -Icuda -Icuda/include -o $T/rt_test $S/rt_test.c $objs -lm -lpthread || { echo "asanrt: cannot build the tests"; exit 1; }
if [ $# -gt 0 ]; then tests="$*"; else
    tests="rt_test $(for f in $S/*.exp; do n=$(basename $f .exp); [ -f $S/$n.ptx ] || [ -f $S/$n.cu ] && echo $n; done)"
fi
pass=0; fail=0
for t in $tests; do
    if [ $t = rt_test ]; then $T/rt_test > $T/$t.out 2> $T/$t.err
    elif [ -f $S/$t.cu ]; then
        $D/mcc -mglibc -isystem cuda/devinc -isystem cuda/include -include cuda/devinc/mcuda_device.h -c $S/$t.cu -o $T/$t.o 2> $T/$t.err &&
        $C -no-pie -o $T/$t $T/$t.o $objs -lm -lpthread 2>> $T/$t.err && $T/$t > $T/$t.out 2> $T/$t.err
    else $T/ptxt $S/$t.ptx > $T/$t.out 2> $T/$t.err; fi
    if cmp -s $T/$t.out $S/$t.exp && ! grep -q 'runtime error\|ERROR: AddressSanitizer' $T/$t.err; then pass=$((pass + 1)); else
        echo "FAIL $t (sanitizer run time): $(grep -m 1 'runtime error\|ERROR: AddressSanitizer' $T/$t.err || echo "diff $T/$t.out $S/$t.exp")"; fail=$((fail + 1))
    fi
done
echo "asanrt: $pass passed, $fail failed"
[ $fail = 0 ]
