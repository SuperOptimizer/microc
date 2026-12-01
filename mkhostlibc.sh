#!/bin/sh
# mkhostlibc.sh MCC DIR: build the POSIX flavour of the C library for this machine (what `mcc --hosted` uses)
# and install it under DIR/host. Its headers are the neutral ones of the Linux library plus Darwin's layouts.
set -e
MCC=$1; D=$2/host; T=$D/obj
# On x86-64 Linux `mcc --hosted` is the x86-64 Linux library (linux-x64, mklxlibc.sh MCC DIR x86_64): built here if it is not yet, or is older than its sources
if [ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ] && [ -z "$MCC_HOSTED_DARWIN" ]; then
    # (also when a source of the library is newer than it: a tree that was built before a function was added must not keep the old archive)
    if [ ! -f $2/linux-x64/lib/libc.a ] || [ -n "$(find libc mklxlibc.sh -type f -newer $2/linux-x64/lib/libc.a | head -1)" ]; then
        sh mklxlibc.sh $MCC $2 x86_64
    fi
    exit 0
fi
mkdir -p $D/lib $T
rm -rf $D/include && mkdir -p $D/include/sys
for h in alloca assert ctype float getopt inttypes libgen limits locale malloc math fenv regex fnmatch stdarg stdbool \
         stddef stdint stdio stdlib string strings time unistd byteswap endian features; do
    cp libc/linux/include/$h.h $D/include/
done
cp libc/include/setjmp.h $D/include/
cp -R libc/darwin/include/. $D/include/
objs=
for f in libc/src/*.c libc/linux/src/posix.c libc/linux/src/regex.c libc/darwin/src/*.c; do
    o=$T/$(basename ${f%.*}).o
    $MCC --hosted ${FPFLAGS--ffast-math} -D__MCC_POSIX__ -c $f -o $o   # (FPFLAGS: see mklxlibc.sh)
    objs="$objs $o"
done
for f in libc/sys/*.s; do
    o=$T/$(basename ${f%.*}).o
    $MCC as -o $o $f
    objs="$objs $o"
done
rm -f $D/lib/libc.a
$MCC ar $D/lib/libc.a $objs
