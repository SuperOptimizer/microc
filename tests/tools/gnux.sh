# gnux.sh: as gnu.sh, for xargs, cut and other text tools: beside this machine's GNU ones, the
# command lines people type. `c TOOL 'ARGS'` runs both in the directory t; what goes to standard error is compared only
# as "something or nothing". Without GNU coreutils: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir ref
# (GNU's tools are gnuNAME on a machine whose NAME is another implementation)
for t in date touch xargs cut du df gzip zstd tar id groups sed; do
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
# ---- xargs
(cd t && seq 1 10 > n && printf 'a b\n c  d \n\ne "f g" h\\ i\n' > words && printf 'one\0two three\0\0four\n\0' > zero && printf 'x:y z:w\n' > colon &&
    printf 'l1 a\nl2 b \nl3 c\nl4\n' > lines && printf "it's\n" > badq && : > empty && printf '  lead\nmid dle\n' > repl)
for a in "< n" "-n 3 < n" "-n3 echo x < n" "-n 1 < words" "< words" "-L 1 < lines" "-L 2 < lines" "-l < lines" "-L 1 echo got < words" "-I {} echo '<{}>' < repl" \
    "-I X echo X-X < n | head -3" "-i echo '[{}]' < repl" "-0 < zero | od -c" "-0 -n 1 < zero | od -c" "-0 -n 1 echo x < zero" "-d : < colon | od -c" "-d : -n 1 < colon | od -c" \
    "-d '\\n' -n 1 echo '<' < words" "-d ' ' < colon | od -c" "-r < empty" "< empty" "-r echo x < empty" "echo x < empty" "-t -n 5 < n" "-t < empty" "-rt < empty" \
    "-a n" "-a n -n 4" "-a nothing" "-E 5 < n" "-E 5 -n 2 < n" "-e5 < n" "-s 20 < n" "-s 12 echo < n" "-s 5 < n" "-x -s 20 < n" "-n 2 -x < n" "-P 1 -n 5 < n" \
    "-n 1 sh -c 'exit 0' < n; echo \$?" "-n 1 sh -c 'exit 3' < n; echo \$?" "sh -c 'exit 255' < n; echo \$?" "-n 1 sh -c 'exit 255' x < n 2>/dev/null; echo \$?" \
    "nosuchcommandhere < n; echo \$?" "-n 1 sh -c 'kill \$\$' < n 2>/dev/null; echo \$?" "false < n; echo \$?" "true < empty; echo \$?" "-n 0 < n" "-L 0 < n" "-Z < n" \
    "--bogus < n" "< badq" "-0 < badq" "-d '\\n' < badq" "--null -n 1 < zero | od -c" "--max-args=4 < n" "--max-lines=2 < lines" "--replace echo 'r:{}' < repl" \
    "--replace=@ echo 'r:@' < repl" "--delimiter=: < colon | od -c" "--no-run-if-empty < empty" "--verbose -n 6 < n" "--arg-file=n -n 5" "--max-chars=20 < n" \
    "--eof=5 < n" "-n 2 -L 1 < lines" "-L 1 -n 2 < lines" "-I {} -n 2 echo < n | head -2" "-n 3 -I {} echo '{}' < n | head -2" "cat < n" "sh -c 'cat; echo \"got \$@\"' x < n" \
    "-n 4 printf '%s-%s|' < n" "-0 printf '[%s]' < words | od -c" "-I {} sh -c 'echo \"{} {}\"' < repl" "echo 'a  b' < n" "-n 1 echo 'pre fix' < words" \
    "-n 3 -t echo < n 2>&1" "-P 0 -n 1 true < n; echo \$?" "-P 3 -n 2 sh -c 'exit 1' < n; echo \$?"; do
    c xargs "$a"
