#!/bin/sh
# fakediff.sh CASEDIR: a stand-in for pxdiff.sh that needs no GPU. The "bug": a mul.lo.s32 in a kernel whose output
# (out's buffer) is at least 16 bytes, run on at least 2 CTAs. Invalid (2): no ret, a branch to a label the kernel lacks,
# or a .reg count below a register it names. Exit 1 prints the signature pxreduce matches on.
k=$1/k.ptx c=$1/case.txt
grep -q 'ret;' $k || exit 2
tr -d ' \t\n' < $k | grep -q ',)' && exit 2
for l in $(grep -o 'bra[^$]*\$L_[a-z]*' $k | grep -o '\$L_[a-z]*'); do grep -q "^$l:" $k || exit 2; done
for p in r f rd p; do
    n=$(grep -o "%$p<[0-9]*>" $k | grep -o '[0-9]*')
    for u in $(grep -v '\.reg' $k | grep -o "%$p[0-9][0-9]*" | grep -o '[0-9]*$'); do
        [ -n "$n" ] && [ "$u" -lt "$n" ] || exit 2
    done
done
o=$(grep '^out ' $c | cut -d' ' -f2)
b=$(grep "^buf $o " $c | cut -d' ' -f3)
g=$(grep '^grid ' $c | cut -d' ' -f2)
if grep -q '^[[:space:]]*mul.lo.s32' $k && [ "${b:-0}" -ge 16 ] && [ "${g:-0}" -ge 2 ]; then
    echo "out $o idx 3 own 0x00000001 ref 0x00000002 $(grep '^model ' $c | cut -d' ' -f2)"
    exit 1
fi
exit 0
