# sync.sh: mbox's msync and scp. msync between two directories of this machine (the two sides are two processes that
# talk as they would between machines) and, when Dropbear is built (rootfs/mkssh.sh), through its client and a server of
# ours on the loopback, both ways. scp through the same server: with our scp on the far side, with this machine's
# OpenSSH scp on the far side, and with OpenSSH's scp as the near side and ours as the far one.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
W=$(pwd)
mkdir home; HOME=$W/home; export HOME
PATH=$B; export PATH

# ---- a tree: files, an empty one, links (one to nowhere), empty directories, names with spaces and worse, a file
# of 4.5 GB that is nearly all hole
mkdir -p src/sub/deep src/empty "src/with space" src/e2/e3
seq 1 20000 > src/nums; echo small > src/sub/small; : > src/sub/zero; head -c 300000 /dev/urandom > src/sub/deep/noise
echo x > "src/with space/a b"; echo y > "src/with space/-dash"; echo z > 'src/q"uo'"'"'te$'; echo u > src/üñí-ç; echo n > 'src/new
line'
ln -s sub/small src/link; ln -s ../nowhere src/sub/dangling
chmod 750 src/sub; chmod 600 src/sub/small; chmod 755 src/nums
mkdir bsrc; truncate -s 4500000000 bsrc/big; echo end >> bsrc/big   # (apart from the tree: it is compared once)
touch -t 200102030405.06 src/sub/small src/empty
same() {   # same NAME DIR: DIR is src: contents, links, modes, times
    if diff -r src $2 > diff.out 2>&1 && [ "$(readlink $2/link) $(readlink $2/sub/dangling)" = "sub/small ../nowhere" ] &&
        [ -d $2/empty ] && [ -d $2/e2/e3 ] &&
        [ "$(stat -c %a $2/sub) $(stat -c %a $2/sub/small) $(stat -c %a $2/nums)" = "750 600 755" ] &&
        [ "$(stat -c %Y $2/sub/small) $(stat -c %Y $2/empty) $(stat -c %Y $2/nums)" = "$(stat -c %Y src/sub/small) $(stat -c %Y src/empty) $(stat -c %Y src/nums)" ]; then
        ok $1
    else bad $1; head -3 diff.out; fi
}
msync -a src/ d1 > out 2> err && same msync-copy d1
msync -a bsrc/ b1 2> err && cmp -s bsrc/big b1/big && is msync-big "$(stat -c %s b1/big) $([ $(du -k b1/big | cut -f1) -lt 100000 ] && echo holes)" "4500000004 holes" || { bad msync-big; head -3 err; }
is msync-again "$(msync -av src/ d1 2>&1 | grep -v '^0 files')" ""
echo changed >> src/nums; echo new > src/sub/new; rm src/sub/zero; chmod 700 src/sub/deep/noise
is msync-dry-run "$(msync -avn --delete src/ d1 | sort | tr '\n' ' ')" "(not done: -n) 0 files, 0 bytes deleting sub/zero nums sub/new "
[ -f d1/sub/zero ] && [ ! -e d1/sub/new ] && ok msync-dry-run-left-alone || bad msync-dry-run-left-alone
is msync-changed "$(msync -av src/ d1 | sort | tr '\n' ' ')" "2 files, $(($(wc -c < src/nums) + 4)) bytes nums sub/new "
[ -f d1/sub/zero ] && is msync-perms-of-unchanged "$(stat -c %a d1/sub/deep/noise)" 700
is msync-delete "$(msync -av --delete src/ d1 | head -1)" "deleting sub/zero"
same msync-after-delete d1
# without the slash the directory itself goes; several sources; one file to a new name; a link named is followed
mkdir d2 && msync -a src/sub src/nums d2 && diff -r src/sub d2/sub > /dev/null && cmp -s src/nums d2/nums && ok msync-no-slash || bad msync-no-slash
msync -t src/nums d3name && cmp -s src/nums d3name && is msync-file-to-name "$(stat -c %Y d3name)" "$(stat -c %Y src/nums)"
msync src/link d2/ && [ ! -L d2/link ] && is msync-link-followed "$(cat d2/link)" small
msync -r src/sub d4 2> err; [ ! -e d4/sub/dangling ] && [ -f d4/sub/small ] && ok msync-no-links-without-l || bad msync-no-links-without-l
# what is in the way: a file where a directory comes, a directory where a file comes
mkdir -p d5/sub/small d5/e2 && echo f > d5/empty && rm -rf d5/e2 && echo f > d5/e2
msync -a --delete src/ d5 > out 2> err && same msync-in-the-way d5
is msync-no-temporaries "$(find d1 d5 -name '.msync.*' | wc -l | tr -d ' ')" 0
msync -a nothing-here d6 2> err; is msync-missing-source "$? $(grep -c 'nothing-here' err)" "1 1"

