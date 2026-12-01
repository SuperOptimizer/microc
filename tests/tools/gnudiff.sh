# gnudiff.sh: as gnu.sh, for diff: beside this machine's GNU diff, the
# command lines people type. `c TOOL 'ARGS'` runs both in the directory t; what goes to standard error is compared only
# as "something or nothing". Without GNU coreutils: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir ref
# (GNU's tools are gnuNAME on a machine whose NAME is another implementation)
for t in date touch diff patch; do
    if [ -x /usr/bin/gnu$t ]; then ln -s /usr/bin/gnu$t ref/$t; elif [ -x /usr/bin/$t ]; then ln -s /usr/bin/$t ref/$t; fi
done
ref/date --version 2>/dev/null | $B/grep -q GNU || { echo "skip: gnu (no GNU coreutils on this machine)"; exit 0; }
PATH=$B; export PATH
unset LC_ALL; LANG=C; export LANG
TZ=CST6CDT,M3.2.0,M11.1.0; export TZ
mkdir t; R=$(pwd)/ref
n=0; nbad=0
c() {
    tool=$1; shift
    n=$((n + 1))
    (cd t && eval "$tool $1") > our.out 2> our.err; os=$?
    (cd t && eval "$R/$tool $1") > ref.out 2> ref.err; rs=$?
    if cmp -s our.out ref.out && [ $os = $rs ] && [ "$([ -s our.err ] && echo y)" = "$([ -s ref.err ] && echo y)" ]; then
        return 0
    fi
    nbad=$((nbad + 1))
    echo "FAIL $tool $1: status $os (GNU: $rs)"
    diff our.out ref.out | head -6; head -2 our.err ref.err
}
done_group() { [ $nbad = 0 ] && ok "$1-as-GNU ($n cases)" || bad "$1-as-GNU: $nbad of $n cases differ"; n=0; nbad=0; }
# ---- pairs of files, each form of output, each way of ignoring
(cd t && printf 'a\nb\nc\nd\ne\n' > f1 && printf 'a\nB\nc\ne\nf\n' > f2 && : > empty && printf 'one\n' > one && printf 'one' > one.nonl && printf 'a\nb\nc' > f1.nonl &&
    seq 1 200 > s1 && seq 1 200 | sed '3d; 50s/.*/fifty/; 51s/.*/fifty-one/; 120a\
new line
180,185d; $a\
last' > s2 && seq 1 200 | sed '100,110d' > s3 && seq 1 30 > t1 && seq 1 30 | sed '5s/$/ x/; 12s/$/ y/; 20s/$/ z/; 28d' > t2 &&
    printf 'x\nx\nx\ny\nx\nx\n' > dup1 && printf 'x\nx\ny\nx\nx\nx\nx\n' > dup2 && printf 'a\n\nb\n\n\nc\n' > bl1 && printf 'a\nb\n\nc\n\n' > bl2 &&
    printf 'Hello World\nfoo  bar\n\tTab\nend \n' > ws1 && printf 'hello world\nfoo bar\n        Tab\nend\n' > ws2 && printf 'a\r\nb\r\nc\r\n' > crlf && printf 'a\nb\nc\n' > lf &&
    printf 'int f(void)\n{\n    int a;\n    a = 1;\n    return a;\n}\n\nstatic int g(int x)\n{\n    x++;\n    x++;\n    x++;\n    x++;\n    return x;\n}\n' > c1.c &&
    sed 's/a = 1/a = 2/; 13s/x++/x += 2/' c1.c > c2.c && printf 'bin\0ary\n' > bin1 && printf 'bin\0ary2\n' > bin2 && printf 'a\tb\tc\nlong line %s\n' "$(seq -s ' ' 1 60)" > wide1 &&
    printf 'a\tB\tc\nlong line %s\n' "$(seq -s ' ' 2 61)" > wide2 && printf '}\n\nvoid a()\n{\n}\n\nvoid b()\n{\n}\n' > br1 && printf '}\n\nvoid a()\n{\n}\n\nvoid n()\n{\n}\n\nvoid b()\n{\n}\n' > br2 &&
    $R/touch -d '2026-11-30 10:00:00.123456789' f1 s1 t1 c1.c dup1 bl1 ws1 crlf one empty f1.nonl wide1 br1 bin1 &&
    $R/touch -d '2026-12-01 09:30:00' f2 s2 s3 t2 c2.c dup2 bl2 ws2 lf one.nonl wide2 br2 bin2)
