# gnu.sh: mbox's everyday tools beside this machine's GNU ones (coreutils, diffutils): the same output and status for the
# command lines people type. `c TOOL 'ARGS'` runs both in the directory t; what goes to standard error is compared only
# as "something or nothing". Without GNU coreutils: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir ref
# (GNU's tools are gnuNAME on a machine whose NAME is another implementation)
for t in date touch cmp diff stat ls base64 cksum tac nl paste split md5sum sha1sum sha224sum sha256sum sha384sum sha512sum printenv yes \
    hexdump xxd strings column tree file cat head tail basename dirname seq readlink realpath; do
    if [ -x /usr/bin/gnu$t ]; then ln -s /usr/bin/gnu$t ref/$t; elif [ -x /usr/bin/$t ]; then ln -s /usr/bin/$t ref/$t; fi
done
ref/date --version 2>/dev/null | $B/grep -q GNU || { echo "skip: gnu (no GNU coreutils on this machine)"; exit 0; }
PATH=$B; export PATH
unset LC_ALL; LANG=C; export LANG
TZ=CST6CDT,M3.2.0,M11.1.0; export TZ
mkdir t; R=$(pwd)/ref
n=0; nbad=0; group=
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

# ---- date -d: what is written, to seconds; what is counted from now, to the day
F="'+%Y-%m-%d %H:%M:%S %z %a'"
for w in '2026-12-01' '2026-12-01 14:30' '2026-12-01 14:30:05' '2026-12-01T14:30:05' '2026-12-01T14:30:05Z' '2026-12-01 14:30:05 UTC' \
    '2026-12-01 14:30:05+01:00' '2026-12-01T14:30:05-0800' '2026-07-04 12:00 +0530' '20261201' '20261201 0930' '12/01/2026' '12/01/2026 08:15' \
    'Dec 1 2026' '1 Dec 2026' 'December 1, 2026' '1 December 2026 14:30' 'Dec 1 2026 2:30pm' 'Tue, 01 Dec 2026 14:30:05 +0000' \
    'Tue Dec  1 14:25:43 CST 2026' '2026-03-08 12:00' '2026-07-01' '2024-02-29 23:59:59' '1999-12-31 23:59:59' '1970-01-01 00:00:00 UTC' \
    '2038-01-19 03:14:08 UTC' '2026-12-01 12:00am' '2026-12-01 12:00pm' '@0' '@1796143967' '@-86400' \
    '2026-12-01 + 2 days' '2026-12-01 2 days ago' '2026-12-01 14:30 3 hours' '2026-12-01 -1 week' '2026-12-01 next month' \
    '2026-12-01 last year' '2026-01-31 + 1 month' '2026-12-01 1 year ago' '2026-12-01 + 90 minutes' '2026-12-01 10 seconds ago' \
    '2026-12-01 + 1 fortnight' '2026-12-01 tomorrow' '2026-12-01 yesterday' '2026-12-01 14:30:05.250' 'not a date' '2026-13-01' '' '2026-12-01 25:00'; do
    c date "-d '$w' $F"; c date "-u -d '$w' $F"; c date "--date='$w' +%s"
done
for w in now today yesterday tomorrow '2 days ago' '3 weeks ago' '+1 month' 'next year' 'last month' '-10 days' '1 year ago' 'next week' '5 days'; do
    c date "-d '$w' +%Y-%m-%d"
done
for f in +%s +%F +%T +%D '+%Y%m%d-%H%M%S' '+%a %b %e %Y' '+%j %U %u %w' '+%I:%M %p' '+%H:%M:%S.%N' '+%3N' '+%s.%6N' '+%Z %z %:z' '+%%' '+%c' '+%x %X' \
    '+%C %y %G %g %V' '+%h %n%t|' '+%R %r' '+%k %l' -R -I -Iseconds -Iminutes -Ihours -Ins --iso-8601 --iso-8601=seconds --rfc-3339=seconds \
    --rfc-3339=date --rfc-3339=ns --rfc-email; do
    c date "-d '2026-12-01 14:30:05.123456789' '$f'"; c date "-u -d '2026-07-04 03:04:05' '$f'"; c date "-d @86400 '$f'"