# ---- a transfer that is cut off, and taken up again. The "ssh" here runs the far side on this machine and lets only
# so many bytes of its answer through; `wire` is what did come through.
cat > cutssh <<XEOF
#!$B/sh
shift
$B/sh -c "\$*" | head -c \${CUT:-999999999} | tee $W/wire
XEOF
chmod 755 cutssh
C="-e $W/cutssh --msync-path=$B/msync"
mkdir psrc; head -c 20000000 /dev/urandom > psrc/big; seq 1 400000 > psrc/text; echo tiny > psrc/tiny
CUT=6000000 msync -a $C x:$W/psrc/ p1 2> err; is partial-cut-fails "$? $([ -e p1/big ] && echo there)" "2 "
is partial-kept "$([ $(stat -c %s p1/.msync.big.part) -gt 4000000 ] && echo kept)" kept
out=$(msync -av $C x:$W/psrc/ p1 2>&1); cmp -s psrc/big p1/big && cmp -s psrc/text p1/text && ok partial-resumed || { bad partial-resumed; echo "$out" | head -3; }
is partial-sent-the-rest "$([ $(wc -c < wire) -lt 19000000 ] && echo less)" less
is partial-none-left "$(find p1 -name '.msync.*' | wc -l | tr -d ' ')" 0
# the source changed where the kept part was: all of it again
CUT=6000000 msync -a $C x:$W/psrc/ p2 2> err; printf X | dd of=psrc/big bs=1 seek=100 conv=notrunc 2> /dev/null
msync -a $C x:$W/psrc/ p2 2> err && cmp -s psrc/big p2/big && is partial-changed-source "$([ $(wc -c < wire) -gt 20000000 ] && echo whole)" whole
# the source became shorter than what was kept
CUT=6000000 msync -a $C x:$W/psrc/ p3 2> err; head -c 1000 psrc/text > short; mkdir p3src; cp short p3src/big
msync -a $C x:$W/p3src/ p3 2> err; cmp -s short p3/big && ok partial-shorter-source || bad partial-shorter-source
# --delete leaves what is kept of a file that is to come; --no-partial keeps nothing
CUT=6000000 msync -a $C x:$W/psrc/ p4 2> err; msync -a --delete $C x:$W/psrc/ p4 2> err; cmp -s psrc/big p4/big && is partial-with-delete "$([ $(wc -c < wire) -lt 19000000 ] && echo less)" less
CUT=6000000 msync -a --no-partial $C x:$W/psrc/ p5 2> err; is no-partial "$? $(find p5 -name '.msync.*' | wc -l | tr -d ' ')" "2 0"
# pushed (the far side receives and is cut off when this side goes away)
( msync -a --msync-path=$B/msync -e "$W/cutssh" psrc/ x:$W/p6 2> err & p=$!; sleep 1; kill $p ) 2> /dev/null; wait
msync -a $C psrc/ x:$W/p6 2> err && cmp -s psrc/big p6/big && cmp -s psrc/text p6/text && ok partial-push || bad partial-push

