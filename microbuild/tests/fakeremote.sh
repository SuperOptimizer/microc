#!/bin/sh
# coordinator's `coord cache` CLI over a directory ($FAKEREMOTE_DIR), for tests: has [--key], get [--key] K [FILE|-],
# put [--key K] [FILE|-], flush. A record put with COORD_CACHE_DEFER=1 is staged, seen only after a flush (as coord
# cache commits a build's records at once). POSIX sh and busybox tools only.
D=${FAKEREMOTE_DIR:?}
mkdir -p "$D/blob" "$D/key" "$D/staged"
case "${1:-}" in
has) sub=blob; [ "${2:-}" = --key ] && sub=key
     while read -r k; do [ -f "$D/$sub/$k" ] && echo "$k"; done; exit 0 ;;
get) if [ "${2:-}" = --key ]; then f="$D/key/$3"; out=${4:--}; else f="$D/blob/$2"; out=${3:--}; fi
     [ -f "$f" ] || exit 1
     if [ "$out" = - ]; then cat "$f"; else cp "$f" "$out"; fi ;;
put) if [ "${2:-}" = --key ]; then k=key; [ -n "${COORD_CACHE_DEFER:-}" ] && k=staged
         cat "${4:--}" > "$D/$k/.t$$" && mv "$D/$k/.t$$" "$D/$k/$3"
     else t="$D/blob/.t$$"; cat "${2:--}" > "$t"; h=$(sha256sum "$t" | cut -d' ' -f1); mv "$t" "$D/blob/$h"; echo "$h"; fi ;;
flush) for f in "$D"/staged/*; do [ -f "$f" ] && mv "$f" "$D/key/"; done; exit 0 ;;
*) exit 2 ;;
esac
