# grep.sh: mbox's grep beside this machine's GNU grep on a matrix of options: the same output and the same status
# (what goes to standard error is not compared, only whether anything did). Without GNU grep: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir ref; ln -s /usr/bin/grep ref/grep   # (mbox's sh runs /usr/bin/grep as its own applet: the other one through a link)
ref/grep --version 2>/dev/null | $B/grep -q GNU || { echo "skip: grep (no GNU grep on this machine)"; exit 0; }
PATH=$B; export PATH
unset GREP_COLORS GREP_COLOR LC_ALL; LANG=C; export LANG
mkdir -p t/sub/deep t/.hid t/skipme
printf 'alpha\nbeta\nGamma\nalpha beta\nfoo_bar\nfoo bar\nfoobar\n\nlast line without newline' > t/a.txt
seq 1 40 | sed 's/^7$/seven/; s/^20$/twenty alpha/; s/^21$/alpha again/; s/^33$/ALPHA/' > t/nums
printf 'int main(void)\n{\n\treturn 0; /* alpha */\n}\n' > t/sub/m.c
printf '#define ALPHA 1\n#define beta(x) ((x)+1)\n' > t/sub/m.h
printf 'deep alpha\nx.y\nxzy\na*b\n[x]\n' > t/sub/deep/d.txt
printf 'hidden alpha\n' > t/.hid/h.txt; printf 'skip alpha\n' > t/skipme/s.txt
printf 'text alpha\n\000binary alpha\nmore\n' > t/bin.dat
printf 'ab\nabab\nababab\naXb\n' > t/rep
: > t/empty
ln -s a.txt t/link; ln -s nowhere t/dangling
printf 'alpha\nGamma\n' > pats; printf 'alpha\n\nbeta\n' > pats-empty
n=0; nbad=0
# one case: the arguments as a shell would take them, run in t by both
c() {
    case $1 in "-vc '' a.txt") return 0;; esac   # (GNU grep 3.12 prints no count for -v with the empty pattern)
    n=$((n + 1))
    (cd t && eval "grep $1") > our.out 2> our.err; os=$?
    (cd t && eval "../ref/grep $1") > ref.out 2> ref.err; rs=$?
    if cmp -s our.out ref.out && [ $os = $rs ] && [ "$([ -s our.err ] && echo y)" = "$([ -s ref.err ] && echo y)" ]; then
        return 0
    fi
    nbad=$((nbad + 1))
    echo "FAIL grep $1: status $os (GNU: $rs)"
    diff our.out ref.out | head -6; head -2 our.err ref.err
}
# the same where the order is the directory's with GNU grep: sorted
cs() { c "$1 | sort"; }

for o in "" -i -v -c -n -b -o -w -x -l -L -q -h -H -s -ob -on -ci -vc -vn -iw -in "-m 2" "-m 1 -c" -ow -io -vi -nb -Hn -Hc -hn; do
    c "$o alpha a.txt"; c "$o alpha a.txt nums"; c "$o 'foo.bar' a.txt"; c "$o -E 'alpha|beta' a.txt sub/m.h"; c "$o -F 'a*b' sub/deep/d.txt"
    c "$o nothing-matches a.txt"; c "$o '' a.txt"; c "$o -e alpha -e Gamma a.txt"; c "$o -f ../pats a.txt"; c "$o alpha < a.txt"
done
for o in "-A 1" "-B 1" "-C 1" "-A 2 -B 1" "-C 2 -n" "-C 1 -b" "-A 3 -v" "-2" "-C 1 -H" "-A 1 -c" "-B 2 -o" "-C 5" "-A 1 -m 1" "-nC1"; do
    c "$o alpha nums"; c "$o -i alpha nums a.txt"; c "$o -E '^(1|2)5\$' nums"; c "$o seven nums"; c "$o -e 3 nums"
done
for p in 'a.*a' '^alpha' 'a$' '^$' 'fo*' 'o\{2\}' '\(ab\)\1' '[[:upper:]]' '[^a-z ]' 'x\.y' 'x.y' '\[x\]' 'a\*b' 'alpha\|Gamma' 'fo\+' 'ba\?r' \
    '\<bar' 'foo\>' '\bbar\b' 'foo\w' '\Wbar' 'a\sb'; do
    c "'$p' a.txt sub/deep/d.txt rep"; c "-o '$p' a.txt sub/deep/d.txt rep"; c "-c '$p' a.txt sub/deep/d.txt rep"
done
for p in 'a.*a' 'alpha|Gamma' '(ab)+' '(ab){2}' '^(ab)*$' 'fo+' 'ba?r' 'a{2,}|b{2}' '[0-9]+' '\bbar\b' '\<foo' 'foo_?bar' '^.{5}$' 'x\.y|\[x\]' '(a|b)\1' \
    '\w+' '\s'; do
    c "-E '$p' a.txt sub/deep/d.txt rep nums"; c "-oE '$p' a.txt sub/deep/d.txt rep"; c "-cE '$p' a.txt rep"; c "-wE '$p' a.txt rep"; c "-xE '$p' a.txt rep"
    c "-iE '$p' a.txt"
done
for p in alpha 'a*b' '[x]' 'x.y' 'ALPHA' ''; do
    c "-F '$p' a.txt sub/deep/d.txt nums"; c "-Fi '$p' a.txt nums"; c "-Fx '$p' a.txt sub/deep/d.txt"; c "-Fw '$p' a.txt nums"; c "-Fo '$p' a.txt"; c "-Fc '$p' nums"