# ---- -z: the same files, less on the wire for what compresses; cut off and taken up as well
msync -az $C x:$W/psrc/ z1 2> err && cmp -s psrc/big z1/big && cmp -s psrc/text z1/text && cmp -s psrc/tiny z1/tiny && ok z-pull || { bad z-pull; head -3 err; }
is z-less-on-the-wire "$([ $(wc -c < wire) -lt 21500000 ] && echo less)" less
mkdir zsrc; seq 1 2000000 > zsrc/text; cp psrc/tiny zsrc/; gzip -c zsrc/text > zsrc/packed.gz
msync -az $C zsrc/ x:$W/z2 2> err && diff -r zsrc z2 > /dev/null && ok z-push || { bad z-push; head -3 err; }
msync -az $C x:$W/zsrc/ z3 2> err; n=$(wc -c < wire); is z-text-shrinks "$([ $n -lt $(($(wc -c < zsrc/text) / 2 + $(wc -c < zsrc/packed.gz))) ] && echo shrinks)" shrinks
msync -az zsrc/ z4 && diff -r zsrc z4 > /dev/null && ok z-local || bad z-local
CUT=2500000 msync -az $C x:$W/zsrc/ z5 2> err; s1=$?; msync -az $C x:$W/zsrc/ z5 2> err; diff -r zsrc z5 > /dev/null && is z-cut-and-resumed $s1 2
truncate -s 300000000 zsrc/sparse; msync -az zsrc/ z6 && cmp -s zsrc/sparse z6/sparse && ok z-zeros || bad z-zeros; rm zsrc/sparse

# ---- --exclude / --include
mkdir -p xs/keep xs/build/obj xs/sub/build xs/logs; for f in a.c a.o keep/b.c keep/b.o build/obj/c.o sub/build/d sub/e.txt logs/x.log logs/keep.log top.log; do echo $f > xs/$f; done
ls_of() { (cd $1 && find . -type f | sort | tr '\n' ' '); }
msync -a --exclude='*.o' xs/ x1; is exclude-name "$(ls_of x1)" "./a.c ./keep/b.c ./logs/keep.log ./logs/x.log ./sub/build/d ./sub/e.txt ./top.log "
msync -a --exclude=build/ xs/ x2; is exclude-directory "$(ls_of x2)" "./a.c ./a.o ./keep/b.c ./keep/b.o ./logs/keep.log ./logs/x.log ./sub/e.txt ./top.log "
msync -a --exclude=/build xs/ x3; is exclude-anchored "$(ls_of x3)" "./a.c ./a.o ./keep/b.c ./keep/b.o ./logs/keep.log ./logs/x.log ./sub/build/d ./sub/e.txt ./top.log "
msync -a --include=keep.log --exclude='*.log' --exclude '*.o' --exclude build xs/ x4; is include-first "$(ls_of x4)" "./a.c ./keep/b.c ./logs/keep.log ./sub/e.txt "
msync -a --exclude=sub/build xs/ x5; is exclude-path "$(ls_of x5)" "./a.c ./a.o ./build/obj/c.o ./keep/b.c ./keep/b.o ./logs/keep.log ./logs/x.log ./sub/e.txt ./top.log "
printf '# comment\n*.o\n+ keep.log\n- *.log\n' > rules; msync -a --exclude-from=rules xs/ x6; is exclude-from "$(ls_of x6)" "./a.c ./keep/b.c ./logs/keep.log ./sub/build/d ./sub/e.txt "
msync -a $C --exclude='*.o' x:$W/xs/ x7 2> err; is exclude-far-sender "$(ls_of x7)" "$(ls_of x1)"
# what is excluded is not deleted either; what is not, is
msync -a xs/ x8; echo mine > x8/mine.o; echo stray > x8/stray; msync -a --delete --exclude='*.o' xs/ x8
is exclude-and-delete "$([ -f x8/mine.o ] && echo kept) $([ -e x8/stray ] || echo gone)" "kept gone"

# ---- --progress: a line for each file on standard error
msync -a --progress psrc/ g1 2> err; is progress "$(grep -c '100%' err) $(grep -c '^big  ' err)" "3 1"
msync -aP -v psrc/ g2 > out 2> err; is progress-P "$(grep -c '100%' err) $(tail -1 out | cut -d, -f1)" "3 3 files"

