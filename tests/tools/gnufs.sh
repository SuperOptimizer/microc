# gnufs.sh: as gnu.sh, for the tools that change files (cp mv rm mkdir rmdir ln chmod mktemp): beside this machine's GNU ones, the
# command lines people type. `c TOOL 'ARGS'` runs both in the directory t; what goes to standard error is compared only
# as "something or nothing". Without GNU coreutils: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir ref
# (GNU's tools are gnuNAME on a machine whose NAME is another implementation)
for t in date touch find cp mv rm mkdir rmdir ln chmod mktemp; do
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
# ---- cp, mv, rm, mkdir, rmdir, ln, chmod, mktemp: each case in a tree made anew; what is compared is what the tool says, its status,
# and the tree afterwards (names, kinds, modes, sizes, link targets, times to the second)
fresh() {
    [ -d t ] && $R/chmod -R u+rwX t; rm -rf t; mkdir -p t/d/sub t/e t/ro
    (cd t && echo a > a && echo bb > b && seq 1 2000 > big && echo x > d/x && echo y > d/sub/y && ln -s a la && ln -s d ld && ln -s nowhere dang &&
        ln -s ../a d/up && ln a hard && chmod 640 b && chmod 750 d/sub && echo r > ro/f && chmod 444 ro/f && chmod 555 ro && $B/mkfifo d/pipe &&
        $R/touch -d '2026-11-30 10:00:00' a b big d/x d/sub/y d/sub d && $R/touch -d '2026-11-29 09:00:00' e && umask 022)
}
tree_of() { (cd t && chmod 755 ro 2>/dev/null; $R/find . -mindepth 1 ! -name 'tmp.*' -printf '%p %y %m %s %l %TY%Tm%Td%TH%TM %n\n' 2>/dev/null | sed 's/\(.* d [0-7]* \)[0-9]* /\1- /; s/ \([0-9]*\) [0-9]*$/ \1/' | sort); }
# (directories: size left out; times of what a case makes are "now": only those the tree was given are kept in the comparison)
f() {
    tool=$1; shift; n=$((n + 1))
    fresh; (cd t && eval "$tool $1") > our.out 2> our.err; os=$?; tree_of | sed '/ 202611\(30\|29\)[0-9]*$/!s/ [0-9]*$/ now/' > our.tree
    fresh; (cd t && eval "$R/$tool $1") > ref.out 2> ref.err; rs=$?; tree_of | sed '/ 202611\(30\|29\)[0-9]*$/!s/ [0-9]*$/ now/' > ref.tree
    sed "s/^${tool}: //" our.err > our.m; sed "s/^[^:]*${tool}: //; /^Try '/d; /^warning: behavior of -n/d" ref.err > ref.m; sed "s|^$R/||" ref.out > ref.o2; mv ref.o2 ref.out; sed "s|^$R/||" our.out > our.o2; mv our.o2 our.out
    if cmp -s our.out ref.out && cmp -s our.tree ref.tree && [ $os = $rs ] && cmp -s our.m ref.m; then
        return 0
    fi
    nbad=$((nbad + 1))
    echo "FAIL $tool $1: status $os (GNU: $rs)"
    diff our.out ref.out | head -5; diff our.tree ref.tree | head -6; diff our.m ref.m | head -4
}
for a in "a new" "a b" "a d" "a d/" "a b d" "a b nothing" "a nothing/" "nothing new" "a" "" "d new" "-r d new" "-r d e" "-R d e/" "-a d new" "-a d e" "-r d d/sub" "-r d d" "-r d d/" "-r e e/x" \
    "-p a new" "-p a b" "-a a new" "-v a new" "-v a b d" "-rv d new" "-n a b" "-n a new" "-u a b" "-u b a" "-f a ro/f" "a ro/f" "a ro/new" "-t d a b" "-t nothing a" \
    "-t a b" "-T a d" "-T a new" "-T a b new" "-l a new" "-s a new" "-s a d/" "la new" "-P la new" "-d la new" "-r la new" "-rL ld new" "-r ld new" "-a ld new" \
    "-L la new" "dang new" "-P dang new" "-r dang e" "a a" "a ./a" "a hard" "d/x d/sub/y e" "-r d/sub e" "-r d/ new" "-r d/. new" "-r d/. e" "big new" "-rp d new" \
    "--parents d/sub/y e" "--parents -v d/sub/y e" "--preserve=mode b new" "--preserve=timestamps a new" "-a --no-preserve=mode b new" "-rn d e" "-ru d e" \
    "-r a d new" "-r d a e" "--bogus a b" "-Z a b" "-r d/pipe new" "-a d/pipe new" "-H la new" "-rH ld new" "-R -H d new" "-i a b < /dev/null" "-ri d e </dev/null" \
    "--target-directory=e a b" "-v -t e -- a b" "-rv d/sub d/x e" "-al a new" "-rs \$PWD/d new" "-b a b 2>/dev/null; echo"; do
    f cp "$a"
