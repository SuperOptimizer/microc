#!/bin/sh
# attr.sh MCC: an attribute alone has only its own effect (tests/attr/own.c): the IR of the three functions at -O2
# (only the one through the may_alias type reads the int again), and the visibility of the five symbols.
MCC=$1
D=tests/attr
T=${TMPDIR:-/tmp}/mccattr.$$
mkdir -p $T
pass=0; fail=0
is() { if [ "$2" = "$3" ]; then pass=$((pass + 1)); else fail=$((fail + 1)); echo "FAIL: attr: $1: got '$2', want '$3'"; fi; }
fn() { awk -v f="func $1" '$0 == f { p = 1; next } /^func / { p = 0 } p' "$2" | grep -c 'load'; }
"$MCC" -O2 --ir $D/own.c > $T/ir 2>&1
is "use_alias reads again" "$(fn use_alias $T/ir)" 1
is "hid does not" "$(fn hid $T/ir)" 0
is "plain does not" "$(fn plain $T/ir)" 0
if "$MCC" --target=x86_64-linux-gnu -O2 -c -o $T/own.o $D/own.c 2> $T/err && command -v readelf > /dev/null; then
    is "visibility" "$(readelf -sW $T/own.o | awk '$8 ~ /^(g_alias|use_alias|hid|g_hid|plain)$/ { print $8 "=" $6 }' | sort | tr '\n' ' ')" \
        "g_alias=DEFAULT g_hid=HIDDEN hid=HIDDEN plain=DEFAULT use_alias=DEFAULT "
fi
rm -rf $T
echo "attr: $pass passed, $fail failed"
[ $fail = 0 ]
