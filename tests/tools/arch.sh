# arch.sh: mbox's archivers (tar, gzip, bzip2, zstd, xz, zip, unzip: all ours) against this machine's own (GNU tar,
# gzip, bzip2, xz, zstd, Info-ZIP), both ways: what one writes the other must read and give back the same; then
# damaged and cut-short files, which must be refused and leave nothing behind. BIG=1: also 5 GB through each
# (bzip2: 600 MB) in a process that may have 300 MB of memory, an 9 GB member in a tar and a 4.5 GB one in a zip.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
is() { if [ "$2" = "$3" ]; then ok $1; else bad "$1: got '$2', want '$3'"; fi; }
W=$(pwd)
# the machine's tools, by links in a directory of ours: mbox's shell runs /usr/bin/NAME and /bin/NAME as its own tool NAME
R=$W/ref; mkdir ref
for t in tar gzip bzip2 xz zstd zip unzip file grep touch; do
    [ -x /usr/bin/$t ] || { echo "skip: no /usr/bin/$t on this machine"; exit 0; }
    ln -s /usr/bin/$t ref/$t
done

# ---- the data: text, noise, zeros, a mixture with long matches far apart, nothing, one byte
$R/tar -cf text -C $S/../.. box
head -c 700000 /dev/urandom > noise
head -c 3000000 /dev/zero > zeros
cat text noise zeros text > mix
: > empty
printf x > one

# ---- each compressor against the machine's: theirs read by ours, ours read by theirs and by ours
for c in gzip bzip2 zstd xz; do
    for f in text noise zeros mix empty one; do
        $R/$c -c $f > r.$c && $B/$c -dc r.$c > out 2> err && cmp -s out $f || bad "$c-reads-theirs $f"
        $B/$c -c $f > o.$c 2> err && $R/$c -dc o.$c > out 2>> err && cmp -s out $f || bad "$c-theirs-reads-ours $f"
        $B/$c -dc o.$c > out 2> err && cmp -s out $f || bad "$c-round-trip $f"
        $B/$c -t o.$c 2> err || bad "$c-test $f"
    done
    ok $c-both-ways
    # every level of theirs; ours at its ends
    for l in 1 2 3 4 5 6 7 8 9; do
        $R/$c -$l -c mix | $B/$c -dc 2> err | cmp -s - mix || bad "$c-reads-theirs level $l"
    done
    for l in 1 9; do
        $B/$c -$l -c text | $R/$c -dc 2> err | cmp -s - text || bad "$c-theirs-reads-ours level $l"
    done
    ok $c-levels
    # several compressed files one after the other are one file
    cat r.$c r.$c > two.$c
    $R/$c -c text >> two.$c
    $B/$c -dc two.$c 2> err | cmp -s - twice || { cat one one text > twice; $B/$c -dc two.$c 2> err | cmp -s - twice && ok $c-concatenated || bad $c-concatenated; }
    # a file in place: FILE becomes FILE.suffix and back, with its mode
    cp text inplace; chmod 640 inplace
    case $c in gzip) x=gz;; bzip2) x=bz2;; zstd) x=zst;; xz) x=xz;; esac
    $B/$c -q inplace 2> err; [ $c = zstd ] && rm -f inplace
    [ -f inplace.$x ] && [ ! -f inplace ] && $B/$c -dq inplace.$x 2> err && [ $c = zstd ] && rm -f inplace.$x
    [ ! -f inplace.$x ] && cmp -s inplace text && is $c-in-place "$(stat -c %a inplace)" 640 || bad $c-in-place
    rm -f inplace
