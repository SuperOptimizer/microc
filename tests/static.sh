#!/bin/sh
# static.sh MCC: what a program states at compile time (constexpr; the specification's sections 1 and 2).
#   tests/static/NAME.c      built as C23 and run: NAME.expect
#   cx_obj.c, cx_obj.cu      and the IR of f (and of the kernel k): the numbers, no read of the table; cx_obj.c
#                            with -DSC (static const tables, -O1): the same
#   tests/static/neg/NAME.c  must be refused with the message of its first line (/* error: TEXT */)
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
for src in $D/neg/*.c; do
    n=$(basename $src .c); want=$(sed -n '1s|^/\* \(.*\) \*/$|\1|p' $src)
    "$MCC" -std=c23 -fsyntax-only $src > $T/err 2>&1; rc=$?
    if [ $rc != 0 ] && [ -n "$want" ] && grep -qF "$want" $T/err; then ok; else bad "neg/$n: wanted '$want' (status $rc): $(head -n 1 $T/err)"; fi
done
rm -rf $T
echo "static: $pass passed, $fail failed"
[ $fail = 0 ]
