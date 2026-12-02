#!/bin/sh
# static.sh MCC: what a program states at compile time (constexpr; the specification's sections 1 and 2).
#   tests/static/NAME.c      built as C23 and run: NAME.expect
#   cx_obj.c, cx_obj.cu      and the IR of f (and of the kernel k): the numbers, no read of the table; cx_obj.c
#                            with -DSC (static const tables, -O1): the same
#   cx_fn.c, cx_fn.cu        and the IR of g / f and of the kernel: the number wpack_woff(3) is; a kernel that calls a
#                            constexpr function with a value of the run compiles
#   cx_choice.c, cx_choice.cu  "c ? x : y" among a call's arguments with c a call: one arm is worked out; an operand
#                            never evaluated may hold a call that is no constant
#   ms_launch.cu             launch parameters that name the row as the argument does are constants of each instance
#   cx_fn_split.c            compiles in under a second (a search of 512 x 512 box shapes, nine times over)
#   tests/static/neg/NAME.cu the same for device code (first line only)
#   tests/static/neg/NAME.c  must be refused with the message of its first line (/* error: TEXT */), and with the
#                            note of its second line if that is one (/* note: TEXT */)
MCC=$1
D=tests/static
T=${TMPDIR:-/tmp}/mccstatic.$$
mkdir -p $T
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "FAIL: static: $1"; }
is() { if [ "$2" = "$3" ]; then ok; else bad "$1: got '$2', want '$3'"; fi; }
fn() { awk -v f="func $1" '$0 == f { p = 1; next } /^func / { p = 0 } p' "$2" | tr -s ' \n' ' '; } # the IR of one function, on a line

for src in $D/*.c; do
    n=$(basename $src .c)
    for o in -O0 -O2; do
        if "$MCC" -std=c23 $o -o $T/$n $src 2> $T/err && $T/$n > $T/out 2>&1 && cmp -s $T/out $D/$n.expect; then ok; else bad "$n $o: $(head -n 1 $T/err)"; fi
    done
done
"$MCC" -std=c23 -O2 --ir $D/cx_obj.c > $T/ir 2>&1
is "cx_obj.c: f is a number" "$(fn f $T/ir)" "b1: ret 264 "
"$MCC" -std=c23 -DSC -O1 --ir $D/cx_obj.c > $T/ir 2>&1
is "cx_obj.c with static const tables at -O1: f is a number" "$(fn f $T/ir)" "b1: ret 264 "
"$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -O2 --ir $D/cx_obj.cu > $T/ir 2>&1
is "cx_obj.cu: the host function" "$(fn f $T/ir)" "b1: ret 264 "
is "cx_obj.cu: the kernel" "$(fn k $T/ir | sed 's/v[0-9]*/v/g')" "b1: v = param i64 0 store m32 v, 264 v = add i64 v, 4 store m32 v, 8 ret "
"$MCC" -std=c23 -O0 --ir $D/cx_fn.c > $T/ir 2>&1
is "cx_fn.c: g is a number at -O0" "$(fn g $T/ir)" "b1: ret 639744 "
"$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -O2 --ir $D/cx_choice.cu > $T/ir 2>&1
is "cx_choice.cu: the kernel stores the number of the arm taken" "$(fn k $T/ir | sed 's/v[0-9]*/v/g')" "b1: v = param i64 0 store m32 v, 12 ret "
"$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -O2 --ir $D/cx_fn.cu > $T/ir 2>&1
is "cx_fn.cu: the host function" "$(fn f $T/ir)" "b1: ret 639744 "
is "cx_fn.cu: the kernel" "$(fn k $T/ir | sed 's/v[0-9]*/v/g')" "b1: v = param i64 0 store m32 v, 152320 v = add i64 v, 4 store m32 v, 80 ret "
if "$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -O2 --ptx-out=$T/k.ptx -c -o $T/k.o $D/cx_fn.cu 2> $T/err && grep -q 'entry _Z2kvPi' $T/k.ptx; then ok; else bad "cx_fn.cu: a constexpr function called with a value of the run in a kernel: $(head -n 1 $T/err)"; fi
# [[mcc::static]]: ms.c above; its instances by name and value; ms.cu: three kernels for four rows, the launches
is "ms.c: --static-map" "$("$MCC" --static-map -c -o $T/ms.o $D/ms.c 2>&1 | grep '^conv' | sort | tr '\t\n' '| ')" \
   "conv\$S22fbdc191824dc5c|{.ci = 8, .co = 8, .relu = false, .k = {1, 2}}| OLD[0] conv\$S2845193a13470f1f|{.ci = 64, .co = 64, .relu = false, .k = {1, 1}}| TAB[1] conv\$S300549fc26f7c12f|{.ci = 16, .co = 32, .relu = true, .k = {1, 2}}| conv\$S3594ecdb7f7e31a5|{.ci = 8, .co = 16, .relu = false, .k = {5, 7}}| TAB[3] conv\$S39a845f2149180ac|{.ci = 32, .co = 64, .relu = true, .k = {3, 3}}| TAB[0] TAB[2] conv\$S60769026f5064a14|{.ci = 16, .co = 8, .relu = true, .k = {2, 2}}| OLD[1] "
