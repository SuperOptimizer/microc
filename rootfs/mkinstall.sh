#!/bin/sh
# rootfs/mkinstall.sh MCC DEST: install the toolchain for x86-64 Linux into a directory of its own on a machine that is not the
# root file system of rootfs/mkhostfs.sh (a desk: ~/.local/mcc-REV, no root needed), from MCC's directory as `make tools x64
# cuda` (and rootfs/mkulibs.sh) left it:
#   DEST/mcc                   the compiler, built here by MCC from src/, statically linked: it runs wherever it is copied
#   DEST/linux-x64             the C library: include, lib/crt1.o, lib/libc.a, lib/libc.so and lib/ld-mcc-x86_64.so.1
#                              (a link to libc.so: the loader), ext/{include,lib}: the third-party libraries, built (from
#                              build/ext) or copied from EXTFROM=an earlier install; missing: an error (NOEXT=1: allowed)
#   DEST/cuda                  include and lib64 (libcudart.a, libcublasLt.a, libstdc++.a) when the CUDA run time is built
#   DEST/VERSION               the revision of this tree ("+": with changes)
#   DEST/mcuda-smi, DEST/microbuild   the GPUs' state (nvrm/smi.c); the build tool (microbuild/, when ext is there)
# What DEST/mcc links when nothing is said is static there (the machine has no /usr/lib/ld-mcc-x86_64.so.1); -dynamic
# gives a program that names DEST/linux-x64/lib/ld-mcc-x86_64.so.1 by its full path: it runs on that machine as long
# as DEST is there. DEST must not exist yet: nothing is replaced (make a new directory and switch to it).
set -e
MCC=$1; DEST=$2
[ -n "$MCC" ] && [ -n "$DEST" ] || { echo "usage: rootfs/mkinstall.sh MCC DEST" >&2; exit 2; }
case $MCC in /*) ;; *) MCC=$PWD/$MCC;; esac
case $DEST in /*) ;; *) DEST=$PWD/$DEST;; esac
D=${MCC%/*}
[ ! -e "$DEST" ] || { echo "mkinstall: $DEST is there already (give a new directory)" >&2; exit 1; }
[ -f $D/linux-x64/lib/libc.a ] && [ -f $D/linux-x64/lib/libc.so ] || { echo "mkinstall: no x86-64 Linux C library in $D/linux-x64 (make x64)" >&2; exit 1; }
# (the third-party libraries, ext: what nwc links (zstd, blosc, lz4, ...). Built here only from sources in build/ext
# (rootfs/mkulibs.sh); without them an install had none and nwc's frozen programs failed to build, twice a gate. EXTFROM=an
# earlier install: its ext is copied; NOEXT=1: an install without it, said)
if [ ! -d $D/linux-x64/ext/lib ] && [ -z "$NOEXT" ] && ! { [ -n "$EXTFROM" ] && [ -d "$EXTFROM/linux-x64/ext/lib" ]; }; then
    echo "mkinstall: no third-party libraries (linux-x64/ext) in $D: nwc needs them. Put their sources in build/ext" >&2
    echo "  (make desk-install builds them), or copy them from an earlier install: make desk-install DEST=... EXTFROM=~/.local/mcc-<rev>" >&2
    echo "  (NOEXT=1: install without them)" >&2
    exit 1
fi
REV=$(git rev-parse --short=7 HEAD 2>/dev/null || echo unknown)
[ "$REV" = unknown ] || git diff --quiet HEAD 2>/dev/null || REV="$REV+"
LC_ALL=C; export LC_ALL
mkdir -p "$DEST/linux-x64/lib"
$MCC --target=x86_64-linux-gnu -mno-glibc -static ${FPFLAGS--ffast-math} -o "$DEST/mcc" src/*.c   # (FPFLAGS: see libc/mklxlibc.sh)
cp -R $D/linux-x64/include "$DEST/linux-x64/include"
cp $D/linux-x64/lib/crt1.o $D/linux-x64/lib/libc.a $D/linux-x64/lib/libc.so "$DEST/linux-x64/lib/"
ln -s libc.so "$DEST/linux-x64/lib/ld-mcc-x86_64.so.1"
if [ -d $D/linux-x64/ext/lib ]; then
    mkdir -p "$DEST/linux-x64/ext/lib"
    cp -R $D/linux-x64/ext/include "$DEST/linux-x64/ext/include"
    cp $D/linux-x64/ext/lib/*.a "$DEST/linux-x64/ext/lib/"
elif [ -z "$NOEXT" ]; then
    mkdir -p "$DEST/linux-x64/ext/lib"
    cp -R "$EXTFROM/linux-x64/ext/include" "$DEST/linux-x64/ext/include"
    cp "$EXTFROM"/linux-x64/ext/lib/*.a "$DEST/linux-x64/ext/lib/"
    echo "mkinstall: linux-x64/ext copied from $EXTFROM"
fi
if [ -d $D/cuda/include ]; then
    mkdir -p "$DEST/cuda"
    cp -R $D/cuda/include "$DEST/cuda/include"
fi
if [ -f $D/linux-x64/cuda/lib/libmcuda.a ]; then
    mkdir -p "$DEST/cuda/lib64"
    cp $D/linux-x64/cuda/lib/libcudart.a $D/linux-x64/cuda/lib/libcublasLt.a $D/linux-x64/cuda/lib/libstdc++.a "$DEST/cuda/lib64/"
fi
echo "$REV" > "$DEST/VERSION"
# the dependencies' pins (mkdeps.sh): caches key on them beside mcc's cksum (mkdeps.sh --hash of this copy)
U=$(dirname "$(dirname "$0")")   # (microc's root: this script is its rootfs/mkinstall.sh)
cp "$U/deps.lock" "$DEST/deps.lock"
# it works: a static program by default, a dynamic one when asked, each run
T="$DEST/.check"; mkdir -p "$T"
printf '#include <stdio.h>\nint main(void) { printf("%%d\\n", 6 * 7); return 0; }\n' > "$T/t.c"
"$DEST/mcc" -o "$T/s" "$T/t.c" && "$DEST/mcc" -dynamic -o "$T/d" "$T/t.c" || { echo "mkinstall: the installed compiler does not link" >&2; exit 1; }
if [ "$(uname -sm)" = "Linux x86_64" ]; then
    [ "$("$T/s")" = 42 ] && [ "$("$T/d")" = 42 ] || { echo "mkinstall: the programs of the installed compiler do not run" >&2; exit 1; }
    if "$DEST/mcc" elf interp "$T/s" > /dev/null; then
        [ -e /usr/lib/ld-mcc-x86_64.so.1 ] || { echo "mkinstall: the default link is dynamic on a machine without the loader" >&2; exit 1; }
    fi
fi
rm -f "$T/t.c" "$T/s" "$T/d"; rmdir "$T"
# mcuda-smi: the GPUs' memory, utilisation and processes on the driver's RM API, no NVML or nvidia-smi (nvrm/smi.c;
# nwc's scripts look for it beside mcc)
"$DEST/mcc" -static -O2 -o "$DEST/mcuda-smi" "$U/nvrm/smi.c" || { echo "mkinstall: mcuda-smi does not build" >&2; exit 1; }
# microbuild: the build tool of every project of ours (microbuild/, vendored by deps.lock), beside mcc, where their
# Makefiles look for it: a desk or pod with this install builds through it. Its Makefile's command (zstd from ext);
# none without ext or the tree (an older microc)
if [ -d "$U/microbuild/src" ] && [ -f "$DEST/linux-x64/ext/lib/libzstd.a" ]; then
    "$DEST/mcc" -static -std=c23 -O2 -D_GNU_SOURCE -isystem "$DEST/linux-x64/ext/include" -o "$DEST/microbuild" \
        "$U"/microbuild/src/*.c -L"$DEST/linux-x64/ext/lib" -lzstd || { echo "mkinstall: microbuild does not build" >&2; exit 1; }
fi
echo "mkinstall: $DEST (mcc $REV; $(wc -c < "$DEST/mcc") bytes)"
