#!/bin/sh
# ctaprof.sh DIR: MCUDA_PROF=cta (cuda/hw/mod.c, cta_time) on an NVIDIA GPU with the mcc installed in DIR: the program's
# results unchanged, and the profile's line for the kernel with an achieved occupancy in (0, theoretical + 0.02], under
# our own SASS and the driver's (MCUDA_BACKEND=gpu: the CPU's run time would pass the results and profile nothing). Needs the
# GPU: skipped without one.
D=$1
T=${TMPDIR:-/tmp}/ctaprof.$$
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "FAIL: ctaprof: $1"; }
[ -e /dev/nvidia0 ] || [ -e /dev/nvidiactl ] || { echo "ctaprof: skipped (no GPU)"; exit 0; }
mkdir -p $T
$D/mcc -static -O2 -pthread -isystem $D/cuda/include -o $T/cta cuda/tests/ctaprof/cta.cu -L$D/cuda/lib64 -lcudart -lm -lpthread || { bad "build"; rm -rf $T; exit 1; }
for s in own driver; do
    rm -f $T/prof.tsv
    if MCUDA_BACKEND=gpu MCUDA_SASS=$s MCUDA_PROF=cta MCUDA_PROF_OUT=$T/prof.tsv $T/cta > $T/out 2> $T/err && grep -q '^bad 0$' $T/out; then ok
    else bad "$s: the results: $(cat $T/out) $(head -3 $T/err)"; fi
    l=$(grep '^mcuda-prof	.*work' $T/prof.tsv)
    th=$(echo "$l" | cut -f11) ac=$(echo "$l" | cut -f12)
    if [ -n "$l" ] && [ "$ac" != - ] && awk -v a="$ac" -v t="$th" 'BEGIN { exit !(a > 0 && a <= t + 0.02) }'; then ok
    else bad "$s: achieved occupancy '$ac' (theoretical '$th')"; fi
    echo "ctaprof: $s: launches $(echo "$l" | cut -f3), ms $(echo "$l" | cut -f4), occupancy $th theoretical, $ac achieved"
done
# MCUDA_PROF=1: no blocks timed, the column stays "-"
rm -f $T/prof.tsv
MCUDA_BACKEND=gpu MCUDA_PROF=1 MCUDA_PROF_OUT=$T/prof.tsv $T/cta > /dev/null 2>&1
if [ "$(grep '^mcuda-prof	.*work' $T/prof.tsv | cut -f12)" = - ] && [ ! -f 1 ]; then ok; else bad "MCUDA_PROF=1"; fi
rm -rf $T
echo "ctaprof: $pass passed, $fail failed"
[ $fail = 0 ]