done
# -P runs them at the same time: four sleeps of 0.5 s take well under 2 s, and all four are heard from
s0=$(date +%s%N); out=$(seq 1 4 | xargs -P 4 -n 1 sh -c 'sleep 0.5; echo done $1' x | sort | tr '\n' ' '); s1=$(date +%s%N)
[ "$out" = "done 1 done 2 done 3 done 4 " ] && [ $(((s1 - s0) / 1000000)) -lt 1600 ] && ok xargs-P-at-the-same-time || bad "xargs-P-at-the-same-time: '$out' in $(((s1 - s0) / 1000000)) ms"
s0=$(date +%s%N); seq 1 4 | xargs -P 2 -n 1 sh -c 'sleep 0.4' x; s1=$(date +%s%N); d=$(((s1 - s0) / 1000000))
[ $d -ge 750 ] && [ $d -lt 1500 ] && ok xargs-P-two-at-a-time || bad "xargs-P-two-at-a-time: $d ms"
done_group xargs
# ---- cut
(cd t && printf 'a:b:c:d\none\n:lead:\nx::z\n\nlast:line' > f && printf 'abcdefghij\n12\n\nxyz\n' > chars && printf 'a\tb\tc\n1\t2\n' > tabs && printf 'p,q\0r,s\0' > zf)
for l in 1 2 1,3 1-2 2- -2 1,3- 3,1 2-3,1 1-2,2-3 5 1-10 "1 3"; do
    for o in "-d: -f" "-d : -s -f" "-d: --complement -f" "-d: --output-delimiter=' | ' -f" "-d: --output-delimiter= -f" "-d : --complement --output-delimiter=+ -f"; do c cut "$o $l f"; done
    for o in "-c" "-b" "--complement -c" "--output-delimiter=_ -c" "-b --complement --output-delimiter=: "; do c cut "$o $l chars"; done
    c cut "-f $l tabs"; c cut "-f $l < tabs"; c cut "-z -d, -f $l zf | od -c"; c cut "--fields=$l --delimiter=: f"; c cut "-f$l -d: f chars"; c cut "-c$l f nothing chars"
done
for a in "f" "-f 0 f" "-f 1-0 f" "-f 3-1 f" "-f a f" "-f - f" "-f , f" "-f '' f" "-c 0 chars" "-d:: -f 1 f" "-d '' -f 1 f" "-c 1 -d : f" "-c 1 -s f" "-f 1 -c 2 f" "-f 1 -f 2 f" \
    "--bogus f" "-Z f" "-f 1 nothing" "-f 1 -d : - < f" "-d: -f2 -- f" "-nb 1-3 chars" "-f 1,1,1 -d : f" "-d : -f 1-3,2-4 f" "--characters=2-4 chars" "--bytes=-3 chars" \
    "-d' ' -f2 chars" "-s -f 1 chars" "-f 2 -d b chars" "-d: -f 100000000000 f" "-c 9999999999- chars"; do
    c cut "$a"
done
done_group cut
# ---- du (a tree on this file system, so that the blocks are the same for both), df (the numbers move: the digits are compared as digits)
mkdir -p t/du/a/b/c t/du/e; (cd t/du && seq 1 5000 > big && seq 1 100 > a/small && seq 1 20000 > a/b/mid && echo x > a/b/c/tiny && ln a/small a/hard && ln -s big link && : > e/empty)
for a in "du" "-a du" "-s du" "-sh du" "-h du" "-d 1 du" "-d 0 du" "--max-depth=1 du" "--max-depth=2 -h du" "-ad 1 du" "-c du/a du/e" "-sc du/a du/e du/big" "-b du" "-sb du" \
    "-k du" "-m du" "-sm du" "-ab du" "--apparent-size du" "-s --apparent-size -h du" "-s du/big du/link" "-L -s du/link 2>/dev/null | cut -f2" "-s du/nothing" "-s du/nothing du/e" \
    "-B 1 -s du" "-B1K du/a" "-BM -s du" "-sk du/a/small du/a/hard" "-s du/a/small du/a/hard" "-ah du/a/b" "-d 1 -a du/a" "-s -d 1 du" "--bogus du 2>&1 | grep -c unrecognized" "-d x du 2>&1 | grep -c 'invalid maximum depth'" "-0 -s du | od -c | head -2" \
    "-sh du/a du/e | sort -h" "--summarize --human-readable du" "--all --max-depth=1 du" "--total -s du/a" "-S du 2>/dev/null | wc -l" "-x -s du" "-s du/" "-s du/a/" "-hs du/big"; do
    c du "$a"
