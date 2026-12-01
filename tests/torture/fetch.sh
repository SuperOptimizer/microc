#!/bin/sh
# tests/torture/fetch.sh DIR [SUITE...]: fetch other compilers' test suites into DIR/<suite>-<version>/, each
# pinned by release and sha256 (tarballs) or by commit (git). Nothing of them is kept in this repository;
# tests/torture.sh runs them from DIR. Only the test directories are unpacked, and nothing fetched is ever
# executed here: no configure, no Makefile, no driver script of theirs.
#   suites: gcc llvm c-testsuite tcc chibicc 8cc lcc (default: all)
# Needs curl, git, tar, xz, sha256sum.
set -eu
D=${1:?usage: fetch.sh DIR [SUITE...]}; shift
[ $# -gt 0 ] || set -- gcc llvm c-testsuite tcc chibicc 8cc lcc
mkdir -p "$D/dl"

GCC_V=15.2.0
GCC_SHA=438fd996826b0c82485a29da03a72d71d6e3541a83ec702df4271f6fe025d24e
LLVM_V=21.1.0
LLVM_SHA=0eef3c27534dbdf0885951f768588206ee56eb7d331c11e3249d10935e1ddb0c
CTS_REV=5c7275656d751de0e68b2d340a95b5681858ed07
TCC_REV=79ba990875c3c316f8cd06672896063e38f40887
CHIBI_REV=90d1f7f199cc55b13c7fdb5839d1409806633fdb
C8_REV=b480958396f159d3794f0d4883172b21438a8597
LCC_REV=3fd0acc0c3087411c0966d725a56be29038c05a9

tarball() { # name url sha256
    f=$D/dl/$1
    if [ ! -f "$f" ]; then curl -sSfL -A curl -o "$f.part" "$2" && mv "$f.part" "$f"; fi
    got=$(sha256sum "$f" | cut -d' ' -f1)
    [ "$got" = "$3" ] || { echo "fetch: $1: sha256 $got, expected $3" >&2; exit 1; }
}
gitrev() { # dir url rev
    [ -d "$1/.git" ] && [ "$(git -C "$1" rev-parse HEAD 2>/dev/null)" = "$3" ] && return 0
    [ ! -e "$1" ] || { echo "fetch: $1 exists and is not at $3; move it away" >&2; exit 1; }
    mkdir -p "$1"
    git -C "$1" init -q
    git -C "$1" -c protocol.file.allow=never fetch -q --depth 1 "$2" "$3"
    git -C "$1" -c core.hooksPath=/dev/null -c core.symlinks=false checkout -q FETCH_HEAD
    [ "$(git -C "$1" rev-parse HEAD)" = "$3" ] || { echo "fetch: $1: wrong revision" >&2; exit 1; }
}

for s; do
    case $s in
    gcc)
        T=$D/gcc-$GCC_V
        [ -d "$T/gcc.c-torture" ] && { echo "fetch: gcc $GCC_V present"; continue; }
        tarball gcc-$GCC_V.tar.xz https://ftp.gnu.org/gnu/gcc/gcc-$GCC_V/gcc-$GCC_V.tar.xz $GCC_SHA
        mkdir -p "$T"
        tar -C "$T" --strip-components=3 --no-same-owner --no-same-permissions -xJf "$D/dl/gcc-$GCC_V.tar.xz" \
            gcc-$GCC_V/gcc/testsuite/gcc.c-torture gcc-$GCC_V/gcc/testsuite/gcc.dg gcc-$GCC_V/gcc/testsuite/c-c++-common
        ;;
    llvm)
        T=$D/llvm-test-suite-$LLVM_V
        [ -d "$T/SingleSource" ] && { echo "fetch: llvm-test-suite $LLVM_V present"; continue; }
        tarball test-suite-$LLVM_V.src.tar.xz \
            https://github.com/llvm/llvm-project/releases/download/llvmorg-$LLVM_V/test-suite-$LLVM_V.src.tar.xz $LLVM_SHA
        mkdir -p "$T"
        tar -C "$T" --strip-components=1 --no-same-owner --no-same-permissions -xJf "$D/dl/test-suite-$LLVM_V.src.tar.xz" \
            test-suite-$LLVM_V.src/SingleSource
        ;;
    c-testsuite) gitrev "$D/c-testsuite-$(echo $CTS_REV | cut -c1-8)" https://github.com/c-testsuite/c-testsuite $CTS_REV ;;
    tcc) gitrev "$D/tcc-$(echo $TCC_REV | cut -c1-8)" https://github.com/TinyCC/tinycc $TCC_REV ;;
    chibicc) gitrev "$D/chibicc-$(echo $CHIBI_REV | cut -c1-8)" https://github.com/rui314/chibicc $CHIBI_REV ;;
    8cc) gitrev "$D/8cc-$(echo $C8_REV | cut -c1-8)" https://github.com/rui314/8cc $C8_REV ;;
    lcc) gitrev "$D/lcc-$(echo $LCC_REV | cut -c1-8)" https://github.com/drh/lcc $LCC_REV ;;
    *) echo "fetch: unknown suite $s" >&2; exit 1 ;;
    esac
    echo "fetch: $s done"
done
