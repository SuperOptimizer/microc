#!/bin/sh
# rootfs/mkcurl.sh MCC DIR: build the curl command-line tool (curl.se, the curl licence; not ours) from the same release as the
# libcurl of rootfs/mkulibs.sh, with MCC for x86-64 Linux against mcc's own C library and that libcurl (HTTP and HTTPS through
# BearSSL), statically: DIR/linux-x64/curl/curl. rootfs/mkhostfs.sh puts it into the image as /usr/bin/curl when it is there.
#   EXT=dir   where the unpacked release is: EXT/curl-$VERSION (default: build/ext; libc/ext/fetch.sh fetches and checks it)
# Its configure script and makefiles are not run: the config header is the library's (libc/ext/curl/curl_config.h), the
# sources are the CURL_CFILES that src/Makefile.inc lists, read here as text, and lib/dynbuf.c and lib/base64.c once more
# (the tool calls them under curlx_ names, the library under Curl_ ones; the other curlx files are in libcurl.a as they are). There is no built-in manual (tool_hugehelp.c compiles to nothing without USE_MANUAL)
# and no CA bundle embedded: the tool reads /etc/ssl/certs/ca-certificates.crt, as the library does. Nothing is patched.
set -e
MCC=$1; D=$2
VERSION=${CURL_VERSION:-8.11.0}
E=${EXT:-build/ext}
Z=$E/curl-$VERSION
[ -n "$MCC" ] && [ -n "$D" ] || { echo "usage: rootfs/mkcurl.sh MCC DIR" >&2; exit 2; }
[ -f $Z/src/tool_main.c ] || { echo "mkcurl: no $Z (the unpacked release of curl $VERSION)" >&2; exit 1; }
X=$D/linux-x64/ext
[ -f $X/lib/libcurl.a ] || { echo "mkcurl: no $X/lib/libcurl.a (ARCH=x86_64 rootfs/mkulibs.sh)" >&2; exit 1; }
PATH=$D/bin; LC_ALL=C; export PATH LC_ALL
P=libc/ext/curl
O=$D/linux-x64/obj/curl
rm -rf $O $D/linux-x64/curl
mkdir -p $O $D/linux-x64/curl
# Linked dynamically against our own libc.so (the third-party libraries stay the static archives); the interpreter it
# names is the loader beside the compiler's libc.so, so that it runs where it is built (the tests), and rootfs/mkhostfs.sh
# gives it the image's when it puts it there. STATIC=1: linked statically, as it used to be.
LINK=-dynamic; [ -z "$STATIC" ] || LINK=-static
CC="$MCC --target=x86_64-linux-gnu -mno-glibc -O2"
fl="-DCURL_OS=\"x86_64-linux-mcc\" -D_GNU_SOURCE -DHAVE_CONFIG_H -DCURL_STATICLIB -DULIBS_THREADS -I$P -I$Z/include -I$Z/lib -I$Z/src -I$X/include"
objs=
for f in $(sed -n '/^CURL_CFILES/,/^$/p' $Z/src/Makefile.inc | tr -d '\\' | sed 's/^CURL_CFILES *=//'); do
    o=$O/${f%.c}.o
    $CC $fl -c $Z/src/$f -o $o || { echo "mkcurl: $f failed" >&2; exit 1; }
    objs="$objs $o"
done
for f in dynbuf base64; do
    $CC $fl -c $Z/lib/$f.c -o $O/curlx_$f.o
    objs="$objs $O/curlx_$f.o"
done
$CC $LINK -o $D/linux-x64/curl/curl $objs $X/lib/libcurl.a
echo "curl: $D/linux-x64/curl/curl (curl $VERSION, $(wc -c < $D/linux-x64/curl/curl) bytes)"
