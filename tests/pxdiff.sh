#!/bin/sh
# pxdiff.sh: own SASS against ptxas on the cases in tests/pxdiff/ (sass/pxdiff.sh: a GPU and ptxas). Each case is a
# miscompile once found and fixed; a case that differs fails, and the whole is skipped where there is no GPU or ptxas
# (pxdiff.sh exits 2: no case). The Makefile runs it with TEST_GPU=1 only (no GPU jobs on the laptop).
pass=0; fail=0; skip=0
for c in tests/pxdiff/*/; do
    c=${c%/}
    out=$(sh sass/pxdiff.sh $c 2>&1)
    case $? in
    0) pass=$((pass + 1)) ;;
    1) fail=$((fail + 1)); echo "FAIL: pxdiff: $c: $out" ;;
    *) skip=$((skip + 1)) ;;
    esac
done
echo "pxdiff: $pass passed, $fail failed, $skip skipped (no GPU or ptxas)"
[ $fail = 0 ]