# ---- through ssh
. $S/sshd.inc
if sshd_start 28622; then
    R="ssh -y -p $SSHD_PORT"
    H=$me@127.0.0.1
    # (the far side's shell is the user's own and has its own PATH: our programs are named to it)
    M="--msync-path=$B/msync"
    msync -a $M -e "$R" src/ $H:$W/r1 2> err && same msync-ssh-push r1 || { bad msync-ssh-push; head -3 err sshd.log; }
    msync -a $M -e "$R" $H:$W/r1/ r2 2> err && same msync-ssh-pull r2 || { bad msync-ssh-pull; head -3 err; }
    msync -a $M -e "$R" bsrc/ $H:$W/rb 2> err && is msync-ssh-big "$(stat -c %s rb/big) $(tail -c 4 rb/big) $([ $(du -k rb/big | cut -f1) -lt 100000 ] && echo holes)" "4500000004 end holes" || { bad msync-ssh-big; head -3 err; }
    echo more >> src/nums; rm src/sub/new; mkdir src/newdir; echo q > src/newdir/q
    is msync-ssh-push-changes "$(msync -av --delete $M -e "$R" src/ $H:$W/r1 2>&1 | sort | sed 's/, [0-9]* bytes//' | tr '\n' ' ')" "2 files deleting sub/new newdir/q nums "
    same msync-ssh-push-again r1
    is msync-ssh-pull-changes "$(msync -av --delete $M -e "$R" $H:$W/r1/ r2 2>&1 | sort | sed 's/, [0-9]* bytes//' | tr '\n' ' ')" "2 files deleting sub/new newdir/ newdir/q nums "
    same msync-ssh-pull-again r2
    MSYNC_RSH="$R" msync -a $M "$H:$W/src/with space" "$H:$W/src/sub" r3 2> err && [ -f "r3/with space/a b" ] && [ -f r3/sub/small ] && ok msync-ssh-two-sources || bad msync-ssh-two-sources
    msync -a -e "$R" --msync-path=/nowhere/msync src/ $H:$W/r4 2> err; is msync-ssh-no-far-side "$([ $? != 0 ] && echo refused) $(grep -c 'did not start msync' err)" "refused 1"

    # scp. The far side's scp is chosen by the ssh command given with -S, which puts its path in the command it passes on:
    # ours first; then this machine's OpenSSH scp; then OpenSSH's scp is the near side and ours the far one
    cat > ourssh <<XEOF
#!$B/sh
n=\$#; i=1
for a; do
    if [ \$i -eq \$n ]; then a=\$(printf '%s' "\$a" | sed 's|^scp |$B/scp |'); fi
    set -- "\$@" "\$a"; i=\$((i + 1))
done
shift \$n
exec $W/sshbin/ssh -y -p $SSHD_PORT "\$@"
XEOF
    sed "s|$B/scp |/usr/bin/scp |" ourssh > farssh
    chmod 755 ourssh farssh
    P="-S $W/ourssh"
    cp -R src/sub stree; rm stree/dangling   # (scp follows links, and one that leads nowhere is an error to it)
    touch -t 200102030405.06 stree/small
    mkdir s1 s2 s3
    scp -q $P src/nums $H:$W/s1/ 2> err && cmp -s src/nums s1/nums && ok scp-up || { bad scp-up; head -3 err; }
    scp -q $P src/nums $H:$W/s1/renamed 2> err && cmp -s src/nums s1/renamed && ok scp-up-name || bad scp-up-name
    scp -q $P $H:$W/src/sub/deep/noise s2/ 2> err && cmp -s src/sub/deep/noise s2/noise && ok scp-down || { bad scp-down; head -3 err; }
    scp -q $P $H:$W/src/nums s2/renamed 2> err && cmp -s src/nums s2/renamed && ok scp-down-name || bad scp-down-name
    scp -q -r -p $P stree "src/with space" $H:$W/s3 2> err && diff -r stree s3/stree > /dev/null 2>&1 && [ -f "s3/with space/a b" ] &&
        is scp-up-tree "$(stat -c '%a %Y' s3/stree/small)" "600 $(stat -c %Y stree/small)" || { bad scp-up-tree; head -3 err; }
    mkdir s4 && scp -q -r -p $P "$H:$W/stree" s4 2> err && diff -r stree s4/stree > /dev/null 2>&1 &&
        is scp-down-tree "$(stat -c '%a %Y' s4/stree/small)" "600 $(stat -c %Y stree/small)" || { bad scp-down-tree; head -3 err; }
    mkdir s5 && scp -q $P "$H:$W/src/with space/a b" "$H:$W/src/q\"uo'te\$" s5 2> err && [ -f "s5/a b" ] && [ -f 's5/q"uo'"'"'te$' ] && ok scp-odd-names || { bad scp-odd-names; head -3 err; }
    # (scp sends every byte, and the cipher is not fast: past 4 GB only when asked)
    if [ "$BIG" = 1 ]; then
        scp -q $P bsrc/big $H:$W/s1/big 2> err && is scp-big "$(stat -c %s s1/big) $(tail -c 4 s1/big)" "4500000004 end" || { bad scp-big; head -3 err; }
    fi
    scp -q $P $H:$W/src/nothing s2/ 2> err; is scp-missing "$? $([ -s err ] && echo said)" "1 said"
    scp -q $P src/sub $H:$W/s1/ 2> err; is scp-directory-without-r $? 1
    # the far side is this machine's OpenSSH scp, and then the near side is
    if [ -x /usr/bin/scp ] && /usr/bin/scp -O 2>&1 | grep -q usage; then
        cat > nearssh <<XEOF
