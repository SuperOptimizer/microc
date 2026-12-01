# gnu.sh: mbox's everyday tools beside this machine's GNU ones (coreutils, diffutils): the same output and status for the
# command lines people type. `c TOOL 'ARGS'` runs both in the directory t; what goes to standard error is compared only
# as "something or nothing". Without GNU coreutils: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir ref
# (GNU's tools are gnuNAME on a machine whose NAME is another implementation)
for t in date touch cmp diff stat ls; do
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
S="; $R/stat -c '%n %x %y' a b l 2>&1; ls"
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
exit 0