is "ms.cu: what the launches of each instance have in common" "$("$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -O2 --static-map -c -o $T/msm.o $D/ms.cu 2>&1 | grep conv_s | cut -f2,4 | sort | tr '\t\n' '| ')" \
   "{.ci = 32, .co = 64, .relu = true, .k = {3, 3}}|grid ?,1,1 block 256,1,1 shared 0 {.ci = 64, .co = 64, .relu = false, .k = {1, 1}}|grid ?,1,1 block 256,1,1 shared 0 {.ci = 8, .co = 16, .relu = false, .k = {5, 7}}|grid ?,1,1 block 256,1,1 shared ? "
is "ms_launch.cu: launch parameters read with each row's value" "$("$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -O2 --static-map -c -o $T/msl.o $D/ms_launch.cu 2>&1 | cut -f1,2,4 | sed 's/^_Z6\(conv_.\)[^$]*\$S[0-9a-f]*/\1/; s/{.nch = \([0-9]\)[^}]*}/\1/' | sort | tr '\t\n' ' |')" \
   "conv_s 1 grid ?,4,1 block 256,1,1 shared 640|conv_s 2 grid ?,8,1 block 256,1,1 shared 1152|conv_s 3 grid ?,2,1 block 256,1,1 shared 2176|conv_t 1 grid ?,1,1 block 128,1,1 shared 640|conv_t 2 grid ?,1,1 block 256,1,1 shared 1152|conv_t 3 grid ?,1,1 block 64,1,1 shared ?|"
if "$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -O2 --ptx-out=$T/ms.ptx -c -o $T/msc.o $D/ms.cu 2> $T/err; then
    is "ms.cu: the kernels" "$(grep -c '^\.visible \.entry _Z6conv_s3rowPfPKfi\$S[0-9a-f]*(.*)$' $T/ms.ptx)" 3
    is "ms.cu: a device function's instance is its number" "$(grep -c 'mov.b32 %r[0-9]*, 35;' $T/ms.ptx)" 1
else bad "ms.cu: $(head -n 1 $T/err)"; fi
t0=$(date +%s%N); "$MCC" -std=c23 -O2 -c -o $T/split.o $D/cx_fn_split.c 2> $T/err; t1=$(date +%s%N)
if [ $(( (t1 - t0) / 1000000 )) -lt 1000 ]; then ok; else bad "cx_fn_split.c took $(( (t1 - t0) / 1000000 )) ms to compile"; fi
for src in $D/neg/*.c; do
    n=$(basename $src .c); want=$(sed -n '1s|^/\* \(.*\) \*/$|\1|p' $src)
    "$MCC" -std=c23 -fsyntax-only $src > $T/err 2>&1; rc=$?
    note=$(sed -n '2s|^/\* \(note: .*\) \*/$|\1|p' $src)
    if [ $rc != 0 ] && [ -n "$want" ] && grep -qF "$want" $T/err && { [ -z "$note" ] || grep -qF "$note" $T/err; }; then ok; else bad "neg/$n: wanted '$want' (status $rc): $(head -n 1 $T/err)"; fi
done
for src in $D/neg/*.cu; do
    n=$(basename $src .cu); want=$(sed -n '1s|^/\* \(.*\) \*/$|\1|p' $src)
    "$MCC" -isystem cuda/devinc -include cuda/devinc/mcuda_device.h -c -o $T/neg.o $src > $T/err 2>&1; rc=$?
    if [ $rc != 0 ] && [ -n "$want" ] && grep -qF "$want" $T/err; then ok; else bad "neg/$n.cu: wanted '$want' (status $rc): $(head -n 1 $T/err)"; fi
done
rm -rf $T
echo "static: $pass passed, $fail failed"
[ $fail = 0 ]
