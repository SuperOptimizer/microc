#!/bin/sh
# fetch.sh: download the sources that mkulibs.sh (and mkcurl, mkgit, mkbash, mkssh) compile into build/ext/dl, check each against the sha256
# recorded in libc/ext/SOURCES.txt and unpack it under build/ext. This is the one step that uses the
# system's tools (curl, shasum, tar): mcc has no downloader. Nothing from the archives is run.
#   fetch.sh [NAME...]   only these (zlib-1.4 ...); all of them by default. EXT=/dir: there and not in build/ext (mkulibs.sh has the same)
set -e
only=$*
cd "$(dirname "$0")/../.."
# (where a clone's file BUILD is the directory build too, as on Windows: out)
build=build; [ -d build ] || [ ! -e build ] || build=out
L=libc/ext/SOURCES.txt; E=${EXT:-$build/ext}
mkdir -p $E/dl
# (Git's tar on Windows cannot make the symbolic links that lie in zstd's tests; nothing here builds tests)
skip=; case $(uname -s) in MINGW*|MSYS*) skip="--exclude=*/tests";; esac
grep -v '^#' $L | while IFS='|' read -r file url sum how; do
    file=$(echo $file); url=$(echo $url); sum=$(echo $sum)
    [ -z "$only" ] || case " $only " in *" ${file%.tar.*} "*) ;; *) continue;; esac
    [ -f $E/dl/$file ] || curl -sSL --max-time 300 -A curl -o $E/dl/$file "$url"
    got=$(shasum -a 256 $E/dl/$file | cut -d' ' -f1)
    [ "$got" = "$sum" ] || { echo "fetch: $file: sha256 is $got, expected $sum" >&2; exit 1; }
    dir=${file%.tar.*}
    case $file in *.tar.bz2) z=j;; *) z=z;; esac
    [ -d $E/$dir ] || tar x${z}f $E/dl/$file -C $E $skip || { rm -rf $E/$dir; exit 1; }
    [ -d $E/$dir ] || { echo "fetch: $file did not unpack into $E/$dir" >&2; exit 1; }
    echo "ok $dir"
done
