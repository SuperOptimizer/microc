#!/bin/sh
# build.sh [MCC]: the library built by MCC (default: mcc on PATH) in each flavour, into a scratch directory beside a
# copy of MCC (mcc finds its C library next to itself):
#   mklibc.sh       arm64 macOS (cross-built on any machine)
#   mklxlibc.sh     aarch64 Linux, and x86-64 Linux (libc.a, libc.so and the loader)
# then, on an x86-64 Linux, tests/hello.c linked against it (static, and dynamic with the library's own loader) and
# run: it must print tests/hello.expect; and tests/envthreads.c (getenv in threads while one changes the environment).
MCC=${1:-$(command -v mcc)}
[ -x "$MCC" ] || { echo "tests/build.sh: no mcc (give its path, or put mcc on PATH)"; exit 1; }
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d "${TMPDIR:-/tmp}/microlibc.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
cp "$MCC" $T/mcc
fail=0
for b in "mklibc.sh $T/mcc $T" "mklxlibc.sh $T/mcc $T" "mklxlibc.sh $T/mcc $T x86_64"; do
    if sh $b > $T/log 2>&1; then echo "ok: $b" | sed "s|$T|DIR|g"; else echo "FAIL: $b" | sed "s|$T|DIR|g"; tail -5 $T/log; fail=1; fi
done
for a in $T/lib/libc.a $T/linux/lib/libc.a $T/linux-x64/lib/libc.a $T/linux-x64/lib/libc.so; do
    [ -s $a ] || { echo "FAIL: no ${a#$T/}"; fail=1; }
done
if [ $fail = 0 ] && [ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ]; then
    for how in -static ""; do
        if $T/mcc --target=x86_64-linux-gnu -mno-glibc $how -o $T/hello tests/hello.c > $T/log 2>&1 && $T/hello > $T/out 2>&1 &&
           cmp -s $T/out tests/hello.expect; then echo "ok: hello ${how:-dynamic}"
        else echo "FAIL: hello ${how:-dynamic}"; cat $T/log $T/out | head -5; fail=1; fi
        if $T/mcc --target=x86_64-linux-gnu -mno-glibc $how -o $T/envt tests/envthreads.c -lpthread > $T/log 2>&1 && $T/envt > $T/out 2>&1 &&
           grep -q '^envthreads: ok$' $T/out; then echo "ok: envthreads ${how:-dynamic}"
        else echo "FAIL: envthreads ${how:-dynamic}"; cat $T/log $T/out | head -5; fail=1; fi
    done
fi
[ $fail = 0 ] && echo "build: ok"
exit $fail
