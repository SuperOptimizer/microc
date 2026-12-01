#!/bin/sh
# fpcmp.sh EXPECTED GOT: equal, or equal up to a relative difference of 1e-5 (absolute 1e-9) in each number
# (what llvm-test-suite's fpcmp does for the programs that print floating point results)
cmp -s "$1" "$2" && exit 0
exec awk -v F2="$2" '
function isnum(s) { return s ~ /^[-+]?([0-9]+\.?[0-9]*|\.[0-9]+)([eE][-+]?[0-9]+)?[,;:)]?$/ }
BEGIN { bad = 0 }
{
    if ((getline l2 < F2) <= 0) { bad = 1; exit }
    if ($0 == l2) next
    n = split($0, a, /[ \t]+/); m = split(l2, b, /[ \t]+/)
    if (n != m) { bad = 1; exit }
    for (i = 1; i <= n; i++) {
        if (a[i] == b[i]) continue
        if (!isnum(a[i]) || !isnum(b[i])) { bad = 1; exit }
        x = a[i] + 0; y = b[i] + 0; d = x - y; if (d < 0) d = -d
        s = x < 0 ? -x : x; t = y < 0 ? -y : y; if (t > s) s = t
        if (d > 1e-9 && d > 1e-5 * s) { bad = 1; exit }
    }
}
END { if (!bad && (getline l2 < F2) > 0) bad = 1; exit bad }' "$1"