done
for w in 2021-01-01 2021-01-03 2021-01-04 2020-12-31 2024-12-30 2026-01-01 2027-01-03 2016-01-03 2015-12-31 2032-12-31 2018-12-31; do c date "-d $w '+%G %g %V %u %j %U %W'"; done
echo x > t/f; touch -d '2021-02-03 04:05:06' t/f
c date "-r f +%s"; c date "-r f"; c date "-r nothing-here"; c date "--reference=f -u +%F"; c date "-d"; c date "--bogus"; c date "-u +%Z"
done_group date

# ---- touch: the times it leaves (stat prints them), files made or not
# (of the link only the time it was changed: when it was last followed depends on the file system's atime rule and on who else looked)
S="; $R/stat -c '%n %x %y' a b 2>&1; $R/stat -c '%n %y' l 2>&1; ls"
fresh() { rm -rf t; mkdir t; echo a > t/a; ln -s a t/l; $R/touch -d '2001-02-03 04:05:06' t/a; }
for o in "-d '2026-12-01 14:30:05' a" "-d '2026-12-01 14:30:05.5' a" "-d '2026-12-01' a b" "-d @86400 a" "-d '2026-12-01T14:30:05Z' a" \
    "-t 202612011430 a" "-t 202612011430.05 a" "-t 2612011430 a" "-t 9912011430 a" "-t 12011430 a; $R/touch -d '2001-02-03' a" \
    "-d '2020-01-01' b; touch -r b a" "-d '2020-01-01' b; touch -r b -a a" "-d '2020-01-01' -m a" "-d '2020-01-01' -a a" \
    "-c -d '2020-01-01' b" "-c b" "--no-create -t 202001010000 b a" "-d '2020-01-01' -h l" "-d '2020-01-01' l" "--date='2020-01-01 00:00:01' a" \
    "--reference=l b" "-d 'not a date' a" "-t 2026 a" "-t 202613011430 a" "-r nothing-here a" "-d '2020-01-01' nowhere/b" "-d '2020-01-01' ." \
    "-am -d '2020-01-01' a" "-d '2 days ago' b; $R/touch -d '2001-02-03' b" "-d '2020-01-01' -- -x; $R/stat -c '%n %y' ./-x" "-t 202001010000 a -c b"; do
    fresh; c touch "$o $S"
done
fresh; (cd t && touch b a) && [ -f t/b ] && [ "$(ref/stat -c %Y t/a)" -ge "$(($(ref/date +%s) - 5))" ] && ok touch-now || bad touch-now
done_group touch

# ---- cmp: the first difference, all of them, the ends of files
rm -rf t; mkdir t
printf 'one\ntwo\nthree\n' > t/a; printf 'one\ntwo\nthree\n' > t/same; printf 'one\ntWo\nthrEe\n' > t/b; printf 'one\ntwo\n' > t/short
printf 'one\ntwo\nthr' > t/cut; : > t/empty; printf 'xxone\ntwo\nthree\n' > t/shifted; head -c 300000 /dev/urandom > t/big1
cp t/big1 t/big2; printf Z | dd of=t/big2 bs=1 seek=280000 conv=notrunc 2> /dev/null
for o in "" -s -l -b "-n 5" "-n 6" "-i 2" "-l -n 12" "-s -n 3" --silent --quiet --verbose "--bytes=4" "-i 1:3" "--ignore-initial=4"; do
    for f in "a same" "a b" "a short" "short a" "a cut" "cut a" "a empty" "empty a" "empty empty" "a a" "big1 big2" "a nothing-here" "nothing-here a" \
        "a ." "a - < b" "- a < same" "a"; do
        case "$o $f" in "-l big1 big2"|"--verbose big1 big2") continue;; esac   # (GNU cmp 3.12: status 0 there)
        c cmp "$o $f"
    done
done
c cmp "shifted a 2"; c cmp "shifted a 2 0"; c cmp "a shifted 0 2"; c cmp "-l a b | wc -l"; c cmp ""; c cmp "-k a b"; c cmp "a b extra 1 2"
done_group cmp