done
done_group du
D='s/[0-9]/N/g; s/N*N/N/g; s/  */ /g'
for a in "/" "-h /" "-hT /" "-T /" "-i /" "-hi /" "-P /" "-k /" "-m /" "-B1M /" "-BG /" "-h / /tmp" "-hT /tmp /proc" "-h ." "--output=source,target /" "--output=fstype,size,pcent /" \
    "--output /" "-h --output=size,used,avail /" "--total -h / /tmp" "-H /" "--si /" "-a / | wc -l | sed 's/[0-9]*/N/'" "-t tmpfs 2>/dev/null | grep -c ' /tmp\$'" "-x tmpfs 2>/dev/null | grep -c ' /tmp\$'" \
    "/nothing-here" "/ /nothing-here" "--bogus" "-Z /" "--output=bogus /" "-hT / | head -1 | cat -A" "-h / | head -1 | cat -A" "/ | head -1 | cat -A" "-i / | head -1 | cat -A" \
    "-P / | head -1 | cat -A" "-h /dev/null" "-T /proc/self" "--type=proc -a | wc -l" "-l / | wc -l" "--human-readable --print-type /" "--inodes /" "--portability /" "t/du/big"; do
    c df "$a | sed '$D'"
done
# the columns are GNU's: the same places for the same numbers
[ "$(df -hT / | sed 's/[0-9.]\+[KMGT%]\?/#/g')" = "$($R/df -hT / | sed 's/[0-9.]\+[KMGT%]\?/#/g')" ] && ok df-columns || bad df-columns
done_group df
# ---- gzip -l, zstd -l, tar -tv: what an archive holds, as the usual tools list it (the archives are the reference tools' own)
if [ -x $R/gzip ] && [ -x $R/zstd ] && $R/tar --version 2>/dev/null | grep -q GNU; then
    mkdir -p t/d/sub; (cd t && seq 1 50000 > l1.txt && echo hello > l2.txt && : > l0.txt && $R/gzip -k l1.txt l2.txt l0.txt && $R/gzip -c < l1.txt > noname.gz &&
        $R/zstd -kq l1.txt l2.txt l0.txt && cat l1.txt.zst l2.txt.zst > two.zst && $R/zstd -qc < l1.txt > stream.zst && $R/zstd -qc --no-check l2.txt > nocheck.zst &&
        echo hi > d/a && seq 1 20000 > d/sub/big && ln -s a d/l && ln d/a d/h && chmod 750 d/sub && chmod 4755 d/a && $B/mkfifo d/pipe &&
        $R/touch -d '2026-11-30 10:00' d/a d/sub/big d/sub d && $R/touch -h -d '2020-01-02 03:04' d/l && $R/tar -cf d.tar d && $R/tar -czf d.tgz d &&
        $R/tar --owner=0 --group=0 --numeric-owner -cf root.tar d && $R/tar --owner=someverylongusername:1234 --group=agroupwithalongname:99 -cf long.tar d)
    for a in "-l l1.txt.gz" "-l l2.txt.gz" "-l l0.txt.gz" "-l l1.txt.gz l2.txt.gz l0.txt.gz" "-lv l1.txt.gz | sed 's/[A-Z][a-z][a-z] [ 0-9][0-9] [0-9:]*/DATE/'" "-l noname.gz" \
        "-l l1.txt" "-l nothing.gz" "-l l1.txt.gz nothing.gz l2.txt.gz" "--list l2.txt.gz" "-l d.tgz"; do
        c gzip "$a"
    done
    done_group gzip-l
    for a in "-l l1.txt.zst" "-l l2.txt.zst" "-l l0.txt.zst" "-l l1.txt.zst l2.txt.zst" "-l two.zst" "-l stream.zst" "-l nocheck.zst" "-l l1.txt" \
        "-l l1.txt.zst l1.txt l2.txt.zst" "--list two.zst stream.zst"; do
        c zstd "$a"
    done
    done_group zstd-l
    for a in "-tvf d.tar" "tvf d.tar" "-tvzf d.tgz" "-tvf d.tgz" "-tvf root.tar" "-tvf long.tar" "--numeric-owner -tvf d.tar" "--numeric-owner -tvf long.tar" "-tvf d.tar d/sub" \
        "-tf d.tar --wildcards '*/sub*'" "-tf d.tar --wildcards 'd/[ah]'" "-tf d.tar --wildcards '*big'" "-tf d.tar '*big' 2>&1 | grep -v 'attern matching' | sed 's|^[^ ]*/ref/tar: |tar: |'" "-tf d.tar d/nothing d/a; echo \$?" "-xf d.tar nothing; echo \$?" "-tvf d.tar --wildcards '*/l'" \
        "-tf d.tar" "-tf d.tar d/a d/sub/big" "-tf d.tar --no-wildcards 'd/a'" "--list --verbose --file=d.tar" "-tvf d.tar | wc -l"; do
        c tar "$a 2>&1 | sed 's|^[^ ]*/ref/tar: |tar: |'"; 
    done
    done_group tar-list
