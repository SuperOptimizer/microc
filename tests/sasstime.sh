#!/bin/sh
# sasstime.sh: the time own SASS takes to make kernels must stay within its budget. tests/sasstime/*.ptx are modules
# of nwc's (convs with mma, a module of 12 kernels, a small one); each is made by `pxtool elf` twice, once as it is
# (every try for faster code) and once with PX_FAST=1 (each kernel made once: what nwc's tests and first steps use),
# and each time must be within SASSTIME_SLACK (default 1.2: a fifth more) of the line in tests/sasstime/budget
# ("NAME full|fast SECONDS", measured on the machine the budget was written on: the laptop of 2026-12-09, 24 cores,
# idle). A pass that makes code faster must keep the time so, or say in the budget what it costs.
#   SASSTIME_WRITE=1   write the budget from this machine's times (best of SASSTIME_RUNS, default 3)
#   SASSTIME_SCALE=x   this machine is x times slower than the budget's (default 1)
# Run by hand or from a gate: sh tests/sasstime.sh
D=build/test/sasstime; B=tests/sasstime/budget; mkdir -p $D
SRC=$(ls sass/*.c | grep -v -e sasstool.c -e pxtool.c)
${CC:-cc} -O2 -o $D/pxtool sass/pxtool.c $SRC -lm || { echo "FAIL sasstime: pxtool does not build"; exit 1; }
runs=${SASSTIME_RUNS:-3}; slack=${SASSTIME_SLACK:-1.2}; scale=${SASSTIME_SCALE:-1}; fail=0; out=
for f in tests/sasstime/*.ptx; do
    n=$(basename $f .ptx)
    for mode in full fast; do
        ts=
        for r in $(seq 1 $runs); do
            s=$(date +%s.%N)
            if [ $mode = fast ]; then PX_FAST=1 PX_QUIET=1 $D/pxtool elf $D/$n.cubin $f > /dev/null 2>&1; else PX_QUIET=1 $D/pxtool elf $D/$n.cubin $f > /dev/null 2>&1; fi || { echo "FAIL sasstime: $n ($mode) is not made"; fail=1; }
            ts="$ts $(echo "$(date +%s.%N) - $s" | bc)"
        done
        best=$(for t in $ts; do echo $t; done | sort -n | head -1)
        best=$(printf '%.3f' $best)
        out="$out$n $mode $best
"
        if [ -z "$SASSTIME_WRITE" ]; then
            lim=$(awk -v n=$n -v m=$mode '$1 == n && $2 == m { print $3 }' $B)
            if [ -z "$lim" ]; then echo "FAIL sasstime: no budget for $n $mode"; fail=1; continue; fi
            ok=$(echo "$best <= $lim * $slack * $scale" | bc)
            [ "$ok" = 1 ] || { echo "FAIL sasstime: $n $mode took $best s, budget $lim s (x $slack x $scale)"; fail=1; }
            echo "sasstime: $n $mode $best s (budget $lim)"
        fi
    done
done
if [ -n "$SASSTIME_WRITE" ]; then printf '%s' "$out" > $B; cat $B; fi
[ $fail = 0 ] && echo "sasstime: pass"
exit $fail
