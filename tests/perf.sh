#!/bin/sh
# perf.sh MCC: the performance remarks (-Rperf, MCC_PERF_REMARKS; sass/remark.h, src/remark_ir.c, opt_vec.c, x64.c,
# ptx.c, sass/px_cc.c). tests/perf/cpu.c and gpu.cu: each "REMARK fn category" line must be said of fn, and nothing of
# the functions marked "-"; the code is the same with remarks as without; the remarks go to a file (an absolute path,
# or @: beside the -o file) one line each, five fields.
MCC=$1
D=tests/perf
T=${TMPDIR:-/tmp}/mccperf.$$
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "FAIL: perf: $1"; }
[ "$(uname -sm)" = "Linux x86_64" ] || { echo "perf: skipped (x86-64 Linux only)"; exit 0; }
mkdir -p $T
check() { # file out
    grep -o 'REMARK [a-z_0-9]* [a-z0-9-]*' $1 | while read -r _ fn cat; do
        if [ "$cat" = - ]; then
            if grep -q "^mcc-perf	$fn	" $2; then echo "FAIL: perf: $1: $fn: a remark where none is wanted: $(grep "	$fn	" $2 | head -1)"; fi
        elif ! grep -q "^mcc-perf	$fn	[13]	$cat	" $2; then
            echo "FAIL: perf: $1: $fn: no $cat remark"
        fi
    done
}
"$MCC" -O2 -Rperf=all -c -o $T/cpu.o $D/cpu.c 2>$T/cpu.r || bad "compile cpu.c"
"$MCC" -O2 -c -o $T/cpu0.o $D/cpu.c 2>$T/cpu0.r
"$MCC" -Rperf=all --cuda-arch=860 -c -o $T/gpu.o $D/gpu.cu 2>$T/gpu.r || bad "compile gpu.cu"
"$MCC" --cuda-arch=860 -c -o $T/gpu0.o $D/gpu.cu 2>/dev/null
check $D/cpu.c $T/cpu.r > $T/log
check $D/gpu.cu $T/gpu.r >> $T/log
n=$(grep -c 'REMARK' $D/cpu.c $D/gpu.cu | awk -F: '{ s += $2 } END { print s }')
nf=$(grep -c '^FAIL' $T/log)
cat $T/log
pass=$((pass + n - nf)); fail=$((fail + nf))
if [ ! -s $T/cpu0.r ]; then ok; else bad "remarks without -Rperf"; fi
if cmp -s $T/cpu.o $T/cpu0.o && cmp -s $T/gpu.o $T/gpu0.o; then ok; else bad "the code differs with -Rperf"; fi
if awk -F'\t' 'NF != 8 || $3 !~ /^[13]$/ || $8 !~ /^(pipeline|standalone)$/ { bad = 1 } END { exit bad }' $T/cpu.r $T/gpu.r; then ok; else bad "a line without its seven fields (tier, confidence)"; fi
# -Rperf alone: the fallback tier only (none in these files: no advisory line)
"$MCC" -O2 -Rperf -c -o $T/t1.o $D/cpu.c 2>$T/t1.r
if [ ! -s $T/t1.r ]; then ok; else bad "-Rperf made advisory remarks: $(head -1 $T/t1.r)"; fi
# to a file: the environment's absolute path, and @ beside -o
MCC_PERF_TIER=all MCC_PERF_REMARKS=$T/all.r "$MCC" -O2 -c -o $T/x.o $D/cpu.c 2>$T/err
if [ "$(wc -l < $T/all.r)" = "$(wc -l < $T/cpu.r)" ] && [ ! -s $T/err ] && ! grep -q '^mcc-perf' $T/all.r; then ok; else bad "MCC_PERF_REMARKS=PATH"; fi
"$MCC" -O2 -fperf-remarks=@ -fperf-remarks-all -c -o $T/y.o $D/cpu.c 2>$T/err
if [ -s $T/y.o.remarks ] && [ ! -s $T/err ]; then ok; else bad "-fperf-remarks=@"; fi
# own SASS at compile time (no GPU needed): the code made for each kernel is looked at too
if "$MCC" -Rperf=all --cuda-sass=own -c -o $T/own.o $D/gpu.cu 2>$T/own.r; then ok; else bad "--cuda-sass=own -Rperf: $(head -2 $T/own.r)"; fi
rm -rf $T
echo "perf: $pass passed, $fail failed"
[ $fail = 0 ]