# ---- diff where nothing is loaded: the same files, -q, binary files
c diff "a same"; c diff "-q a b"; c diff "-q a same"; c diff "big1 big2"; c diff "-q big1 big2"; c diff "--brief a short"; c diff "a a"; c diff "-s a same"
c diff "-q a nothing-here"; c diff "empty empty"; c diff "-q empty a"
done_group diff

# ---- the smaller tools: bytes
rm -rf t; mkdir t
printf 'one\ntwo\n\nthree\n' > t/a; printf 'x\ty z\n1\t2 3\nlonger-cell\tb c\n' > t/tab; : > t/empty; printf 'no newline' > t/nonl
head -c 5000 /dev/urandom > t/bin; seq 1 2500 > t/nums; printf 'ab\000cd\001hello world\377\376text here\n\000xyz' > t/mixed
head -c 100 /dev/zero > t/zeros; printf 'abcdefghijklmnopqrstuvwxyz0123456789' > t/alpha
for f in a bin empty nonl alpha; do
    for o in "" "-w 0" "-w 20" "-w 76" "--wrap=5"; do c base64 "$o $f"; done
    c base64 "$f | base64 -d | cmp - $f"; c base64 "-w 0 $f | base64 --decode | cmp - $f"; c base64 "< $f"
done
printf 'aGVsbG8=\n' > t/b64; printf 'aGVs bG8=\n' > t/b64sp; printf 'aGV$sbG8=\n' > t/b64bad; printf 'aGVsbG8' > t/b64nopad
c base64 "-d b64"; c base64 "-d b64sp"; c base64 "-d b64bad"; c base64 "-di b64bad"; c base64 "-d b64nopad"; c base64 "-d empty"; c base64 "nothing-here"
c base64 "--bogus a"
done_group base64
for f in a bin empty nonl "a bin" nothing-here "< nums" "-" ; do c cksum "$f"; done
done_group cksum
for k in md5sum sha1sum sha224sum sha256sum sha384sum sha512sum; do
    for f in a bin empty nonl "a bin empty" nothing-here "< nums" "a nothing-here" "." "--tag a bin" "-b a" "-t a"; do c $k "$f"; done
    (cd t && $R/$k a bin nums > ok.$k && { cat ok.$k; echo "0000 nothing"; } > junk.$k && sed 's/^[0-9a-f]/X/' ok.$k > bad0.$k &&
        $R/$k --tag a bin > tag.$k && { $R/$k a; $R/$k nothing-here; } > miss.$k 2> /dev/null; printf '%s  a\n' "$($R/$k < bin | cut -d' ' -f1)" > wrong.$k
        printf '%s  nothing-here\n' "$($R/$k < bin | cut -d' ' -f1)" > miss.$k; cat ok.$k >> miss.$k)
    for o in -c "-c --quiet" "-c --status" "--check" "-c --ignore-missing" "-c -w" "-c --strict" "-c --quiet --ignore-missing"; do
        for l in ok junk bad0 tag wrong miss; do c $k "$o $l.$k"; done
        c $k "$o ok.$k wrong.$k"; c $k "$o < ok.$k"; c $k "$o nothing-here"; c $k "$o empty"; c $k "$o a"
    done
done
done_group checksums
for o in "" -C -v "-C -v" "-n 20" "-C -n 20" "-s 10" "-C -s 10 -n 37" "-C -s 0x10"; do
    for f in a bin empty zeros alpha mixed "a alpha" "< nums" nothing-here; do c hexdump "$o $f"; done
done
done_group hexdump
if [ -e ref/xxd ]; then
    for o in "" -p -u "-c 8" "-g 1" "-g 4" "-g 0" "-l 20" "-s 10" "-s 10 -l 7" "-c 32 -g 8" "-p -c 10" -i "-u -p" "-l 0"; do
        for f in a bin empty zeros alpha mixed "< nums"; do c xxd "$o $f"; done
    done
    for f in a bin alpha mixed nums; do c xxd "$f | xxd -r | cmp - $f"; c xxd "-p $f | xxd -r -p | cmp - $f"; c xxd "-c 7 -g 3 $f | xxd -r -c 7 | cmp - $f"; done
    c xxd "nothing-here"; c xxd "a out && cat out"
    done_group xxd
