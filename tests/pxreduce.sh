#!/bin/sh
# pxreduce.sh: sass/pxreduce on a hand-written case (tests/pxreduce/case) whose predicate, fakediff.sh, needs no GPU:
# the "bug" is a mul.lo.s32 with a 16-byte output and 2 CTAs, and a case without ret, with a branch to a missing label,
# a register past its .reg count or a dangling comma is invalid. The reduction must keep the bug and its signature,
# drop the rest, shrink the case (whole warps stay whole), renumber case.txt after the dropped parameters, and leave the original alone.
CC=${CC:-cc}
T=${TMPDIR:-/tmp}/pxreduce.$$
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "FAIL: pxreduce: $1"; }
command -v timeout > /dev/null 2>&1 || { echo "pxreduce: skipped (no timeout)"; exit 0; }
mkdir -p $T
$CC -std=c89 -pedantic -Wall -Wextra -Werror -O2 -o $T/pxreduce sass/pxreduce.c || { bad "build"; rm -rf $T; exit 1; }
cp -r tests/pxreduce/case $T/case
if $T/pxreduce -t 30 $T/case > $T/out 2>&1; then ok; else bad "exit $?: $(head -3 $T/out)"; fi
k=$T/case.min/k.ptx c=$T/case.min/case.txt
n=$(grep -c '^[[:space:]]*[a-z@]' $k)
if [ "$n" -le 3 ] && grep -q '^[[:space:]]*mul.lo.s32' $k && grep -q 'ret;' $k; then ok; else bad "instructions left: $n"; fi
if [ "$(grep -c '\.param' $k)" = 1 ] && ! tr -d ' \t\n' < $k | grep -q ',)'; then ok; else bad "parameters: $(grep '\.param' $k)"; fi
if grep -q '^buf 0 16 ' $c && grep -q '^grid 2 1 1' $c && grep -q '^block 32 1 1' $c && ! grep -q '^scalar' $c; then ok; else bad "case.txt: $(tr '\n' ' ' < $c)"; fi
if [ "$(sh $T/case.min/fakediff.sh $T/case.min)" = "out 0 idx 3 own 0x00000001 ref 0x00000002 ulp" ]; then ok; else bad "the result's signature"; fi
if cmp -s tests/pxreduce/case/k.ptx $T/case/k.ptx && [ ! -d $T/case.min.try ]; then ok; else bad "the original or the candidate directory"; fi
# a case its predicate passes: nothing to reduce (exit 2)
mkdir -p $T/pass
cp tests/pxreduce/case/k.ptx tests/pxreduce/case/fakediff.sh $T/pass/
grep -v '^grid' tests/pxreduce/case/case.txt > $T/pass/case.txt
echo 'grid 1 1 1' >> $T/pass/case.txt
$T/pxreduce -t 30 $T/pass > $T/out2 2>&1
if [ $? = 2 ]; then ok; else bad "a passing case is not refused"; fi
# a fault: the load stays live (a store still uses it), or ptxas's dead-code elimination would hide the fault
mkdir -p $T/fault
cp tests/pxreduce/case/k.ptx tests/pxreduce/fakefault.sh $T/fault/
sed 's/^predicate .*/predicate fakefault.sh/' tests/pxreduce/case/case.txt > $T/fault/case.txt
$T/pxreduce -t 30 $T/fault > $T/out3 2>&1
k=$T/fault.min/k.ptx
if grep -q '^[[:space:]]*ld.global' $k && grep -q '^[[:space:]]*st.global' $k; then ok; else bad "a fault's load lost its users: $(grep -c '^[[:space:]]*[a-z@]' $k) instructions"; fi
# -K keeps the launch and the buffers; a barrier is never deleted
mkdir -p $T/keep
sed 's/^\(\tmov.u32 \t%r6, 0;\)$/\1\n\tbar.sync \t0;/' tests/pxreduce/case/k.ptx > $T/keep/k.ptx
cp tests/pxreduce/case/case.txt tests/pxreduce/case/fakediff.sh $T/keep/
$T/pxreduce -K -t 30 $T/keep > $T/out4 2>&1
g() { grep '^\(grid\|block\|buf 0\) ' $1; }
if [ "$(g tests/pxreduce/case/case.txt)" = "$(g $T/keep.min/case.txt)" ]; then ok; else bad "-K changed the launch: $(tr '\n' ' ' < $T/keep.min/case.txt)"; fi
if grep -q '^[[:space:]]*bar.sync' $T/keep.min/k.ptx; then ok; else bad "the barrier was deleted"; fi
rm -rf $T
echo "pxreduce: $pass passed, $fail failed"
[ $fail = 0 ]
