#!/bin/sh
# asanmcc.sh MCC: mcc's own -fsanitize=address (src/asan.c, libc/src/asan.c) on x86-64 Linux, static, and on Windows (Git Bash). Each case of
# tests/asanmcc/cases.c must end with exit 1 and the right report; the clean run with none.
# (tests/asan.sh is something else: mcc itself built with the system compiler's sanitizer.)
MCC=$1
T=${TMPDIR:-/tmp}/mccasan.$$
pass=0; fail=0
L=$(dirname "$MCC"); X=
case $(uname -sm) in
"Linux x86_64") [ -f $L/linux-x64/lib/libc.a ] || { echo "asanmcc: skipped (no C library for x86-64 Linux: make x64)"; exit 0; };;
MINGW*|MSYS*) [ -f $L/windows-x64/lib/libc.a ] || { echo "asanmcc: skipped (no C library for Windows)"; exit 0; }; X=.exe;;
*) echo "asanmcc: skipped (x86-64 Linux and Windows only)"; exit 0;;
esac
mkdir -p $T
for O in -O0 -O2 "-O2 -static"; do
    if ! "$MCC" $O -g -fsanitize=address -o $T/c$X tests/asanmcc/cases.c 2>$T/err; then
        echo "FAIL: asanmcc $O: compile: $(head -3 $T/err)"; fail=$((fail + 1)); continue
    fi
    if [ "$($T/c 2>&1)" = clean ]; then pass=$((pass + 1)); else echo "FAIL: asanmcc $O: the clean run: $($T/c 2>&1 | head -5)"; fail=$((fail + 1)); fi
    for e in "1 heap-buffer-overflow READ.of.size.4 to.the.right" "2 heap-buffer-overflow READ to.the.left" \
             "3 heap-use-after-free READ freed.by" "4 double-free -" "5 stack-buffer-overflow WRITE.of.size.1 -" \
             "6 heap-buffer-overflow WRITE.of.size.5 to.the.right" "7 heap-buffer-overflow WRITE.of.size.5 -" \
             "8 heap-buffer-overflow READ -" "9 heap-buffer-overflow WRITE -"; do
        set -- $e
        $T/c $1 > $T/out 2>&1; st=$?
        ok=1
        [ $st = 1 ] || ok=0
        grep -q "AddressSanitizer: .*$2" $T/out || ok=0
        [ "$3" = - ] || grep -q "$3" $T/out || ok=0
        [ "$4" = - ] || grep -q "$4" $T/out || ok=0
        if [ $ok = 1 ]; then pass=$((pass + 1)); else echo "FAIL: asanmcc $O case $1 (status $st): $(head -6 $T/out)"; fail=$((fail + 1)); fi
    done
done
# off by default: no checks, the same program as without
"$MCC" -O2 -c -o $T/a.o tests/asanmcc/cases.c && "$MCC" -O2 -fno-sanitize=address -fsanitize=address -fno-sanitize=address -c -o $T/b.o tests/asanmcc/cases.c
if cmp -s $T/a.o $T/b.o; then pass=$((pass + 1)); else echo "FAIL: asanmcc: -fno-sanitize=address changes the code"; fail=$((fail + 1)); fi
rm -rf $T
echo "asanmcc: $pass passed, $fail failed"
[ $fail = 0 ]
