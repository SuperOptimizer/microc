# gnufind.sh: as gnu.sh, for find: beside this machine's GNU find, the
# command lines people type. `c TOOL 'ARGS'` runs both in the directory t; what goes to standard error is compared only
# as "something or nothing". Without GNU coreutils: skipped.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir ref
# (GNU's tools are gnuNAME on a machine whose NAME is another implementation)
for t in date touch find; do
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
# ---- find (ours lists a directory in the order of the names; GNU's in the order of the disk: both sides are sorted, but for -depth and -prune cases
# whose order is the point and which have one child a directory)
rm -rf t; mkdir -p t/d/sub/deep t/e t/d/.hid
(cd t && echo a > a && echo bb > b.c && seq 1 3000 > big.log && : > empty && echo x > d/x.c && echo y > d/sub/y.txt && echo z > d/sub/deep/z && ln -s a la &&
    ln -s d ld && ln -s nowhere dang && ln a hard && chmod 640 b.c && chmod 755 d/x.c && chmod 4711 d/sub/y.txt && $B/mkfifo d/pipe && echo h > d/.hid/h &&
    $R/touch -d '2026-11-30 10:00:00' a b.c d/x.c && $R/touch -d '2020-01-02 03:04:05' big.log d/sub && $R/touch -d '2026-06-15 12:00' empty e d/sub/deep/z &&
    $R/touch -h -d '2026-10-10 10:10' la ld dang && $R/touch -d "5 minutes ago" d/sub/y.txt && $R/touch -d '2026-11-01' d d/sub/deep d/.hid d/.hid/h d/pipe .)