pairs="f1:f2 f2:f1 f1:f1 empty:f1 f1:empty empty:empty one:one.nonl one.nonl:one f1.nonl:f1 f1:f1.nonl s1:s2 s2:s1 s1:s3 s3:s2 t1:t2 dup1:dup2 dup2:dup1 bl1:bl2 ws1:ws2 crlf:lf c1.c:c2.c \
    br1:br2 br2:br1 wide1:wide2 one:f1 f1.nonl:one.nonl"
for p in $pairs; do
    a=${p%:*}; b=${p#*:}
    for o in "" -u -c "-U 0" "-U 1" "-U 10" "-C 1" "-C 0" -q -s "-u -p" "-c -p" -y "-y -W 60" "-y --suppress-common-lines" "-y --left-column" "-y -t" "-u -t" -t -i -b -w -B "-b -B" -Z -E \
        "--strip-trailing-cr" "-u -b" "-u -w -i" "-u -B" "--color=always" "-u --color=always" "-c --color=always" "-u -L left -L right" "-c --label one --label two" "-u0" "-5" "-u -1" \
        "--unified=2" "--context=2" "--normal" "-u -I '^[0-9]*\$'" "-I 'x'" "-u -F '^static'" "-a" "-ua" "-N" "--brief" "-qs" "-w -q" "-i -s"; do
        c diff "$o $a $b"
    done
done
c diff "bin1 bin2"; c diff "-q bin1 bin2"; c diff "-a bin1 bin2 | od -c | head -3"; c diff "bin1 bin1"; c diff "-u bin1 f1"; c diff "f1 nothing"; c diff "nothing f1"; c diff "-N f1 nothing"
c diff "-uN nothing f1 | sed 1,2d"; c diff "-N nothing nothing2"; c diff "f1"; c diff ""; c diff "f1 f2 f1"; c diff "--bogus f1 f2"; c diff "-J f1 f2"; c diff "-U x f1 f2"; c diff "- f2 < f1"
c diff "f1 - < f2"; c diff "-u - f2 < f1 | sed 1,2d"; c diff "-u f1 f2 | sed 1,2d | patch -o - f1 2>/dev/null"; c diff "-c s1 s2 | patch -o - s1 2>/dev/null | md5sum"; c diff "s1 s2 | patch -o - s1 2>/dev/null | md5sum"
c diff "-u f1 f2 | head -2 | cut -f1"; c diff "-u f1 f2 | head -2 | cut -f2 | cut -c1-29"; c diff "-c f1 f2 | head -2 | cut -f2 | cut -c1-29"
done_group diff-files
# ---- two trees
mkdir -p t/ta/sub/deep t/tb/sub/deep t/ta/onlya t/tb/onlyb t/ta/kind t/ta/same t/tb/same
(cd t && cp f1 ta/f && cp f2 tb/f && cp s1 ta/sub/s && cp s2 tb/sub/s && echo same > ta/same/x && echo same > tb/same/x && echo a > ta/onlya/x && echo b > tb/onlyb/y && echo k > tb/kind &&
    echo d1 > ta/sub/deep/d && echo d2 > tb/sub/deep/d && cp bin1 ta/bin && cp bin2 tb/bin && echo new > tb/newfile && echo gone > ta/gone && echo o > ta/x.o && echo O > tb/x.o &&
    ln -s f ta/link && ln -s f tb/link && echo e > ta/same/eq && echo e > tb/same/eq)
for o in "" -r -q -rq -ru -rc "-r -u" -rN -ruN -rqN -rs "-r -x '*.o'" "-r -x '*.o' -x sub" "-r --exclude=bin -q" -rb "-ry --suppress-common-lines -W 50" "-r --brief --report-identical-files" \
    "-rU 1" "-r --color=always" "-Nr -u" "-r -x '*'" -N -s -u; do
    c diff "$o ta tb"; c diff "$o tb ta"
done
c diff "-r ta ta"; c diff "-rs ta/same tb/same"; c diff "ta/f tb"; c diff "ta tb/f"; c diff "-u ta/f tb | sed 1,2d"; c diff "-r ta nothing"; c diff "-rN ta nothing | grep -c '^diff'"; c diff "-r ta/sub tb/sub"
(cd t && mkdir -p la lb && ln -s x la/e && ln -s y lb/e && ln -s nowhere la/g && echo hi > lb/g && ln -s same la/s && ln -s same lb/s && echo r > la/r && echo r > lb/r)
c diff "-r --no-dereference la lb"; c diff "--no-dereference -rq lb la"
c diff "-r ta/ tb/"; c diff "-rq ta/kind tb/kind"; c diff "-r ta/onlya tb/onlyb"; c diff "-ru ta tb | grep -v '^[-+][-+][-+] '"; c diff "-rc ta tb | grep -v '^[-*][-*][-*] t'"
done_group diff-trees
# two links that lead nowhere are the same when they say the same (GNU diff calls each an error unless told --no-dereference)
(cd t && mkdir -p na nb && ln -s nowhere na/d && ln -s nowhere nb/d && diff -r na nb > ../our.out 2>&1) && [ ! -s our.out ] && ok diff-dangling-links-same || bad diff-dangling-links-same
(cd t && ln -s x na/e && ln -s y nb/e; diff -r na nb > ../our.out 2>&1; [ $? = 1 ]) && grep -q '^Symbolic links na/e and nb/e differ' our.out && ok diff-dangling-links-differ || bad diff-dangling-links-differ
# ---- large and unlike: the script need not be GNU's, line for line; it must be right (patch makes the second file of the first with it) and no longer than GNU's by much
awk 'BEGIN { srand(7); for (i = 0; i < 30000; i++) printf "line %d %d\n", i, int(rand() * 50) }' > t/big1
awk 'BEGIN { srand(7); for (i = 0; i < 30000; i++) { r = rand(); v = int(r * 50); k = (i * 7919) % 100; if (k < 3) continue; if (k < 6) printf "added %d\n", i; printf "line %d %d\n", i, (k == 50 ? v + 1 : v) } }' > t/big2
awk 'BEGIN { srand(11); for (i = 0; i < 20000; i++) printf "%d\n", int(rand() * 40) }' > t/rnd1
awk 'BEGIN { srand(12); for (i = 0; i < 20000; i++) printf "%d\n", int(rand() * 40) }' > t/rnd2
awk 'BEGIN { for (i = 0; i < 40000; i++) printf "u%d\n", i }' > t/un1; awk 'BEGIN { for (i = 0; i < 40000; i++) printf "v%d\n", i }' > t/un2
for p in big1:big2 big2:big1 rnd1:rnd2 un1:un2 big1:rnd1; do
    a=${p%:*}; b=${p#*:}
    s0=$(date +%s); (cd t && diff $a $b > our.d; diff -u $a $b > our.u; $R/diff $a $b > ref.d; $R/patch -s -o got.n $a our.d; $R/patch -s -o got.u $a our.u); s1=$(date +%s)
    ol=$(grep -c '^[<>]' t/our.d); rl=$(grep -c '^[<>]' t/ref.d)
    if cmp -s t/got.n t/$b && cmp -s t/got.u t/$b && [ $ol -le $((rl + rl / 5 + 10)) ] && [ $((s1 - s0)) -lt 60 ]; then ok "diff-large $p ($ol lines changed, GNU $rl)"
    else bad "diff-large $p: $ol lines changed (GNU $rl), $((s1 - s0)) s, patch $(cmp -s t/got.n t/$b && echo right || echo wrong) $(cmp -s t/got.u t/$b && echo right || echo wrong)"; fi
done
exit 0