done
done_group cp
for a in "a new" "a b" "a d" "a d/" "a b d" "a b nothing" "a nothing/" "nothing new" "a" "" "d new" "d e" "d e/" "e d" "d d/sub" "d a" "a ld" "la new" "dang new" \
    "-v a new" "-v a b d" "-n a b" "-n a new" "-u a b" "-u b a" "-f a b" "-t d a b" "-t nothing a" "-T a d" "-T d e" "-T a b new" "a a" "a ./a" "a hard" "d/x d/sub e" \
    "d/sub e" "d/sub/ e" "-v d e" "--bogus a b" "-i a b < /dev/null" "a ro/new" "ro/f new" "d/sub d" "d/x d/sub/y" "-vn a b" "-t e -- a b" "e d/sub" "d/sub ." "a .." \
    "--target-directory=e a b" "ld new" "ld/ new" "-T ld e" "big e/big2"; do
    f mv "$a"
done
done_group mv
for a in "a" "a b nothing" "nothing" "-f nothing" "-f" "" "d" "-r d" "-rf d nothing" "-d d" "-d e" "-v a b" "-rv d" "-dv e d" "-r" "la" "ld" "ld/" "-r ld" "-r ld/" "dang" \
    "-f a nothing b" "-R e" "-r ." "-r .." "-r d/." "-r d/.." "-rf ./" "-i a < /dev/null" "-ri d < /dev/null" "-I a b" "--bogus a" "-Z a" "-r ro" "ro/f" "-f ro/f" \
    "-rf ro" "-- -nothing" "-v d" "-rv e" "d/pipe" "-r d/sub d/x" "a a" "-rv d/sub/ " "-fr" "-v nothing a" "hard" "--recursive --force --verbose d" "--dir e"; do
    f rm "$a"
done
done_group rm
for a in "new" "d" "-p d" "-p new/x/y" "new/x" "-p new/x/ y" "-v new" "-pv new/x/y" "-pv d/sub/z e" "-m 700 new" "-m 700 -p new/x" "-m u=rwx,g=rx new" "-m a=rwx new" \
    "-m 1777 new" "-m bogus new" "" "a" "-p a" "-p a/x" "a/x" "ro/x" "-p ro/x/y" "new new2 d new3" "-p ." "-p d/../new" "--bogus x" "-Z x 2>/dev/null; echo" "-pm 750 new/x" \
    "--mode=711 new" "--parents --verbose new/a/b" "-p ld/x" "ld/y" "dang" "-p dang/x" "-m 0 new" "-vp d e new"; do
    f mkdir "$a"
done
for a in "e" "d" "a" "nothing" "" "-p e" "-p d/sub" "-v e" "-pv d/sub" "e e" "--ignore-fail-on-non-empty d" "--ignore-fail-on-non-empty e d" "ld" "ro" "e/" "-p e/" \
    "--bogus e" "-pv e/../e"; do
    f rmdir "$a"
