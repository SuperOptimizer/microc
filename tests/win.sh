#!/bin/sh
# win.sh DIR [test...]: the C execute tests as x86-64 Windows programs, compiled in Linux (WSL) by DIR/mcc
# --target=x86_64-windows and run on the Windows around it: tests/c, tests/c99, tests/c89, tests/x64c and tests/thr
# (as tests/x64.sh has them, five sets of flags for each) and tests/win, what the Windows layer of the library
# does (libc/linux/windows). J at a time (default: all but four of the CPUs).
# The programs find the shell and the tools (mbox) built the same way.
#   WIN_DIR=/mnt/c/...   a directory on a Windows drive this may use (default: win/t in the user's own directory)
#   SUITES="c thr"       only these       RUNS=n   each program n times
D=$1; shift
D=$(cd "$D" && pwd)
W=${WIN_DIR:-/mnt/c/Users/$(basename "$(wslpath "$(cmd.exe /c 'echo %USERPROFILE%' 2>/dev/null | tr -d '\r')")")/win/t}
case $(uname -r) in *icrosoft*) ;; *) echo "tests/win.sh: not in WSL"; exit 1;; esac
J=${J:-$(($(nproc) > 6 ? $(nproc) - 4 : 2))}
S=${SUITES:-c c99 c89 x64c thr win}
if [ "$1" = --unit ]; then
    s=$2; t=$3; n=$4
    t0=$(($(date +%s%N) / 1000000))
    std=; [ $s = c99 ] && std=-std=iso9899:1999; [ $s = c89 ] && std="-std=gnu89 -w"
    case $n in 1) flags=;; 2) flags=-O0;; 3) flags=-Os;; 4) flags=-O3;; 5) flags="-O3 -ffast-math";; esac
    b=$s-$t.$n
    src=tests/$s/$t.c; [ -f tests/$s/${t}_2.c ] && src="$src tests/$s/${t}_2.c"
    rm -rf $W/$b; mkdir $W/$b # (it runs in a directory of its own, which is its /tmp too)
    if ! "$D/mcc" --target=x86_64-windows $std $flags -o $W/$b/$b.exe $src 2> $W/$b/err; then
        echo "FAIL $s/$t ($flags compile): $(head -n 1 $W/$b/err)"; exit 0
    fi
    if [ -f tests/$s/${t}_so.c ] && ! "$D/mcc" --target=x86_64-windows $flags -fPIC -shared -o $W/$b/$t.so tests/$s/${t}_so.c 2> $W/$b/err; then
        echo "FAIL $s/$t ($flags shared object): $(head -n 1 $W/$b/err)"; exit 0
    fi
    cp tests/$s/$t.expect $W/$b/want
    case $s in c|c99|c89) ;; *) echo "exit 0" >> $W/$b/want;; esac
    k=0; good=1
    while [ $k -lt ${RUNS:-1} ]; do
        k=$((k + 1))
        { (cd $W/$b && PATH=$W/bin:/mnt/c/Windows/System32:/usr/bin:/bin TMP=$W/$b WSLENV=PATH/l:TMP/p timeout 300 ./$b.exe < /dev/null 2> stderr); echo "exit $?"; } > $W/$b/out
        cmp -s $W/$b/out $W/$b/want || { good=0; break; }
    done
    # what cannot be here is told apart, and counted apart: neither passed nor failed
    if [ $good = 0 ] && [ "$(tail -n 1 $W/$b/out)" = "exit 0" ] && head -n 1 $W/$b/out | grep -q -e 'no AVX-512.*skipped' -e 'skipped: no AVX-512'; then
        echo "N/A $s/$t ($flags): this CPU has no AVX-512"
    elif [ $good = 1 ]; then echo ok; rm -rf $W/$b
    else echo "FAIL $s/$t ($flags): $(tail -n 1 $W/$b/out) $(head -n 1 $W/$b/stderr)"; fi
    echo "$(($(date +%s%N) / 1000000 - t0)) $b" >> $W/times
    exit 0
fi
mkdir -p $W || exit 1
rm -f $W/times
if [ ! -f $W/bin/sh.exe ] || [ "$D/mcc" -nt $W/bin/sh.exe ] || [ "$D/windows-x64/lib/libc.a" -nt $W/bin/sh.exe ]; then
    MCC="$D/mcc" sh rootfs/mkwinbox.sh $W/bin || exit 1
fi
for s in $S; do
    if [ $# -gt 0 ]; then tests="$*"; else tests=$(cd tests/$s && ls *.expect 2>/dev/null | sed 's/\.expect$//'); fi
    for t in $tests; do
        # fpemu is aarch64 assembly; init.c is the first process of thr.sh's kernel
        [ -f tests/$s/$t.expect ] && [ $t != fpemu ] && for n in 1 2 3 4 5; do echo "$s $t $n"; done
    done
done | sort -t' ' -k2,2 | awk '/manyfiles|fopenmany/ { print; next } { l[++n] = $0 } END { for (i = 1; i <= n; i++) print l[i] }' | # the long ones first
    WIN_DIR=$W xargs -P $J -L 1 sh "$0" "$D" --unit > $W/results
sort -rn $W/times -o $W/times
grep -v '^ok' $W/results | sort
p=$(grep -c '^ok' $W/results); f=$(grep -vc -e '^ok' -e '^N/A' $W/results); a=$(grep -c '^N/A' $W/results)
echo "windows: $p passed, $f failed, $a not run to a verdict (N/A)"
[ $f = 0 ]