done
# the kinds of zstd file its own tool writes on request
$R/zstd -19 -c text | $B/zstd -dc | cmp -s - text && $R/zstd --ultra -22 -c mix | $B/zstd -dc | cmp -s - mix && ok zstd-high-levels || bad zstd-high-levels
$R/zstd --long=27 -c mix | $B/zstd -dc | cmp -s - mix && ok zstd-long-window || bad zstd-long-window
$R/zstd --no-check -c mix | $B/zstd -dc | cmp -s - mix && $R/zstd -c --no-content-size mix | $B/zstd -dc | cmp -s - mix && ok zstd-no-checksum || bad zstd-no-checksum
$R/zstd -B4096 -c text 2>/dev/null | $B/zstd -dc | cmp -s - text && ok zstd-small-blocks || bad zstd-small-blocks
{ printf '\120\052\115\030\005\000\000\000hello'; $R/zstd -c text; printf '\137\052\115\030\000\000\000\000'; $R/zstd -c one; } > skip.zst
cat text one > skipped; $B/zstd -dc skip.zst | cmp -s - skipped && ok zstd-skippable-frames || bad zstd-skippable-frames
$R/zstd --long=31 --ultra -22 -c mix 2>/dev/null > huge.zst; $B/zstd -dc huge.zst > out 2> err; cmp -s out mix && ok zstd-long31-small-data || bad zstd-long31-small-data
$R/zstd -D text -c mix > dict.zst 2>/dev/null && { $B/zstd -dc dict.zst > /dev/null 2> err; is zstd-dictionary-refused $? 1; }
# and of xz file
for k in none crc32 crc64 sha256; do
    $R/xz --check=$k -c mix | $B/xz -dc 2> err | cmp -s - mix || bad "xz-check $k"
done
ok xz-checks
$R/xz --block-size=100000 -c mix | $B/xz -dc | cmp -s - mix && $R/xz -T4 -c mix | $B/xz -dc | cmp -s - mix && ok xz-blocks || bad xz-blocks
$R/xz -9e -c mix | $B/xz -dc | cmp -s - mix && $R/xz --lzma2=lc=0,lp=2,pb=0,dict=64KiB -c text | $B/xz -dc | cmp -s - text &&
    $R/xz --lzma2=lc=4,lp=0,pb=4 -c text | $B/xz -dc | cmp -s - text && ok xz-settings || bad xz-settings
{ $R/xz -c text; head -c 8 /dev/zero; $R/xz -c one; } > pad.xz; cat text one > padded; $B/xz -dc pad.xz | cmp -s - padded && ok xz-stream-padding || bad xz-stream-padding
$R/xz --x86 --lzma2 -c text > bcj.xz; $B/xz -dc bcj.xz > /dev/null 2> err; is xz-bcj-refused "$? $(grep -c BCJ err)" "1 1"
# gzip with a name and a comment in its header (written by hand: flags 0x18), and stored blocks
{ printf '\037\213\010\030\000\000\000\000\000\003name\000a comment\000'; $R/gzip -c < text | tail -c +11; } > named.gz
$B/gzip -dc named.gz | cmp -s - text && ok gzip-header-fields || bad gzip-header-fields
$B/gzip -0 -c noise | $R/gzip -dc | cmp -s - noise && ok gzip-stored || bad gzip-stored

# ---- damaged files: cut short at several places, and with one byte changed
dmg=0
for c in gzip bzip2 zstd xz; do
    case $c in gzip) x=gz;; bzip2) x=bz2;; zstd) x=zst;; xz) x=xz;; esac
    $R/$c -c mix > good.$x
    n=$(wc -c < good.$x)
    for cut in 0 1 5 20 $((n / 3)) $((n / 2)) $((n - 9)) $((n - 1)); do
        head -c $cut good.$x > cut.$x
        if $B/$c -dc cut.$x > out 2> err; then bad "$c: cut at $cut of $n was taken"; else dmg=$((dmg + 1)); fi
        # as a file: nothing may stay behind
        $B/$c -dkq cut.$x 2> err; [ ! -e cut ] || { bad "$c: cut at $cut left a file"; rm -f cut; }
    done
    for at in 30 $((n / 3)) $((n / 2)) $((n * 3 / 4)) $((n - 6)); do
        { head -c $at good.$x; printf '\125'; tail -c +$((at + 2)) good.$x; } > flip.$x
        # (the byte may have been that one already, one time in 256: then another)
        cmp -s flip.$x good.$x && { head -c $at good.$x; printf '\252'; tail -c +$((at + 2)) good.$x; } > flip.$x
        if $B/$c -dc flip.$x > out 2> err; then bad "$c: a changed byte at $at of $n was taken"; else dmg=$((dmg + 1)); fi
    done
    { cat good.$x; echo garbage; } > trail.$x
    if $B/$c -dc trail.$x > out 2> err; then bad "$c: garbage after the end was taken"; else dmg=$((dmg + 1)); fi
