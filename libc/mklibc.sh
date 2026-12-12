#!/bin/sh
# Builds the C library with the given compiler. usage: mklibc.sh path/to/mcc stage-dir
set -e
# L: this library's directory (where this script is; "libc" when microc runs it as `sh libc/mklibc.sh`, so the
# commands, and with them the objects, are the same as when the script lived in microc)
L=$(dirname "$0")
# (the globs below in byte order, whatever the locale: the order of the archive's members)
LC_ALL=C
export LC_ALL
# (the library for arm64 macOS: named, so that an mcc built on another machine cross-builds it rather than
# compiling it against that machine's headers)
# FPFLAGS: the floating-point options everything here is compiled with; -ffast-math unless set (FPFLAGS= for IEEE throughout).
# What needs IEEE arithmetic says so in its source (#pragma float_control(precise, on): the math library, strtod, ...).
FP=${FPFLAGS--ffast-math}
MCC="$1 --target=arm64-apple-darwin -mno-glibc $FP"
DIR=$2
mkdir -p "$DIR/include" "$DIR/lib" "$DIR/libc"
mkdir -p "$DIR/include/sys"
cp $L/include/*.h "$DIR/include/"
cp $L/include/sys/*.h "$DIR/include/sys/"
objs=""
for src in $L/src/*.c; do
    obj="$DIR/libc/$(basename "$src" .c).o"
    $MCC -c -o "$obj" "$src"
    objs="$objs $obj"
done
for src in $L/sys/*.s; do
    obj="$DIR/libc/$(basename "$src" .s).o"
    $1 as -o "$obj" "$src"
    objs="$objs $obj"
done
$1 ar "$DIR/lib/libc.a" $objs
