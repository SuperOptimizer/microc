#!/bin/sh
# ubsan.sh MCC: -fsanitize=undefined (parse.c ub_*, libc/src/ubsan.c). tests/ubsan/checks.c N does fault N three times:
# the report must be the one its EXPECT line gives, once, and the program goes on (recover); with
# -fno-sanitize-recover it ends with status 1 after the report; with -fsanitize-trap it dies of SIGILL (ud2) with
# nothing said and no run time linked; "checks 0" does what is allowed near the edges and must say nothing; the named
# checks and -fno-sanitize= turn single ones on and off. x86-64 Linux only (the run time is in its C library).
MCC=$1
D=tests/ubsan
T=${TMPDIR:-/tmp}/mccubsan.$$
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "FAIL: ubsan: $1"; }
L=$(dirname "$MCC")
if [ ! -f $L/linux-x64/lib/libc.a ] && [ ! -f $L/glibc/lib/libmcc.a ]; then echo "ubsan: skipped (no C library for x86-64 Linux: make x64)"; exit 0; fi
case "$("$MCC" -dumpmachine 2>/dev/null)" in x86_64*linux*) ;; *) [ "$(uname -sm)" = "Linux x86_64" ] || { echo "ubsan: skipped (x86-64 Linux only)"; exit 0; } ;; esac
mkdir -p $T
ulimit -c 0 2>/dev/null
F="-fsanitize=undefined,float-divide-by-zero"
"$MCC" $F -O2 -o $T/rec $D/checks.c 2>$T/err || bad "compile: $(head -3 $T/err)"
"$MCC" $F -fno-sanitize-recover=all -O2 -o $T/abort $D/checks.c 2>$T/err || bad "compile -fno-sanitize-recover: $(head -3 $T/err)"
"$MCC" $F -fsanitize-trap=all -O2 -o $T/trap $D/checks.c 2>$T/err || bad "compile -fsanitize-trap: $(head -3 $T/err)"
"$MCC" $F -O0 -o $T/o0 $D/checks.c 2>$T/err || bad "compile -O0: $(head -3 $T/err)"
# the clean run, in each build
for b in rec abort trap o0; do
    out=$($T/$b 0 2>$T/e0); st=$?
    if [ $st = 0 ] && [ "$out" = 1 ] && [ ! -s $T/e0 ]; then ok; else bad "$b: clean run: status $st, '$out', $(head -2 $T/e0)"; fi
done
# each fault
grep -o 'EXPECT [0-9]*: .*\*/' $D/checks.c | sed 's/ \*\/$//' | while IFS= read -r line; do
    n=${line#EXPECT }; n=${n%%:*}; want=${line#*: }
    for b in rec o0; do
        out=$($T/$b $n 2>$T/e); st=$?
        nl=$(wc -l < $T/e | tr -d ' ')
        case $n in 24) wst=1; wout= ;; 14|15) wst=139; wout= ;; *) wst=0; wout="after 1" ;; esac # (null: then the access)
        if grep -q "checks.c:[0-9]*:[0-9]*: runtime error: " $T/e && grep -qF "runtime error: $want" $T/e && [ "$nl" = 1 ] && [ $st = $wst ] && [ "$out" = "$wout" ]; then ok
        else bad "$b $n: status $st, '$out', $nl lines: $(head -2 $T/e) (want: $want)"; fi
    done
    out=$($T/abort $n 2>$T/e); st=$?
    if grep -qF "runtime error: $want" $T/e && [ $st = 1 ] && [ -z "$out" ]; then ok; else bad "abort $n: status $st, $(head -1 $T/e)"; fi
    (exec $T/trap $n >/dev/null 2>$T/e) 2>/dev/null; st=$?
    if [ $st = 132 ] && [ ! -s $T/e ]; then ok; else bad "trap $n: status $st (want 132, SIGILL), $(head -1 $T/e)"; fi
done > $T/log 2>/dev/null # (the shell says "Illegal instruction" of each trap)
cat $T/log
nf=$(grep -c '^FAIL' $T/log); nall=$(grep -o 'EXPECT [0-9]*:' $D/checks.c | wc -l | tr -d ' ')
fail=$((fail + nf)); pass=$((pass + nall * 4 - nf))
# the trap build has no run time in it
if nm $T/trap 2>/dev/null | grep -q '__mcc_ubsan\b\|__mcc_ubsan_abort'; then bad "trap build links the run time"; else ok; fi
# single checks, and -fno-sanitize=
"$MCC" -fsanitize=shift -O2 -o $T/shift $D/checks.c 2>/dev/null
if [ -z "$($T/shift 1 2>&1 >/dev/null)" ] && [ -n "$($T/shift 8 2>&1 >/dev/null)" ]; then ok; else bad "-fsanitize=shift alone"; fi
"$MCC" -fsanitize=undefined -fno-sanitize=signed-integer-overflow -O2 -o $T/nos $D/checks.c 2>/dev/null
if [ -z "$($T/nos 1 2>&1 >/dev/null)" ] && [ -n "$($T/nos 12 2>&1 >/dev/null)" ]; then ok; else bad "-fno-sanitize=signed-integer-overflow"; fi
# UBSAN_OPTIONS=halt_on_error=1, MCC_UBSAN_LOG
UBSAN_OPTIONS=halt_on_error=1 $T/rec 1 >/dev/null 2>&1; st=$?
if [ $st = 1 ]; then ok; else bad "halt_on_error=1: status $st"; fi
MCC_UBSAN_LOG=$T/log2 $T/rec 3 >/dev/null 2>$T/e
if grep -q 'runtime error: signed integer overflow' $T/log2 && [ ! -s $T/e ]; then ok; else bad "MCC_UBSAN_LOG"; fi
# an unknown name is refused
if "$MCC" -fsanitize=undefined,nonsense -c -o $T/x.o $D/checks.c 2>/dev/null; then bad "-fsanitize=nonsense taken"; else ok; fi
# the GNU C library: the run time comes from glibc/lib/libmcc.a
if command -v cc >/dev/null && "$MCC" -mglibc $F -O2 -o $T/glibc $D/checks.c 2>$T/err; then
    if [ "$($T/glibc 1 2>&1 >/dev/null | grep -c 'runtime error: signed integer overflow')" = 1 ] && [ -z "$($T/glibc 0 2>&1 >/dev/null)" ]; then ok
    else bad "-mglibc"; fi
fi
rm -rf $T
echo "ubsan: $pass passed, $fail failed"
[ $fail = 0 ]
