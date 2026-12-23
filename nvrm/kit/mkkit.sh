#!/bin/sh
# mkkit.sh MICROC MICROS OUT.tar.xz [fake]: all that a machine with a card needs to try nvrm on it, in one file: the programs (static, so
# nothing has to be installed there), cardtest.sh, which README names as the way in, and micros, to be started in a virtual machine that has the card.
# MICROC, MICROS: checkouts of theirs, built (MICROS may be "", then without). MCC=: the compiler (default MICROC/build/lxboot/stage3/mcc). NVIDIA's firmware is not in it.
# fake: the same with nvrm's made-up card in the place of VFIO's, to try the kit itself. CUDA="NAME...": only these of the CUDA programs. JOBS=4
set -e
[ $# -ge 3 ] || { sed -n '2,6s/^# //p' "$0" >&2; exit 2; }
X=$(cd "$1" && pwd); U=${2:+$(cd "$2" && pwd)}; O=$3; FAKE=$4
N=$(cd "$(dirname "$0")/.." && pwd)
MCC=${MCC:-$X/build/lxboot/stage3/mcc}
[ -x "$MCC" ] || { echo "mkkit: $MCC is not there: build microc first (or MCC=)" >&2; exit 1; }
[ -z "$U" ] || [ -d "$U/build/esp" ] || { echo "mkkit: $U/build/esp is not there: build micros first" >&2; exit 1; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
K=$T/cardkit; D=$T/d; W=$T/src
mkdir -p "$K/cuda" "$K/fw" "$D" "$W" "$T/o"
# microc's tree, but with this nvrm in it
(cd "$X" && tar cf - cuda sass libc) | (cd "$W" && tar xf -)
mkdir "$W/nvrm" && (cd "$N" && tar cf - --exclude=./build --exclude=./.git .) | (cd "$W/nvrm" && tar xf -)
cd "$W/nvrm"
OWN="own.c share.c gsp.c gsp_mem.c gsp_chan.c"; BUS=gsp_vfio.c; SERVE=
[ -z "$FAKE" ] || BUS="kit/fake.c tests/fakecard.c" SERVE=-Dserve=fake_serve
F="-static -O2 -I. -I../sass"
S=$(ls ../sass/*.c | grep -v -e /pxdiff.c -e /sasstool.c -e /pxreduce.c -e /pxtool.c -e /remark_tool.c -e /hazard.c)
$MCC -O2 -I. $SERVE -c -o "$T/o/gsptool.o" gsptool.c
$MCC $F -o "$K/nvgsp" "$T/o/gsptool.o" serve.c $OWN $BUS
$MCC $F "-DNVRM_CUBIN_H=\"$W/sass/cubin.h\"" "-DNVRM_SASS_DIR=$W/sass" -o "$K/nvrmtool" nvrmtool.c nvrm.c serve.c $OWN $BUS $S -lm -lpthread
$MCC -static -O2 -o "$K/cardrun" kit/run.c
"$K/nvrmtool" cubin t/vadd.ptx "$K/vadd.cubin" > /dev/null
cp kit/cardtest.sh scripts/firmware.sh "$K/"
# the CUDA programs of microcuda's tests, each with what it must say
cd "$W"
sh cuda/mkcuda.sh "$MCC" "$D" hw > "$T/log" 2>&1 || { tail -5 "$T/log" >&2; exit 1; }
G=$D
if [ -n "$FAKE" ]; then
    MCC=$MCC T=$T/gc sh cuda/tests/gspcard.sh "$D" lib > "$T/log" 2>&1 || { tail -5 "$T/log" >&2; exit 1; }
    G=$D/gspcard; cp "$G"/fw/* "$K/fw/"; : > "$K/fake"
fi
export MCC G K T
one='
n=${0##*/}; n=${n%.*}
a=$(sed -n "1s/.*arch=compute_\([0-9]*a\{0,1\}\),.*/sm_\1/p" "$0")
case $0 in *tests/hw*) a=860;; esac
inc="-isystem $G/cudahw/include"
case $0 in *.cu) inc="$inc -include $G/cudahw/include/mcuda_device.h ${a:+--cuda-arch=$a}";; esac
$MCC -O2 $inc -c "$0" -o "$T/o/$n.o" && $MCC -static -o "$K/cuda/$n" "$T/o/$n.o" "$G/cudahw/lib64/libcudart.a" -lm -lpthread -ldl || { echo "mkkit: $0" >&2; exit 255; }'
for f in cuda/tests/cuda/*.cu; do
    n=$(basename "$f" .cu)
    [ -f "cuda/tests/cuda/$n.exp" ] || continue
    case " ${CUDA:-$n} " in *" $n "*) ;; *) continue;; esac
    cp "cuda/tests/cuda/$n.exp" "$K/cuda/"; echo "$n exp" >> "$K/cuda/list"; echo "$f"
done > "$T/files"
[ -n "$CUDA" ] || for f in cuda/tests/hwgraph/graph.cu cuda/tests/hwpre/pre.c; do
    n=$(basename "$f"); echo "${n%.*} ok" >> "$K/cuda/list"; echo "$f"
done >> "$T/files"
xargs -P "${JOBS:-4}" -n 1 sh -c "$one" < "$T/files"
if [ -n "$U" ]; then
    mkdir "$K/micros" && cp -R "$U/build/esp" "$K/micros/esp" && cp "$U/tools/mfs.py" "$U/tools/mkusb.py" "$K/micros/"
fi
{
    echo "nvrm $(git -C "$N" rev-parse --short HEAD)$(git -C "$N" diff --quiet HEAD || echo +)${FAKE:+, with the made-up card}"
    echo "microc $(git -C "$X" rev-parse --short HEAD)$(git -C "$X" diff --quiet HEAD || echo +)"
    [ -z "$U" ] || echo "micros $(git -C "$U" rev-parse --short HEAD)$(git -C "$U" diff --quiet HEAD || echo +)"
} > "$K/versions"
cat > "$K/README" <<X
Tries an NVIDIA GeForce RTX 50 with nvrm, which starts the card without NVIDIA's driver. As root, in this directory:

    sh cardtest.sh                           which cards there are, and what is in the way; changes nothing
    sh cardtest.sh 0000:01:00.0 --take       takes that card from its driver, tries it, and gives it back

Everything it says is also in cardtest-DATE.log here. It gets NVIDIA's firmware (64 MB) from linux-firmware, unless fw/ has it.
X
(cd "$T" && tar cf - cardkit) | xz -T0 -6 --lzma2=dict=64MiB > "$O.part"
mv "$O.part" "$O"