done
is damaged-refused $dmg 56
echo "this is not compressed" > plain
for c in gzip bzip2 zstd xz; do $B/$c -dc plain > /dev/null 2> err && bad "$c: plain text was taken"; done; ok not-compressed-refused

# ---- tar: a tree with what trees have
mkdir -p tree/sub/deep tree/empty "tree/with space" tree/e2/e3
cp text tree/text; echo small > tree/sub/small; : > tree/sub/zero; cp noise tree/sub/deep/noise
echo x > "tree/with space/a b"; echo y > "tree/with space/-dash"; echo z > 'tree/q"uo'"'"'te$'; echo u > tree/üñí-ç
ln -s sub/small tree/link; ln -s ../nowhere tree/sub/dangling; ln tree/sub/small tree/hard
chmod 750 tree/sub; chmod 600 tree/sub/small; chmod 755 tree/text
long=$(printf '%0120d' 0 | tr 0 n)
mkdir -p tree/$long/$long && echo long > tree/$long/$long/$long.txt   # a path of 365 characters
ln -s $long/$long/$long.txt tree/longlink
$R/touch -d @981173106 tree/sub/small tree/empty
same() {   # same NAME DIR: DIR/tree is the tree: contents, links, modes, the time of one file
    if $B/diff -r tree $2/tree > diff.out 2>&1 && [ "$(readlink $2/tree/link) $(readlink $2/tree/sub/dangling)" = "sub/small ../nowhere" ] &&
        [ "$(readlink $2/tree/longlink)" = "$long/$long/$long.txt" ] && [ -d $2/tree/empty ] && [ -d $2/tree/e2/e3 ] &&
        [ "$(stat -c %a $2/tree/sub) $(stat -c %a $2/tree/sub/small) $(stat -c %a $2/tree/text) $(stat -c %Y $2/tree/sub/small)" = "750 600 755 981173106" ]; then
        ok $1
    else bad $1; head -3 diff.out; fi
}
i=0
for z in "" z j J --zstd; do
    i=$((i + 1))
    case $z in "") o=; x=tar;; --zstd) o=--zstd; x=tar.zst;; z) o=-z; x=tar.gz;; j) o=-j; x=tar.bz2;; J) o=-J; x=tar.xz;; esac
    # ours writes, theirs unpacks
    $B/tar -c $o -f ours.$x tree 2> err && mkdir t$i.a && $R/tar -xf ours.$x -C t$i.a 2>> err && same tar-theirs-unpacks-ours.$x t$i.a
    # theirs writes (GNU and pax formats), ours unpacks without being told how it is compressed
    $R/tar -c $o -f theirs.$x tree && mkdir t$i.b && $B/tar -xf theirs.$x -C t$i.b 2> err && same tar-unpacks-theirs.$x t$i.b
    $R/tar -c --format=pax $o -f pax.$x tree && mkdir t$i.c && $B/tar -xf pax.$x -C t$i.c 2> err && same tar-unpacks-pax.$x t$i.c
    # through pipes, and -a by the name
    mkdir t$i.d t$i.e
    $B/tar -c $o -f - tree | $R/tar -x $o -f - -C t$i.d && same tar-pipes.$x t$i.d
    $R/tar -c $o tree | $B/tar -x -C t$i.e && same tar-pipes-in.$x t$i.e
    $B/tar -caf auto.$x tree && is tar-auto.$x "$($R/file -b auto.$x | cut -d' ' -f1)" "$($R/file -b theirs.$x | cut -d' ' -f1)"
    is tar-list.$x "$($B/tar -tf theirs.$x | sort | $B/md5sum)" "$($R/tar -tf theirs.$x | sort | $B/md5sum)"
