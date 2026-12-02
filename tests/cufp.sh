#!/bin/sh
# cufp.sh DIR: the floating-point liberties of device code by option (mcc is DIR/mcc; MCC_FLAGS as in mangle.sh).
# tests/cufp/minmax.cu's kernel k selects the smaller and the larger of two floats: that is min.f32 / max.f32
# only when the function may take its operands for finite and the two zeros for each other (Func.fp: FP_FINITE
# and FP_NSZ). --cuda-fast-math gives a device function every liberty; -ffinite-math-only alone does not give
# these two. Each line: the options, then the min / max instructions wanted in k's text.
D=${1:?DIR}; T=build/test/cufp; fail=0
mkdir -p $T
while read want opts; do
    $D/mcc ${MCC_FLAGS:--mglibc} -O3 -isystem cuda/devinc -include cuda/devinc/mcuda_device.h --cuda-arch=1200 $opts \
        -c tests/cufp/minmax.cu -o $T/minmax.o --ptx-out=$T/minmax.ptx || { echo "FAIL cufp [$opts]: does not compile"; fail=1; continue; }
    got=$(awk '/^\.visible \.entry _Z1kPfS_i/ { on = 1 } /^\.visible \.entry _Z1gPfS_i/ { on = 0 } on && /\t(min|max)\.f32 / { n++ } END { print n + 0 }' $T/minmax.ptx)
    [ "$got" = "$want" ] || { echo "FAIL cufp [$opts]: $got min / max in k, want $want"; fail=1; }
done <<'LIST'
0
0 -ffinite-math-only
2 -ffinite-math-only -fno-signed-zeros
2 -ffast-math
2 --cuda-fast-math
0 --cuda-fast-math -DKSTRICT
0 -ffast-math -DKSTRICT
LIST
[ $fail = 0 ] && echo "cufp: device min / max by the function's floating-point bits, 7 option sets"
exit $fail