fi
if [ -e ref/strings ]; then
    for o in "" "-n 2" "-n 8" "-t x" "-t d" "-t o" -a "-3" "-n 1 -t d"; do for f in a bin mixed alpha empty zeros "a mixed" "< mixed" nothing-here; do c strings "$o $f"; done; done
    done_group strings
fi
# ---- lines
for f in a nums empty nonl "a nums" "< a" nothing-here "a nothing-here nonl" "-"; do c tac "$f"; done
done_group tac
for o in "" "-b a" "-b t" "-w 3" "-s :" "-s ' -> '" "-v 10" "-i 5" "-n ln" "-n rz" "-n rn -w 4" "-ba -s. -w2 -v0"; do for f in a nonl empty "a nonl" "< a" nothing-here; do c nl "$o $f"; done; done
done_group nl
for o in "" "-d," "-d :," "-s" "-s -d," "-d '\\n'" "-d ''" "--delimiters=xy" "--serial"; do
    for f in "a tab" "a a a" "nums a" "a" "- - < nums" "- a - < nums" "empty a" "a nothing-here" "nonl a" "- - - < a"; do c paste "$o $f"; done
done
done_group paste
sp() { c split "$1; ls | tr '\\n' ' '; cat $2* | cmp - $3; wc -c $2* | head -4; rm -f $2*"; }
sp "nums" x nums; sp "-l 700 nums" x nums; sp "-l 700 nums part." part. nums; sp "-b 1000 bin" x bin; sp "-b 1k bin pp" pp bin; sp "-b 1K -d bin pp" pp bin
sp "-n 3 bin cc" cc bin; sp "-n 7 nums cc" cc nums; sp "-a 3 -l 1000 nums" x nums; sp "-d -a 1 -l 1000 nums qq" qq nums; sp "-l 1 a" x a
sp "--lines=1000 --numeric-suffixes --additional-suffix=.txt nums zz" zz nums; sp "-b 5000 bin" x bin; sp "-l 1000 < nums" x nums; sp "-b 100 empty" x empty
c split "-a 1 -l 10 nums 2>&1 | head -0; ls | wc -l; rm -f x?"; c split "nothing-here"; c split "-l 0 a"; c split "--bogus a"
done_group split
if [ -e ref/column ]; then
    for o in "-t" "-t -s:" "-t -o ' | '" "-c 40" "-c 80" "-c 20" "-t -s '	'"; do for f in tab a nums "a tab" empty "< tab"; do c column "$o $f"; done; done
    printf 'a:b:c\n1::3\nlong cell:x:y\n' > t/colon; c column "-t -s: colon"; c column "-t -s: -o, colon"; c column "nothing-here"
    done_group column
fi
V=present c printenv "V"; c printenv "NOTHING_OF_THE_KIND"; V=1 W=2 c printenv "V W"; c printenv "| grep -c ."; c printenv "V NOTHING"
c yes "| head -3"; c yes "a b | head -2"; c yes "'' | head -2 | od -c"
done_group printenv-yes
if [ -e ref/tree ]; then
    mkdir -p t/tr/a/b/c t/tr/.hid t/tr/e; echo 1 > t/tr/a/f; echo 2 > t/tr/a/b/g; ln -s a/f t/tr/link; echo 3 > t/tr/.hid/h; echo 4 > t/tr/z
    for o in "" -a -d "-L 1" "-L 2" "-a -L 2" "-d -L 1" "--charset=ascii" "-a --charset=ascii"; do c tree "$o tr"; c tree "$o tr/a tr/e"; done
    (cd t/tr && true); c tree "nothing-here | head -1"
    done_group tree
fi