done
$B/tar -cf - tree | $B/tar -tvf - > /dev/null 2>&1; $B/tar -czf m.tgz tree && mkdir t.m && $B/tar -xzf m.tgz -C t.m tree/sub && [ -f t.m/tree/sub/small ] && [ ! -e t.m/tree/text ] && ok tar-members || bad tar-members
# damaged archives
n=$(wc -c < ours.tar.zst)
head -c $((n / 2)) ours.tar.zst > cut.tar.zst; mkdir t.cut; $B/tar -xf cut.tar.zst -C t.cut 2> err && bad tar-cut-compressed || ok tar-cut-compressed
head -c 30000 ours.tar > cut.tar; mkdir t.cut2; $B/tar -xf cut.tar -C t.cut2 2> err && bad tar-cut || ok tar-cut
{ head -c 600 ours.tar; printf 'XXXX'; tail -c +605 ours.tar; } > flip.tar; mkdir t.flip; $B/tar -xf flip.tar -C t.flip 2> err && bad tar-bad-header || ok tar-bad-header
printf 'evil' > evil; $R/tar -cf evil.tar -P --transform 's,^,../../,' evil 2>/dev/null; mkdir -p t.evil/a/b
(cd t.evil/a/b && $B/tar -xf $W/evil.tar 2> $W/err); [ ! -e t.evil/evil ] && ok tar-dotdot-refused || bad tar-dotdot-refused

# ---- zip
(cd tree/.. && $B/zip -qr ours.zip tree) && $R/unzip -tq ours.zip > unzip.out 2>&1 && mkdir z.a && $R/unzip -q ours.zip -d z.a && same zip-theirs-unpacks-ours z.a
$R/zip -qry theirs.zip tree && mkdir z.b && $B/unzip -q theirs.zip -d z.b 2> err && same unzip-theirs z.b
$R/zip -qry0 stored.zip tree && mkdir z.c && $B/unzip -q stored.zip -d z.c 2> err && same unzip-stored z.c
$B/zip -qr0 ours0.zip tree && mkdir z.d && $R/unzip -q ours0.zip -d z.d && same zip-stored z.d
mkdir z.e && $B/unzip -q ours.zip -d z.e && same zip-round-trip z.e
is unzip-list "$($B/unzip -l theirs.zip | grep -c 'tree/')" "$($R/unzip -l theirs.zip | grep -c 'tree/')"
$B/unzip -tq theirs.zip > /dev/null 2>&1 && ok unzip-test || bad unzip-test
mkdir z.f && $B/unzip -q theirs.zip 'tree/sub/*' -d z.f && [ -f z.f/tree/sub/deep/noise ] && [ ! -e z.f/tree/text ] && ok unzip-members || bad unzip-members
# (the machine's zip writes a data descriptor when its output is a pipe: sizes behind the data)
$R/zip -qry - tree > piped.zip && mkdir z.g && $B/unzip -q piped.zip -d z.g 2> err && $B/diff -r tree z.g/tree > /dev/null && ok unzip-data-descriptor || bad unzip-data-descriptor
n=$(wc -c < theirs.zip)
head -c $((n / 2)) theirs.zip > cut.zip; mkdir z.cut; $B/unzip -q cut.zip -d z.cut 2> err && bad unzip-cut || ok unzip-cut
# a changed byte in the middle of the largest member's data
at=$(($($R/grep -a -b -o 'tree/sub/deep/noise' theirs.zip | head -1 | cut -d: -f1) + 30000))
{ head -c $at theirs.zip; printf '\125\252'; tail -c +$((at + 3)) theirs.zip; } > flip.zip
mkdir z.flip; $B/unzip -q flip.zip -d z.flip 2> err; is unzip-crc "$? $([ -e z.flip/tree/sub/deep/noise ] && echo left)" "1 "
$B/unzip -q plain 2> err && bad unzip-not-zip || ok unzip-not-zip
printf 'evil' > evil; $R/zip -q evil.zip evil; sed 's/evil/..\/x/' evil.zip > evil2.zip 2>/dev/null   # (the same length: the name becomes ../x)
mkdir -p z.evil/in; (cd z.evil/in && $B/unzip -q $W/evil2.zip 2> $W/err); [ ! -e z.evil/x ] && ok unzip-dotdot-refused || bad unzip-dotdot-refused