for a in "" "." "d" "d e" "d/" "nothing" "a nothing d/x.c" "-name '*.c'" "-iname 'B.C'" "-name d" "-path './d/*'" "-ipath './D/S*'" "-type f" "-type d" "-type l" \
    "-type p" "-type f,l" "-xtype f" "-xtype d" "-xtype l" "-L -type l" "-L . -name '*.c'" "-H ld -name '*.c'" "ld -name '*.c'" "ld/ -name '*.c'" "-maxdepth 1" \
    "-maxdepth 0" "-mindepth 2" "-mindepth 1 -maxdepth 2 -type d" "-newer big.log -type f" "! -newer a -type f" "-newermt '2026-07-01' -type f" \
    "-newermt '2026-11-30 10:00:00' -type f" "! -newermt 2026-01-01" "-newermm a" "-mtime +100" "-mtime -100 -type f" "-mtime 0" "-mtime +1000 -o -name a" \
    "-mmin -10" "-mmin +10 -type f" "-mmin -3" "-mmin 5" "-size +1k" "-size -1k -type f" "-size 0" "-size 1" "-size +10c -type f" "-size -3c -type f" "-size 2c" \
    "-size +0 -type f" "-size 14k" "-size -1M -type f" "-size 1M" "-empty" "-empty -type d" "-perm 640" "-perm -u+x -type f" "-perm /111 -type f" "-perm -4000" \
    "-perm /u+s,g+s" "-perm -644 -type f" "-perm 0755" "-perm -g+w,o+r -type f" "-perm u=rw,g=r" "-user \$(id -un) -name a" "-user 0" "-uid \$(id -u) -name a" \
    "-group \$(id -gn) -name a" "-gid 0" "-nouser" "-nogroup" "-user nosuchuserhere" "-samefile a" "-samefile nothing" "-links 2" "-links +1 -type f" "-inum 1" \
    "-readable -name a" "-executable -type f" "-writable -name '*.c'" "-lname a" "-lname 'no*'" "-ilname 'A'" "-regex '.*/[ab].*'" "-regex '.*\\.\\(c\\|txt\\)'" \
    "-regextype posix-extended -regex '.*\\.(c|txt)'" "-iregex '.*/B\\.C'" "-name '*.c' -o -name '*.txt'" "\\( -name '*.c' -o -name '*.txt' \\) -type f" \
    "-name '*.c' -a -perm -100" "-not -name '*.c' -type f" "! \\( -type d -o -type l \\)" "-type f -name 'a' -print -o -name b.c" "-name d -prune -o -print" \
    "-path ./d -prune -o -type f -print" "-name sub -prune" "-type d -name '.*' -prune -o -type f -print" "-name a -print -print" "-name a -print0 | od -c" \
    "-true -name a" "-false" "-name a -o -false" "-depth -name deep" "d/sub -depth" "d/sub/deep" "d/sub/deep -depth" "-name a -quit" "-print -quit" "-type f -printf '%f\\n'" \
    "-printf '%p %s %m %y\\n'" "-printf '%P|%h|%f|%H\\n'" "d/ -printf '%P|%h|%f|%H\\n'" "-printf '%d %n %u %g %U %G\\n' | sed 's/^\\(0 \\)[0-9]*/\\1N/'" "-printf '%M %l %Y\\n'" \
    "-type f -printf '%TY-%Tm-%Td %TH:%TM:%TS %p\\n'" "-name a -printf '%T@ %T+ %Tc\\n'" "-name a -printf '%t|%TT|%TF|%Tb %Te %Ta|%Tj\\n'" "-name a -printf '[%10f] [%-10f] [%5s]\\n'" \
    "-name a -printf '%%|%z|\\101\\t|\\\\\\n'" "-name a -printf 'no newline'" "-name a -printf 'x\\cy'" "-name '*.c' -printf '%k %b %i\\n' | sed 's/[0-9]*\$/I/'" \
    "-type f -exec echo got {} \;" "-type f -exec echo got {} +" "-name '*.c' -exec sh -c 'echo \$1 \$1' x {} \;" "-name a -exec false \; -print" "-name a -exec true \; -print" \
    "-name '*.c' -exec echo {}.bak pre-{} \;" "-type f -name '*.c' -execdir echo in {} \;" "-name y.txt -execdir pwd \; | sed 's|.*/t/|t/|'" "-exec" "-exec echo {}" \
    "-name" "-bogus" "-type" "-type q" "-size x" "a -name a b" "\\( -name a" "-name a \\)" "-maxdepth x" "-perm bogus" "-newer nothing" "-newermt bogus" \
    "-ls | sed 's/^ *[0-9]* //' | grep -v ' \\.\$'" "d/sub -ls | sed 's/^ *[0-9]* //'" "-name la -ls | sed 's/^ *[0-9]* //'" "/dev/null -ls | sed 's/^ *[0-9]* //; s/ [A-Z][a-z][a-z] .*//'" \
    "-xdev -name a" "-mount -maxdepth 1 -name a" "-daystart -mtime -1 -name y.txt" "-noleaf -name a" "-atime +100000" "-ctime -1 -name a" "-cmin -60 -name a" "-amin +0 -name nothing" \
    "-anewer big.log -name nothing" "-cnewer big.log -name a" "-newerat 2030-01-01" "-newerct 2020-01-01 -name a" "-type d -empty -o -type f -empty" "d -type f -size +0 -name '*.c' -perm -u+r -newer big.log" \
    ". . -maxdepth 0" "-name '[ab]*'" "-name '*' -maxdepth 1 -type l" "-name '.*'" "-path '*/sub/*' -name '*z*'" "-wholename './d/sub'" "d -name d" "d/ -name d" "./d/ -maxdepth 1" \
    "d//sub -maxdepth 1" "-follow -name '*.c'" "-L -maxdepth 2 -name x.c" "-L dang" "-L -name dang -type l" "dang la -maxdepth 0 -type l" "-H dang la -type f"; do
    case "$a" in *"-print -quit"*|d/sub/deep|*"od -c"*|*"no newline"*|*cy*) c find "$a";; *"{} +"*) c find "$a | tr ' ' '\\n' | sort";; *) c find "$a | sort";; esac
done
# -delete in a tree made for it, by literal path, on each side
for side in our ref; do
    rm -rf t/del; mkdir -p t/del/x/y t/del/keep; echo 1 > t/del/x/f; echo 2 > t/del/x/y/g; echo 3 > t/del/keep/k.c; : > t/del/z.tmp
    if [ $side = our ]; then F=find; else F=$R/find; fi
    (cd t && $F del -name '*.tmp' -delete; $F del/x -delete; echo "status $?"; $F del -name keep -prune -o -type f -delete 2>&1 | sed 's|^.*find: ||' | cut -c1-40; $F del nothing -name k.c -delete -print; echo "status $?"
        $R/find del | sort; $F del/keep -delete; echo "status $?"; $R/find del | sort) > $side.del 2>&1
done
sed "s|^$R/find: |find: |" ref.del > ref.del2; cmp -s our.del ref.del2 && ok find-delete || { bad find-delete; diff our.del ref.del2 | head -8; }
done_group find
exit 0