done
# files: binary, missing, a directory, a link, an empty one, standard input by name
c "alpha bin.dat"; c "-a alpha bin.dat"; c "-I alpha bin.dat"; c "-c alpha bin.dat"; c "-l alpha bin.dat a.txt"; c "text bin.dat"; c "-a more bin.dat"
c "--binary-files=text alpha bin.dat"; c "--binary-files=without-match alpha bin.dat a.txt"; c "-o alpha bin.dat"; c "-v zzz bin.dat"
c "alpha nothing-here"; c "-s alpha nothing-here"; c "alpha nothing-here a.txt"; c "-q alpha nothing-here a.txt"; c "-q alpha a.txt nothing-here"
c "-s alpha nothing-here a.txt"; c "alpha sub"; c "-s alpha sub"; c "alpha sub a.txt"; c "alpha link"; c "alpha dangling"; c "alpha empty"; c "-c alpha empty"
c "-L alpha empty a.txt"; c "-L zzz a.txt"; c "-L alpha a.txt"; c "-l zzz a.txt"; c "alpha - < a.txt"; c "-H alpha - < a.txt"; c "alpha a.txt - < nums"
c "-f ../pats-empty a.txt"; c "-c -f ../pats-empty a.txt"; c "-e alpha -f ../pats nums"; c "-f /dev/null a.txt"; c "-vf /dev/null a.txt"
c "-lZ alpha a.txt nums | tr '\\\\000' '@'"; c "-Z alpha a.txt nums | tr '\\\\000' '@'"; c "-cZ alpha a.txt nums | tr '\\\\000' '@'"
# options after the operands, long options, -- and a pattern that begins with a dash
c "alpha a.txt -n"; c "alpha -c a.txt nums"; c "-- -x a.txt"; c "-e -x a.txt"; c "alpha -- a.txt -n"; c "--regexp=alpha --line-number a.txt"
c "--ignore-case --count ALPHA a.txt nums"; c "--invert-match --max-count=2 alpha a.txt"; c "--context=1 alpha nums"; c "--after-context 1 --before-context=2 seven nums"
c "--files-with-matches alpha a.txt nums empty"; c "--files-without-match alpha a.txt nums empty"; c "--only-matching --byte-offset alpha a.txt"
c "--word-regexp foo a.txt"; c "--line-regexp alpha a.txt"; c "--no-filename alpha a.txt nums"; c "--with-filename alpha a.txt"; c "--quiet alpha a.txt"
c "--silent zzz a.txt"; c "--fixed-strings 'a*b' sub/deep/d.txt"; c "--extended-regexp 'a|b' rep"; c "--text alpha bin.dat"; c "--file=../pats a.txt"
c "--no-messages alpha nothing-here"; c "--bogus alpha a.txt"; c "-k alpha a.txt"; c "-m x alpha a.txt"; c "-A x alpha a.txt"; c ""; c "-E '(' a.txt"; c "'\\(' a.txt"
c "'[' a.txt"; c "-e"
# colour as GNU grep writes it
for o in "" -n -H -o -b -c -l "-C 1" -v -i "-on" "-Hnb"; do c "--color=always $o alpha a.txt nums"; c "--color=always $o -E 'a|b' rep"; done
c "--color=never alpha a.txt"; c "--color=auto alpha a.txt"; c "--colour=always -w foo a.txt"; c "--color alpha a.txt"
# -r: all that is under; names without ./ when no directory is named; links not followed unless -R or named
for o in "" -n -c -l -L -i -h -H -o -w "-m 1"; do
    cs "-r $o alpha"; cs "-r $o alpha ."; cs "-r $o alpha sub"; cs "-r $o alpha sub a.txt"; cs "-R $o alpha"; cs "-r $o alpha a.txt"; cs "-r $o zzz"
done
cs "-r --include='*.c' alpha"; cs "-r --include='*.c' --include='*.h' -i alpha"; cs "-r --exclude='*.txt' alpha"; cs "-r --exclude-dir=sub alpha"
cs "-r --exclude-dir=skipme --exclude-dir=.hid alpha"; cs "-r --exclude-dir='s*' alpha ."; cs "-r --include='*.txt' --exclude='a*' alpha"; cs "-rI alpha"
cs "-ra alpha"; cs "-r alpha sub/"; cs "-r alpha sub/deep/d.txt"; cs "-rc alpha sub/deep"; cs "-rl '' ."; cs "-rL alpha"; cs "--recursive alpha sub"
cs "--dereference-recursive -l alpha"; cs "-r --include '*.h' ALPHA"; cs "--exclude='*.txt' alpha a.txt nums"; cs "--include='*.txt' alpha a.txt nums"
cs "-rs alpha"; cs "-rq alpha"; cs "-r -e alpha -e beta --include='*.h' -i"; cs "alpha -r"; cs "-rn 'x.y' sub"; cs "-rF 'x.y' sub"
[ $nbad = 0 ] && ok "grep-as-GNU ($n cases)" || bad "grep-as-GNU: $nbad of $n cases differ"
# what is ours to decide: a long line, many lines, a large file in little memory
awk 'BEGIN { for (i = 0; i < 200000; i++) printf "word%d ", i; print "needle" }' > longline
[ "$(grep -c needle longline) $(grep -o 'word199999 needle' longline)" = "1 word199999 needle" ] && ok long-line || bad long-line
seq 1 3000000 > many; [ "$(grep -c '99$' many) $(grep -n '^2999999$' many)" = "30000 2999999:2999999" ] && ok many-lines || bad many-lines
exit 0