# ---- big: constant memory, sizes past 4 GB and 8 GB
if [ -n "$BIG" ]; then
    gen() { i=0; while [ $i -lt 5 ]; do cat text noise; head -c 1000000000 /dev/zero; i=$((i + 1)); done; }
    want=$(gen | $B/sha256sum | cut -c1-64)
    for c in gzip zstd xz; do
        is big-$c "$(gen | (ulimit -v 300000; $B/$c -c) | (ulimit -v 300000; $B/$c -dc) | $B/sha256sum | cut -c1-64)" $want
        is big-$c-theirs "$(gen | $R/$c -c | (ulimit -v 300000; $B/$c -dc) | $B/sha256sum | cut -c1-64)" $want
    done
    is big-bzip2 "$(head -c 600000000 /dev/zero | (ulimit -v 300000; $B/bzip2 -c) | (ulimit -v 300000; $B/bzip2 -dc) | wc -c)" 600000000
    mkdir bigdir; truncate -s 9000000000 bigdir/nine; echo tail >> bigdir/nine; cp text bigdir/after
    (ulimit -v 300000; $B/tar -cf - bigdir) | (mkdir b.a && cd b.a && ulimit -v 300000 && $B/tar -xf -) && is big-tar "$(stat -c %s b.a/bigdir/nine) $(tail -c 5 b.a/bigdir/nine) $(cmp b.a/bigdir/after text && echo same)" "9000000005 tail same"
    is big-tar-sparse "$([ $(du -k b.a/bigdir/nine | cut -f1) -lt 100000 ] && echo holes)" holes
    $B/tar -cf - bigdir | $R/tar -tvf - | grep -c 9000000005 > big.list; is big-tar-theirs-reads "$(cat big.list)" 1
    $R/tar -cf - bigdir | (mkdir b.b && cd b.b && $B/tar -xf -) && is big-tar-reads-theirs "$(stat -c %s b.b/bigdir/nine) $(cmp b.b/bigdir/after text && echo same)" "9000000005 same"
    $B/tar -c --zstd -f big.tar.zst bigdir && mkdir b.c && $B/tar -xf big.tar.zst -C b.c && is big-tar-zstd "$(stat -c %s b.c/bigdir/nine) $(wc -c < big.tar.zst | awk '{print ($1 < 20000000) ? "small" : "large"}')" "9000000005 small"
    mkdir zbig; truncate -s 4500000000 zbig/big; echo end >> zbig/big; echo little > zbig/little
    (ulimit -v 300000; $B/zip -qr big.zip zbig) && $R/unzip -tq big.zip > /dev/null && is big-zip-theirs-reads "$($R/unzip -l big.zip | grep -c 4500000004)" 1
    mkdir b.z && (ulimit -v 300000; $B/unzip -q big.zip -d b.z) && is big-zip-round-trip "$(stat -c %s b.z/zbig/big) $(tail -c 4 b.z/zbig/big) $(cat b.z/zbig/little)" "4500000004 end little"
    $R/zip -qr their-big.zip zbig && mkdir b.y && $B/unzip -q their-big.zip -d b.y && is big-unzip-theirs "$(stat -c %s b.y/zbig/big) $(cat b.y/zbig/little)" "4500000004 little"
fi
exit 0