# ---- ls
rm -rf t; mkdir -p t/tree/sub/deep t/tree/.hidden t/tree/empty "t/tree/with space"
(cd t/tree && echo a > a.txt && seq 1 3000 > big.log && echo x > .dot && echo y > sub/y.c && echo z > sub/deep/z && printf '#!/bin/sh\n' > run.sh &&
    chmod 755 run.sh && ln -s a.txt link && ln -s sub dlink && ln -s nowhere dangling && $B/mkfifo pipe && echo q > "with space/in side" &&
    echo n > "it's" && echo n > 'do"uble' && echo t > file10 && echo t > file9 && echo t > file2.tar.gz && echo t > Makefile && chmod 600 a.txt &&
    chmod 4755 file9 && chmod 1777 empty && head -c 1500000 /dev/zero > huge.bin && head -c 2048 /dev/zero > two.k &&
    $R/touch -d '2026-11-30 10:00' a.txt sub && $R/touch -d '2020-01-02 03:04:05' big.log file9 && $R/touch -d '2026-06-15 12:00' run.sh file10 &&
    $R/touch -h -d '2026-10-10 10:10' link dlink dangling && $R/touch -d '2026-11-01 00:00' sub/y.c sub/deep sub/deep/z . .hidden empty "with space" &&
    $R/touch -d '2026-11-02 00:00' Makefile file2.tar.gz pipe "it's" 'do"uble' huge.bin two.k .dot "with space/in side")
COLUMNS=80; export COLUMNS; unset LS_COLORS QUOTING_STYLE TIME_STYLE LS_BLOCK_SIZE BLOCK_SIZE
for o in "" -l -la -lA -a -A -1 -1a -lh -lS -lt -ltr -lrS -lX -lv -t -S -r -F -lF -p -i -li -s -ls -lsh -n -g -o -G -lG -d -ld -R -lR -aR -m -C -x "-C -w 40" "-x -w 40" \
    "-C -w 120" "-m -w 30" "-w 1" -Q -lQ -N -b -q -L -lL -H -lH -c -lc -u -lu -U1 --color=always "-l --color=always" "--color=always -F" "-C --color=always" \
    --group-directories-first "-l --group-directories-first" "-l --time-style=long-iso" "-l --time-style=full-iso" "-l --time-style=iso" \
    "-l --time-style=+%Y%m%d" --full-time "-lh --si" "-1 -F" "-CF" "-ARF" "-ltc" "-lXr" "-1S" "-sS" "-shS" "-sC" "-iC" "--quoting-style=shell" "-1 --quoting-style=shell" \
    "-l --quoting-style=shell" "-C --quoting-style=shell" "--quoting-style=c" "-lk" "-lah --color=never" "--sort=size -1" "--sort=time -1" "--format=long" "--almost-all" \
    "--reverse --sort=extension -1" "-f" "-1v" "-lU"; do
    c ls "$o tree | grep -v '^total \| \\.\\.$'"; c ls "$o tree/a.txt tree/sub tree/link tree/big.log"; c ls "$o tree/dlink"; c ls "$o tree/sub/y.c tree/file9"
    c ls "$o tree tree/sub"; c ls "$o tree/nothing-here tree/a.txt"
done
(cd t/tree && true); c ls "tree/empty"; c ls "-l tree/empty"; c ls "-a tree/empty"; c ls "-d tree/empty tree/sub"; c ls "-ld tree/dangling tree/link"
c ls "-l tree/dangling"; c ls "tree/dangling"; c ls "-L tree/dangling"; c ls "nothing-here"; c ls "-l nothing-here tree/nothing"; c ls "--bogus-option tree"
c ls "-J tree"; c ls "-l tree/pipe"; c ls "-lL tree/dlink"; c ls "-l tree/dlink/"; c ls "-1 tree/with\\ space"; c ls "-l /dev/null /dev/zero | cut -c1-10"
c ls "-l --color=always tree/dangling tree/link tree/dlink"; LS_COLORS='di=01;35:*.log=31:ex=32:ln=target:or=31;01' c ls "--color=always tree | cat -v"
LS_COLORS='*.c=33:*.gz=01;31:fi=0' c ls "-l --color=always tree/sub tree/file2.tar.gz | cat -v"; c ls "-1 -- -l 2>&1 | wc -l"; c ls "-lh tree/huge.bin tree/two.k tree/big.log"
c ls "-sh tree/huge.bin tree/two.k"; c ls "-s tree"; c ls "-lhS tree | grep -v '^total'"; c ls "-R tree/sub"; c ls "-lR tree/sub tree/empty"; c ls "-1R"
c ls "-d ."; c ls "-d tree/*/"; c ls "tree/*.txt tree/sub"; c ls "-lad tree/.hidden tree/.dot"
done_group ls

