#!/bin/sh
# scripts/stage.sh MCC OUT: mbox, the image's shell and tools, built by MCC (an mcc install: x86-64 Linux's C library
# beside it) from this checkout with mkhostfs.sh's commands (/usr/bin/mbox.static: each box/*.c compiled, then linked
# static), installed as OUT/mbox and OUT/bin (every applet by name); then mbox's tests (tests/box.sh), run as microc runs
# them from its root: in OUT/tree, rootfs/ a copy of this. (BUILD's :mbox and :box)
set -e
MCC=$1; OUT=$2
[ -n "$OUT" ] || { echo "usage: scripts/stage.sh MCC OUT [test]" >&2; exit 2; }
case $MCC in /*) ;; *) MCC=$PWD/$MCC;; esac
case $OUT in /*) ;; *) OUT=$PWD/$OUT;; esac
LC_ALL=C; export LC_ALL
CC="$MCC --target=x86_64-linux-gnu -mno-glibc ${FPFLAGS--ffast-math}"
if [ "$3" != test ]; then
    rm -rf "$OUT/obj" "$OUT/bin" "$OUT/mbox" && mkdir -p "$OUT/obj" "$OUT/bin"
    objs=
    for f in box/*.c; do
        o=$OUT/obj/$(basename ${f%.*}).o
        $CC -c $f -o $o
        objs="$objs $o"
    done
    $CC -static -o "$OUT/mbox" $objs
    for a in $("$OUT/mbox" --list); do ln -sf ../mbox "$OUT/bin/$a"; done
    for a in mcc make gmake lex flex yacc bison cc; do ln -sf "$MCC" "$OUT/bin/$a"; done   # (as mkbox.sh: mcc's make, lex, yacc)
    rm -rf "$OUT/obj"
    exit 0
fi
T=$OUT/tree
rm -rf "$T" && mkdir -p "$T/rootfs"
for f in *; do [ "$f" = build ] || cp -R "$f" "$T/rootfs/"; done
(cd "$T" && sh rootfs/tests/box.sh "$OUT")
