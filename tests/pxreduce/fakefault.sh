#!/bin/sh
# fakefault.sh CASEDIR: fakediff.sh's stand-in for a fault: "own" faults while the kernel has an ld.global (the
# reference, like ptxas, would have deleted a load nothing uses: pxreduce must keep the load's users). Invalid as
# fakediff.sh.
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
if grep -q '^[[:space:]]*ld.global' $k; then
    echo "out $(grep '^out ' $c | cut -d' ' -f2) idx -1 own err700 ref 0 ulp"
    exit 1
fi
exit 0