# ---- cat, head, tail, basename, dirname, seq, readlink, realpath, stat
rm -rf t; mkdir -p t/d/sub
(cd t && seq 1 30 > n && printf 'a\n\n\n\nb\tc\n\001\177\200\377x\n\n' > odd && printf 'no newline' > nonl && : > empty && seq 1 5 > five &&
    ln -s n ln && ln -s nowhere dangling && ln -s d dl && ln -s ../n d/up && echo x > d/sub/x && $R/touch -d '2026-11-30 10:00:00.123456789' n d &&
    chmod 640 five && $B/mkfifo pipe)
for o in "" -n -b -s -E -T -v -A -e -t "-n -s" "-b -E" -ns --number --show-all -u; do
    c cat "$o odd"; c cat "$o n nonl odd"; c cat "$o empty nonl nonl"; c cat "$o < odd"; c cat "$o - five < nonl"
done
c cat "nothing n"; c cat "d"; c cat "-Z n"; c cat "--bogus n"; c cat "-- -n n 2>&1 | wc -l"; c cat "n five | wc -c"
done_group cat
for o in "" "-n 3" -n3 "-3" "-n 0" "-n 100" "-n -3" "-n -0" "-n -100" "-c 7" -c7 "-c -7" "-c 0" "-c -1000" "-c 1k" "-n 1K" "--lines=4" "--bytes=5" "--lines=-28" \
    "-q" "-v" "-q -n 2" "-v -n 2" "-n +3" "-c 2b"; do
    c head "$o n"; c head "$o n five nonl"; c head "$o < n"; c head "$o nonl empty"; c head "$o nothing five"; c head "$o odd | od -c"
done
c head "-n"; c head "-n x n"; c head "-z n | wc -c"; c head "--bogus n"; c head "-n 2 - five < n"; c head "d"
[ "$( (head -n 2 > /dev/null; cat) < t/n | head -1)" = 3 ] && ok head-leaves-the-rest || bad head-leaves-the-rest
done_group head
for o in "" "-n 3" -n3 "-3" "-n 0" "-n 100" "-n +3" "-n +0" "-n +1" "-n +100" "+28" "-c 7" -c7 "-c +7" "-c 0" "-c +0" "-c +1000" "-c 1k" "--lines=4" "--bytes=5" \
    "--lines=+28" -q -v "-q -n 2" "-v -n 2" "-c 2b" "-n 1"; do
    c tail "$o n"; c tail "$o n five nonl"; c tail "$o < n"; c tail "$o nonl empty"; c tail "$o nothing five"; c tail "$o odd | od -c"; c cat "n | tail $o"
    c cat "odd nonl | tail $o | od -c"
done
c tail "-n"; c tail "-n x n"; c tail "--bogus n"; c tail "-n 2 - five < n"; c tail "d"; c seq "100000 | tail -n 3"; c seq "100000 | tail -c 12"
c seq "200000 > big; tail -n 5 big; tail -n +199998 big; tail -c 9 big; tail -n 150000 big | head -2"
done_group tail
for a in /a/b/c a /a/b/ / // "" . .. a/b.c "a/b.c .c" "a/b.c c" "a/.c .c" "-s .c a/b.c" "-a a/b c/d" "-a -s .c a/b.c d/e.c f" "--suffix=.c x.c y.c" "-z a/b" \
    "a b c" "-- -a" "a//b//" "///a" "-s" "-q a"; do
    c basename "$a"; c dirname "$a"
