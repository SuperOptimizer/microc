#!/bin/sh
# cufp.sh DIR: the floating-point liberties of device code by option (mcc is DIR/mcc; MCC_FLAGS as in mangle.sh).
# cuda/tests/cufp/minmax.cu's kernel k selects the smaller and the larger of two floats: that is min.f32 / max.f32
# only when the function may take its operands for finite and the two zeros for each other (Func.fp: FP_FINITE
# and FP_NSZ). --cuda-fast-math gives a device function every liberty; -ffinite-math-only alone does not give
# these two. Each line: the options, then the min / max instructions wanted in k's text.
D=${1:?DIR}; T=build/test/cufp; fail=0
mkdir -p $T
while read want opts; do
    $D/mcc ${MCC_FLAGS:--mglibc} -O3 -isystem cuda/devinc -include cuda/devinc/mcuda_device.h --cuda-arch=1200 $opts \
        -c cuda/tests/cufp/minmax.cu -o $T/minmax.o --ptx-out=$T/minmax.ptx || { echo "FAIL cufp [$opts]: does not compile"; fail=1; continue; }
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
# cuda/tests/cufp/strictcall.cu: under --cuda-fast-math the kernel qf takes its helper's select as min.f32 (the helper
# goes into it), and nowhere does the select of sm, which asked for IEEE arithmetic, become one
$D/mcc ${MCC_FLAGS:--mglibc} -O3 -isystem cuda/devinc -include cuda/devinc/mcuda_device.h --cuda-arch=1200 --cuda-fast-math \
    -c cuda/tests/cufp/strictcall.cu -o $T/strictcall.o --ptx-out=$T/strictcall.ptx || { echo "FAIL cufp strictcall: does not compile"; fail=1; }
got=$(awk '/^\.visible \.entry/ { on = /_Z2qfPfS_i/ } /\tmin\.f32 / { if (on) f++; else s++ } END { print f + 0, s + 0 }' $T/strictcall.ptx)
[ "$got" = "1 0" ] || { echo "FAIL cufp strictcall: min.f32 in qf and elsewhere: $got, want 1 0"; fail=1; }
[ $fail = 0 ] && echo "cufp: device min / max by the function's floating-point bits, 7 option sets; a strict callee stays strict"
exit $fail
