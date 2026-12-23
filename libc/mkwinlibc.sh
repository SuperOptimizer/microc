#!/bin/sh
# mkwinlibc.sh MCC DIR: the C library for x86-64 Windows programs (mcc --target=x86_64-windows), under DIR/windows-x64:
# the Linux x86-64 library with linux/windows/winsys.c in place of the system call
set -e
L=$(dirname "$0"); MCC=$1; D=$2/windows-x64; T=$D/obj
CC="$MCC --target=x86_64-windows ${FPFLAGS--ffast-math}"
X=$L/linux/sys/x86_64
mkdir -p $D/lib $T
rm -rf $D/include && cp -R $L/linux/include $D/include
# syscall.S without the Linux calls: up to __clone_raw but for __syscall
awk '/\.globl __syscall/{s=1} /\/\* jmp_buf/{s=0} /\/\* long __clone_raw/{exit} !s' $X/syscall.S > $T/regs.S
pids=; objs=
for f in $T/regs.S $L/linux/windows/start.S $L/linux/windows/winsys.c $L/linux/windows/windll.c $X/math_x64.c $X/math99_x64.c $X/string_x64.c $L/linux/src/*.c \
         $L/src/string.c $L/src/ctype.c $L/src/fmt.c $L/src/stdlib.c $L/src/strtod.c $L/src/math.c $L/src/math99.c $L/src/mathgnu.c \
         $L/src/mathd.c $L/src/mathx.c $L/src/mathf.c $L/src/stdio.c $L/src/misc.c $L/src/f16.c $L/src/int128.c $L/src/prof.c $L/src/ubsan.c $L/src/asan.c; do
    o=$T/$(basename ${f%.*}).o
    [ $f = $L/linux/src/sys.c ] && o=$T/lxsys.o
    case $f in */start.S) $CC -c $f -o $D/lib/crt1.o & pids="$pids $!"; continue;; esac
    $CC -D__environ=environ -c $f -o $o & pids="$pids $!"
    objs="$objs $o"
done
for p in $pids; do wait $p; done
rm -f $D/lib/libc.a
$MCC ar $D/lib/libc.a $objs