done
c basename; c dirname; c dirname "a/b c/d/e /x"; c dirname "-z a/b | od -c"; c basename "-az a/b c | od -c"
done_group basename-dirname
for a in 5 "2 5" "1 2 9" "5 1" "5 -1 1" "-3 3" "-w 8 11" "-w -5 5" "-w 1 100" "-s , 5" "-s, 1 3" "-s ' ' 3" "0.5 0.5 2" "1 0.1 1.5" "0 0.25 1" "-w 0.5 0.5 10" \
    "-f %03g 3" "-f '%.2f' 1 0.5 2" "-f 'a%gb' 2" "1.0 3" "1 3.5" "0.1 0.1 1" "3 1" "1 0 3" "0" "-1" "1 -1 -3" "10 -3 1" "-f %x 3" "-f %d 3" "-f '%g%g' 3" "a" "1 2 3 4" \
    "" "-s : -w 9 11" "1e2 1e2 3e2" "2 2 9" "1 1000000 | tail -1" "-w 1 0.5 3" "--separator=- 3" "--equal-width 9 10" "--format=%05.1f 2" "1.50 2" "-s '' 3" "0x10" \
    "1 .5 2" "-.5 .5 .5" "9007199254740990 9007199254740993" "5 5" "-- -2 0"; do
    c seq "$a"
done
done_group seq
for o in "" -f -e -m -n "-f -n" -z -v -q "-e -v" "-m -v"; do
    for a in ln dangling dl d/up n nothing d/sub/../up "ln dl" d/nothing/x "" dl/sub/x n/ dl/ "d/up/" /; do c readlink "$o $a | od -c"; done
done
for o in "" -e -m -s -q -z "--relative-to=d" "--relative-to=." "--relative-to=/usr" "--relative-to=d/sub" "--relative-base=d" "--relative-base=/nowhere" \
    "-m --relative-to=x/y" "--relative-to=d --relative-base=." "-s --relative-to=d"; do
    for a in ln dangling dl d/up n nothing d/sub/../up "ln dl" d/nothing/x "" dl/sub/x n/ dl/ . .. / //usr/../etc d/sub d ../t/n "dl/../n"; do
        c realpath "$o $a | od -c | sed 's/  */ /g'"
    done
done
c realpath; c readlink; c realpath "--bogus n"; c realpath "-m a/../../b/./c//d/"
done_group readlink-realpath
for f in '%n' '%s' '%a' '%A' '%F' '%h' '%u %g' '%U %G' '%y' '%Y' '%f' '%b %B %o' '%N' '%d:%D' '%Hd %Ld' '%t %T' '%r %Hr %Lr' '[%10s]' '[%-10s]' '[%010s]' '[%5a]' \
    '[%-12U]' '[%12n]' '%%' 'x%' 'a\nb' '%i' '%.3y' '%q' '%10.10A' '%04a'; do
    c stat "-c '$f' n five d ln empty pipe /dev/null | sed 's/[0-9]* [0-9]* [0-9]*$//'"; c stat "-L -c '$f' ln dl"; c stat "--format='$f' dangling nothing"
    c stat "--printf='$f\\n' n d"
done
c stat "n | grep -v 'Access: 2\|Change\|Birth'"; c stat "d ln dangling | grep -v 'Access: 2\|Change\|Birth\|Modify'"; c stat "/dev/null /dev/sda 2>&1 | grep -v 'Access: 2\|Change\|Birth\|Modify'"
c stat "-L ln dl | grep -v 'Access: 2\|Change\|Birth'"; c stat "-t n five | cut -d' ' -f1-11,13"; c stat "-L -t dl | cut -d' ' -f1-3,5-10"; c stat "nothing"; c stat; c stat "-c"
c stat "-f -c '%T %s %S %l' . /proc /dev/shm"; c stat "-f / | cut -c1-20 | head -3"; c stat "-f -t / | wc -w"; c stat "-f nothing"; c stat "-f -c '%t %n' /proc /sys"
c stat "--printf='%n\\t%s\\n' n five"; c stat "--printf='%s' n | od -c"; c stat "-c '%m' /proc/self /dev/null ."; c stat "-c %w n | wc -c"; c stat "--bogus n"; c stat "-x n"
c stat "-c '%x' n | wc -w"; c stat "-c '%z' n | wc -w"; c stat "-c '%X %Z' n | wc -w"; c stat "pipe | sed -n 2p"; c stat "-Lc %F ln"; c stat "-tL ln | wc -w"
done_group stat


exit 0
