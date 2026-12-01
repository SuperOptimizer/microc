#!/bin/sh
# Compare mcc's x86-64 code with gcc's and clang's on bench/x64/kern.c (the kernels found slow in ultra and the usual
# suspects), on this machine, which must be x86-64 Linux with gcc and clang.
#
#   sh bench/x64/cmp.sh [mcc] [core] [march...]     (defaults: build/stage0/mcc, core 2, native and x86-64-v3)
#
# Each compiler builds the file with -O3 -fno-math-errno (the oracles with -ffp-contract=off, which is mcc's default
# and gcc's in ISO mode; clang's default would fuse a * b + c). Every binary runs three times in turn, pinned to the
# core; per kernel the least ns per element is printed with the ratio of mcc to the better oracle (above 1: mcc's code
# is slower). All three must print the same checksums. OLD=path/to/another/mcc adds a column for it (before / after).
# The machine's other work shows in the numbers: pick an idle core, and read a ratio as real when it repeats.
mcc=${1:-build/stage0/mcc}
core=${2:-2}
[ $# -gt 2 ] && shift 2 || set --
[ $# -gt 0 ] || set -- native x86-64-v3
here=$(cd "$(dirname "$0")" && pwd)
dir=build/test/x64cmp
mkdir -p $dir || exit 1
flags="-O3 -fno-math-errno -D_GNU_SOURCE"
for m in "$@"; do
    $mcc -mglibc -std=gnu17 $flags -march=$m $here/kern.c -o $dir/k_mcc -lm || exit 1
    gcc -std=gnu17 $flags -ffp-contract=off -march=$m -w $here/kern.c -o $dir/k_gcc -lm || exit 1
    clang -std=gnu17 $flags -ffp-contract=off -march=$m -w $here/kern.c -o $dir/k_clang -lm || exit 1
    list="mcc gcc clang"
    if [ -n "$OLD" ]; then
        $OLD -mglibc -std=gnu17 $flags -march=$m $here/kern.c -o $dir/k_old -lm || exit 1
        list="old mcc gcc clang"
    fi
    for v in $list; do : > $dir/t_$v; done
    for r in 1 2 3; do
        for v in $list; do taskset -c $core $dir/k_$v >> $dir/t_$v || { echo "cmp: k_$v failed"; exit 1; }; done
    done
    files=""
    for v in $list; do
        awk '{ if (!($1 in m) || $2 < m[$1]) m[$1] = $2; c[$1] = $3; if (!($1 in o)) { o[$1] = n++; k[n - 1] = $1 } }
            END { for (i = 0; i < n; i++) print k[i], m[k[i]], c[k[i]] }' $dir/t_$v > $dir/min_$v
        files="$files $dir/min_$v"
    done
    echo "-march=$m (ns per element, least of 3 runs of 5)"
    paste -d ' ' $files | awk -v labels="$list" '
        BEGIN { nl = split(labels, L, " "); printf "%-10s", "kernel"; for (i = 1; i <= nl; i++) printf " %9s", L[i]; printf "   mcc/best\n" }
        { printf "%-10s", $1; bad = ""
          for (i = 1; i <= nl; i++) { printf " %9.3f", $(3 * i - 1); if ($(3 * i) != $3) bad = "  CHECKSUMS DIFFER" }
          g = $(3 * (nl - 1) - 1); c = $(3 * nl - 1); b = g < c ? g : c; r = b > 0 ? $(3 * (nl - 2) - 1) / b : 0
          printf "   %7.2f%s\n", r, bad; if (r > 0) { lg += log(r); n++ } }
        END { printf "%-10s %*s   %7.2f\n", "geomean", 10 * nl, "", exp(lg / n) }'
done
