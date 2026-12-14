#!/bin/sh
# tools.sh DIR [NAME...]: test the programs for the root file system that are built apart from mbox (rootfs/mkcurl.sh, rootfs/mkgit.sh)
# and the tools of mbox that talk to other programs (archives made by this machine's tar, zstd, xz, zip; msync and scp
# through ssh), on this machine, which must be x86-64 Linux: they are static programs of our own C library and run as
# they are. Each tests/tools/NAME.sh runs in an empty directory with D (DIR), S (tests/tools), M (the mcc) set, and prints
# "ok NAME" or "FAIL NAME" lines (the shell that runs it is mbox's); a tool that is not built is skipped and said so.
#   NET=1   also the checks that need the Internet (HTTPS to public servers with the machine's certificate authorities)
D=$(cd "$1" && pwd) || { echo "usage: tests/tools.sh DIR [NAME...]"; exit 1; }
shift
[ "$(uname -sm)" = "Linux x86_64" ] || { echo "tools: skipped (not an x86-64 Linux machine)"; exit 0; }
S=$(cd tests/tools && pwd); U=$(cd tests/ulibs && pwd); OUT=$(pwd)/build/test/tools
names=$*
[ -n "$names" ] || names=$(ls $S | grep "\.sh$" | sed 's/\.sh$//')
pass=0; fail=0
for n in $names; do
    rm -rf $OUT/$n; mkdir -p $OUT/$n
    (cd $OUT/$n && D=$D S=$S U=$U M=$D/mcc NET=$NET BIG=$BIG $D/bin/sh $S/$n.sh) < /dev/null > $OUT/$n.log 2>&1
    echo "exit $?" >> $OUT/$n.log
    p=$(grep -c '^ok ' $OUT/$n.log); f=$(grep -c '^FAIL' $OUT/$n.log)
    grep -q '^exit 0$' $OUT/$n.log || { f=$((f + 1)); echo "FAIL $n: the script did not finish (see $OUT/$n.log)"; }
    grep '^FAIL\|^skip' $OUT/$n.log | sed "s/^/$n: /"
    pass=$((pass + p)); fail=$((fail + f))
done
echo "tools: $pass passed, $fail failed"
[ $fail = 0 ]
