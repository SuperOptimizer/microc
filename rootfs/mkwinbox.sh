#!/bin/sh
# MCC=mcc mkwinbox.sh BIN: mbox (the shell and the Unix tools) as a Windows program in the directory BIN, by the name of
# every tool in it (hard links: Windows' users may make no symbolic ones)
set -e
# (where a clone's file BUILD is the directory build too, as on Windows: out)
build=build; [ -d build ] || [ ! -e build ] || build=out
BIN=$1; T=${OBJ:-$build/winbox}
mkdir -p $T "$BIN"
CC="${MCC:-mcc} --target=x86_64-windows ${FPFLAGS--ffast-math}"
pids=
for f in rootfs/box/*.c; do $CC -c $f -o $T/$(basename ${f%.*}).o & pids="$pids $!"; done
for p in $pids; do wait $p; done
rm -f "$BIN/mbox.exe"
$CC -o "$BIN/mbox.exe" $T/*.o
for a in $("$BIN/mbox.exe" --list | tr -d '\r'); do
    rm -f "$BIN/$a.exe"; ln "$BIN/mbox.exe" "$BIN/$a.exe"
done
