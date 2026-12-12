#!/bin/sh
# mkhostlibc.sh MCC DIR: build the POSIX flavour of the C library for this machine (what `mcc --hosted` uses)
# and install it under DIR/host. Its headers are the neutral ones of the Linux library plus Darwin's layouts.
set -e
# L: this library's directory (where this script is; "libc" when microc runs it as `sh libc/mkhostlibc.sh`, so the
# commands, and with them the objects, are the same as when the script lived in microc)
L=$(dirname "$0")
MCC=$1; D=$2/host; T=$D/obj
# On x86-64 Linux `mcc --hosted` is the x86-64 Linux library (linux-x64, mklxlibc.sh MCC DIR x86_64): built here if it is not yet, or is older than its sources
if [ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ] && [ -z "$MCC_HOSTED_DARWIN" ]; then
    # (also when a source of the library is newer than it: a tree that was built before a function was added must not keep the old archive)
    if [ ! -f $2/linux-x64/lib/libc.a ] || [ -n "$(find $L -type f -newer $2/linux-x64/lib/libc.a | head -1)" ]; then
        sh $L/mklxlibc.sh $MCC $2 x86_64
    fi
    exit 0
fi
mkdir -p $D/lib $T
rm -rf $D/include && mkdir -p $D/include/sys
for h in alloca assert ctype float getopt inttypes libgen limits locale malloc math fenv regex fnmatch stdarg stdbool \
         stddef stdint stdio stdlib string strings time unistd byteswap endian features; do
    cp $L/linux/include/$h.h $D/include/
done
cp $L/include/setjmp.h $D/include/
cp -R $L/darwin/include/. $D/include/
objs=
for f in $L/src/*.c $L/linux/src/posix.c $L/linux/src/regex.c $L/darwin/src/*.c; do
    o=$T/$(basename ${f%.*}).o
    $MCC --hosted ${FPFLAGS--ffast-math} -D__MCC_POSIX__ -c $f -o $o   # (FPFLAGS: see mklxlibc.sh)
    objs="$objs $o"
done
for f in $L/sys/*.s; do
    o=$T/$(basename ${f%.*}).o
    $MCC as -o $o $f
    objs="$objs $o"
done
rm -f $D/lib/libc.a
$MCC ar $D/lib/libc.a $objs
