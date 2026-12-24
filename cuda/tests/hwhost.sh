#!/bin/sh
# hwhost.sh DIR: NVIDIA's driver calls functions of ours (cuda/tests/hwhost/host.c). Needs a GPU (SKIP without); run it under the machine's
# GPU lock. On Windows, or with X64_OS=windows (under WSL; X64_DIR: a directory of Windows'): a Windows program and nvcuda.dll.
# (where a clone's file BUILD is the directory build too, as on Windows: out)
build=build; [ -d build ] || [ ! -e build ] || build=out
D=${1:?DIR}; T=${X64_DIR:-$build/test}/hwhost; mkdir -p $T
case $(uname -s) in MINGW*|MSYS*|CYGWIN*|Windows) X64_OS=windows;; esac
if [ "$X64_OS" = windows ]; then CC="$D/mcc --target=x86_64-windows"; else CC="$D/mcc --target=x86_64-linux-gnu -mno-glibc"; fi
$CC -O2 cuda/tests/hwhost/host.c -o $T/host.exe > $T/build.log 2>&1 || { echo "FAIL hwhost: build: $(tail -2 $T/build.log)"; exit 1; }
out=$($T/host.exe 2>&1); echo "$out"
case "$out" in *SKIP*) exit 0;; *"
ok"*|ok) exit 0;; *) exit 1;; esac