#!$B/sh
# ssh for OpenSSH's scp -S: what Dropbear's client does not take is left out; the far side's "scp" is ours
opts=
while [ \$# -gt 2 ]; do
    case \$1 in
    -p|-l|-i) opts="\$opts \$1 \$2"; shift 2;;
    *) shift;;
    esac
done
exec $W/sshbin/ssh -y \$opts \$1 "\$(printf '%s' "\$2" | sed 's|^scp |$B/scp |')"
XEOF
        chmod 755 nearssh
        mkdir o1 o2 o3 o4
        scp -q -S $W/farssh -r -p stree src/nums $H:$W/o1 2> err && diff -r stree o1/stree > /dev/null 2>&1 && cmp -s src/nums o1/nums &&
            is scp-to-openssh "$(stat -c '%a %Y' o1/stree/small)" "600 $(stat -c %Y stree/small)" || { bad scp-to-openssh; head -3 err; }
        scp -q -S $W/farssh -r -p $H:$W/stree o2 2> err && diff -r stree o2/stree > /dev/null 2>&1 &&
            is scp-from-openssh "$(stat -c '%a %Y' o2/stree/small)" "600 $(stat -c %Y stree/small)" || { bad scp-from-openssh; head -3 err; }
        /usr/bin/scp -O -q -S $W/nearssh -P $SSHD_PORT -r -p stree src/nums $H:$W/o3 2> err && diff -r stree o3/stree > /dev/null 2>&1 && cmp -s src/nums o3/nums &&
            is scp-openssh-to-ours "$(stat -c '%a %Y' o3/stree/small)" "600 $(stat -c %Y stree/small)" || { bad scp-openssh-to-ours; head -3 err; }
        /usr/bin/scp -O -q -S $W/nearssh -P $SSHD_PORT -r -p $H:$W/stree o4 2> err && diff -r stree o4/stree > /dev/null 2>&1 &&
            is scp-openssh-from-ours "$(stat -c '%a %Y' o4/stree/small)" "600 $(stat -c %Y stree/small)" || { bad scp-openssh-from-ours; head -3 err; }
    else
        echo "skip: scp against OpenSSH (no /usr/bin/scp with -O)"
    fi
    # a server with no scp program (one that offers sftp alone answers like this: nothing, and a status)
    printf '#!%s/sh\necho "sh: scp: not found" >&2\nexit 127\n' $B > noscp; chmod 755 noscp
    scp -q -S $W/noscp src/nums $H:$W/s1/x 2> err; is scp-no-far-side "$? $(grep -c 'only sftp' err)" "1 1"
    scp -q -S $W/noscp $H:$W/src/nums s2/x 2> err; is scp-no-far-side-down "$? $(grep -c 'only sftp' err)" "1 1"
    sshd_stop
fi
exit 0
