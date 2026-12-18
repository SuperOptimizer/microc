#!/bin/sh
# scripts/stage.sh MCC OUT SASS NVRM LIBC: mcudahw (mkcuda.sh's hw flavour: the run time on NVIDIA's driver, own SASS)
# built by MCC from this checkout as microc builds it from its root: in OUT/tree, a microc-shaped tree of copies (cuda/
# this, sass/ SASS, nvrm/ NVRM, libc/ LIBC - copies, not links: the sources include ../../sass/... and ../../libc/...),
# installed in OUT/cudahw. The same command as microc's, so the same bytes for the same sources. (BUILD's :mcudahw)
set -e
MCC=$1; OUT=$2; SASS=$3; NVRM=$4; LIBC=$5
[ -n "$LIBC" ] || { echo "usage: scripts/stage.sh MCC OUT SASS NVRM LIBC" >&2; exit 2; }
case $MCC in /*) ;; *) MCC=$PWD/$MCC;; esac
case $OUT in /*) ;; *) OUT=$PWD/$OUT;; esac
LC_ALL=C; export LC_ALL
T=$OUT/tree
rm -rf "$T" && mkdir -p "$T/cuda"
for f in *; do [ "$f" = build ] || cp -R "$f" "$T/cuda/"; done
cp -R "$SASS" "$T/sass" && cp -R "$NVRM" "$T/nvrm" && cp -R "$LIBC" "$T/libc"
rm -rf "$T/sass/.git" "$T/nvrm/.git" "$T/libc/.git" "$T/sass/build" "$T/nvrm/build" "$T/libc/build"
(cd "$T" && sh cuda/mkcuda.sh "$MCC" "$OUT" hw)
rm -rf "$T"