else
    echo "skip: gzip -l, zstd -l, tar -tv (no reference gzip, zstd, GNU tar on this machine)"
fi
# ---- id, groups, sed --in-place, awk's time functions, the shell's <<< and kill -l
for a in "" "-u" "-g" "-G" "-un" "-gn" "-Gn" "-nu" "-ur" "-Gz | od -c | tail -2" "root" "-u root" "-Gn root" "-gn root" "0" "nosuchuserhere" "-n" "-ug" "-z" "--user --name" \
    "\$(id -un)" "-G \$(id -un)" "root \$(id -un)" "-u nosuchuserhere root"; do
    c id "$a"
done
for a in "" "root" "\$(id -un) root" "nosuchuserhere"; do c groups "$a"; done
done_group id-groups
for a in "--in-place 's/a/A/' sf; cat sf" "--in-place=.orig 's/b/B/' sf; cat sf sf.orig" "-i.bak -e 's/c/C/' sf; cat sf sf.bak" "-i 's/x/y/' sf nothing; echo \$?" \
    "--expression='s/a/1/' --quiet --expression=p sf" "--regexp-extended 's/(a|b)+/<&>/' sf" "-i -e 1d sf sf2; cat sf sf2" "-n -i p sf; cat sf" "-s -n '\$p' sf sf2"; do
    n=$((n + 1))
    (cd t && printf 'aab\nabc\ncab\n' > sf && cp sf sf2 && eval "sed $a") > our.out 2> our.err; os=$?
    (cd t && printf 'aab\nabc\ncab\n' > sf && cp sf sf2 && eval "$R/sed $a") > ref.out 2> ref.err; rs=$?
    if cmp -s our.out ref.out && [ $os = $rs ]; then :; else nbad=$((nbad + 1)); echo "FAIL sed $a: status $os (GNU: $rs)"; diff our.out ref.out | head -6; fi
done
done_group sed-long-options
is_() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
is_ awk-strftime "$(awk 'BEGIN { print strftime("%Y-%m-%d %H:%M:%S", 86400 * 365, 1); print strftime("%Y", 0, 1) + 0; print (length(strftime()) > 20) }')" "1971-01-01 00:00:00
1970
1"
is_ awk-systime "$(awk -v now=$(date +%s) 'BEGIN { d = systime() - now; print (d >= 0 && d < 5) }')" 1
is_ awk-mktime "$(TZ=UTC awk 'BEGIN { print mktime("2026 12 01 00 00 00"); print mktime("bad") }')" "1796083200
-1"
is_ sh-here-string "$(sh -c 'cat <<< "one two"; x=5; read a b <<< "p  q r"; echo "[$a][$b]"; wc -l <<< $x; tr a-z A-Z <<<word; cat 3<<<three <&3')" "one two
[p][q r]
1
WORD
three"
is_ sh-kill-l "$(sh -c 'kill -l | grep -c "SIG"; kill -l 9; kill -l 143; kill -l 0 2>/dev/null; echo $?') $(sh -c 'kill -l' | head -2 | tr '\n' ' ')" "20
KILL
TERM
1  1) SIGHUP  2) SIGINT "
exit 0