done
f mkdir "-p x/y/z; $R/rmdir -p x/y/z"; f mkdir "-p x/y/z; echo f > x/f; $R/rmdir -p x/y/z"; f mkdir "-p x/y/z; $R/rmdir -pv x/y/z"; f mkdir "-p x/y; $R/rmdir -p x/y/"
done_group mkdir-rmdir
for a in "a new" "-s a new" "-s a b" "-sf a b" "-f a b" "a b" "-s a d" "-s a d/" "-s a b d" "-s a b nothing" "a" "-s d/x" "" "-s nothing new" "nothing new" "d new" \
    "-s d new" "-sf d ld" "-sfn d ld" "-sn d ld" "-sfT d ld" "-sT a d" "-sfT a e" "-sv a new" "-v a new" "-sr a d/new" "-sr d/x e/new" "-sr d/sub e" "-sr a new" \
    "-sr \$PWD/a d/sub/new" "-r a new" "-st d a b" "-t d a b" "-t nothing a" "-s ../a d/new" "-sf a a" "-f a a" "-f a hard" "-s a la" "-sf a la" "-sf nothing dang" \
    "la new" "-L la new" "-P la new" "dang new" "-L dang new" "-sfv a b d" "--bogus a b" "-s '' new" "-sf a d/sub/y" "-f a d" "-sf a d" "-sfn a ld" "-i a b < /dev/null" \
    "--symbolic --force --verbose a b" "-s a new/" "-sfr d/x d/sub/y" "-sr ld/x new" "-sr la e/"; do
    f ln "$a"
done
done_group ln
for a in "600 a" "u+x a" "go-rwx a b" "a+r,u-w a" "755 a nothing b" "-R 700 d" "-R go-rwx d" "-R a+rX d e" "-R u=rwX,go=rX d" "-v 600 a" "-v 644 a" "-c 600 a b" \
    "-c 644 a" "-Rv 750 d" "-Rc g+w d" "" "600" "bogus a" "999 a" "u+q a" "-f 600 nothing" "600 nothing" "-R 755 dang" "755 dang" "755 la" "-R 700 ld" "-h 700 la 2>/dev/null; echo" \
    "+x a" "-x d/sub" "-w a" "-rw b" "=r a" "u=g b" "g=u,o= b" "a-x,u+s a" "+t e" "u+s,g+s a" "1755 e" "4755 a" "2750 d" "0 a" "00644 b" "--reference=b a" \
    "--reference=nothing a" "-R 600 nothing d/x" "o+w,g-r,u+x b" "ug+rw,o-rwx b" "a=rwx d/sub" "-v +x a b" "--changes 600 a" "--verbose 600 a" "--recursive 700 e" \
    "-R a-w d; chmod -R u+w d" "g+s d" "=,u+r a" "u-s,g-s a" "-R -v o-rx d" "777 ro" "--bogus 600 a" "-R 755 ." "D a"; do
    f chmod "$a"
done
done_group chmod
for a in "" "-d" "-u" "-du" "XXXXXX" "abXXXXXX" "-p . abXXXXXX" "-p d abXXXXXX" "--tmpdir=d abXXXXXX" "-t abXXXXXX" "--suffix=.txt abXXXXXX" "--suffix=.txt" "abXXXXcd" \
    "abXX" "ab" "-d -p . abXXXXXX" "a/XXXXXX" "nothing/XXXXXX" "-q nothing/XXXXXX" "--suffix=a/b XXXXXX" "--suffix=.c abXXXXcd" "-p nothing XXXXXX" "/tmp/abXXXXXX -t" \
    "XXXXXX YYXXXXXX" "-d d/sub/tXXXXXXXX" "abXXXXXX.txt" "--bogus" "-p d" "--tmpdir abXXXX" "d/XXXXXX"; do
    c mktemp "$a 2>&1 | sed 's/[A-Za-z0-9]\\{3,10\\}\\(\\.txt\\|cd\\|\\.c\\)\\?\$/RANDOM\\1/; s/tmp\\.RANDOM/tmp.R/' | sed 's/^[^:]*mktemp: /mktemp: /; /^Try /d'"
done
fresh
is_() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
is_ mktemp-file "$(p=$(mktemp -p t); stat -c '%F %a %s' $p; echo ${#p})" "regular empty file 600 0
16"
is_ mktemp-dir "$(p=$(mktemp -d -p t myXXXXXXXX); stat -c '%F %a' $p; echo ${#p})" "directory 700
12"
is_ mktemp-differ "$(for i in 1 2 3 4 5 6 7 8; do mktemp -u; done | sort -u | wc -l)" 8
done_group mktemp
chmod -R u+rwX t # (so that the next run can clear this one away)
exit 0
