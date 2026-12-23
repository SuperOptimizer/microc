#!/bin/sh
# rootfs/mkwininstall.sh MCC DEST: the toolchain for x86-64 Windows, on Windows, in a directory of its own (make win-install), from
# MCC's directory as libc/mkwinlibc.sh, rootfs/mkulibs.sh (ARCH=windows) and cuda/mkcuda.sh (CUDA_FLAVOURS=windows-x64) left it:
#   DEST/mcc.exe            the compiler, assembler, archiver and linker, make; it compiles for Windows unless told otherwise
#   DEST/windows-x64        the C library: include, lib/crt1.o, lib/libc.a; ext/{include,lib}: the third-party libraries, when built
#   DEST/cuda               include and lib64, when the CUDA run time is built
#   DEST/bin                the shell and the Unix tools (rootfs/mkwinbox.sh), a name each: before the rest on PATH, scripts run
#   DEST/microbuild.exe     the build tool, when ext is there
#   DEST/VERSION, DEST/deps.lock
# It runs where MCC does (Linux: DEST then is on a mounted drive, /mnt/c/...). DEST must not be there yet, or be an earlier
# install of this script's with REPLACE=1: that one is replaced once the new one works.
set -e
MCC=$1; DEST=$2
[ -n "$MCC" ] && [ -n "$DEST" ] || { echo "usage: rootfs/mkwininstall.sh MCC DEST" >&2; exit 2; }
case $MCC in /*|?:*) ;; *) MCC=$PWD/$MCC;; esac
case $DEST in /*|?:*) ;; *) DEST=$PWD/$DEST;; esac
D=${MCC%/*}; X=$D/windows-x64; N=$DEST.new
if [ -e "$DEST" ] && { [ -z "$REPLACE" ] || [ ! -f "$DEST/VERSION" ] || [ ! -d "$DEST/windows-x64" ]; }; then
    echo "mkwininstall: $DEST is there already (another directory, or REPLACE=1 for an install of this script's)" >&2; exit 1
fi
[ -f "$X/lib/libc.a" ] || { echo "mkwininstall: no C library for Windows in $X (make windows)" >&2; exit 1; }
REV=$(git rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
[ "$REV" = unknown ] || git diff --quiet HEAD 2>/dev/null || REV="$REV+"
LC_ALL=C; export LC_ALL
rm -rf "$N"; mkdir -p "$N/windows-x64/lib"
CC="$MCC --target=x86_64-windows"
$CC ${FPFLAGS--ffast-math} -o "$N/mcc.exe" src/*.c
cp -R "$X/include" "$N/windows-x64/include"
cp "$X/lib/crt1.o" "$X/lib/libc.a" "$N/windows-x64/lib/"
if [ -d "$X/ext/lib" ]; then
    mkdir -p "$N/windows-x64/ext/lib"
    cp -R "$X/ext/include" "$N/windows-x64/ext/include"
    cp "$X"/ext/lib/*.a "$N/windows-x64/ext/lib/"
else
    echo "mkwininstall: without the third-party libraries (make windows with their sources in build/ext): no microbuild.exe either"
fi
if [ -f "$X/cuda/lib/libmcuda.a" ]; then
    mkdir -p "$N/cuda/lib64"
    cp -R "$X/cuda/include" "$N/cuda/include"
    cp "$X"/cuda/lib/*.a "$N/cuda/lib64/"
else
    echo "mkwininstall: without cuda (it is not built for Windows in $X)"
fi
MCC="$MCC" OBJ=${OBJ:-build/winbox} sh rootfs/mkwinbox.sh "$N/bin"
cp "$N/mcc.exe" "$N/bin/make.exe"   # (mcc is make, by that name: scripts and system("make") find it on PATH)
if [ -f "$N/windows-x64/ext/lib/libzstd.a" ] && [ -d microbuild/src ]; then
    $CC -std=c23 -O2 -D_GNU_SOURCE -isystem "$X/ext/include" -o "$N/microbuild.exe" microbuild/src/*.c -L"$X/ext/lib" -lzstd
fi
echo "$REV" > "$N/VERSION"
cp deps.lock "$N/deps.lock"
# it works: a program compiled and linked there runs
mkdir "$N/.check"
printf '#include <stdio.h>\nint main(void) { printf("%%d\\n", 6 * 7); return 0; }\n' > "$N/.check/t.c"
(cd "$N/.check" && ../mcc.exe -o t.exe t.c && [ "$(./t.exe)" = 42 ]) || { echo "mkwininstall: the installed compiler does not work" >&2; exit 1; }
rm -f "$N/.check/t.c" "$N/.check/t.exe"; rmdir "$N/.check"
if [ -e "$DEST" ]; then rm -rf "$DEST.old"; mv "$DEST" "$DEST.old"; mv "$N" "$DEST"; rm -rf "$DEST.old"; else mv "$N" "$DEST"; fi
echo "installed $REV in $DEST"
