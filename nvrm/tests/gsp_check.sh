#!/bin/sh
# tests/gsp_check.sh: the start of a card's firmware, its memory and its channels (gsp.c, gsp_mem.c, gsp_chan.c) against others' work, which has to be there:
#   OGK="DIR..."      open-gpu-kernel-modules at 570.144, 570.190 or both: the structures (gsp_abi.h) are NVIDIA's, and
#                     so are the sizes in gsp.c's table
#   TINYGRAD=DIR      its start of the same card, with made-up firmware (which must give tests/gsp_tinygrad.txt and gsp_golden.txt) and
#   FW="DIR..."       with NVIDIA's (scripts/firmware.sh DIR)
#   NVRMTOOL=FILE     nvrmtool: gsp_vadd.h and tests/vadd_cubin.h are what it makes of t/vadd.ptx
# Without one of them, that part is left out, and it says so. CC: for NVIDIA's headers (gcc or clang).
cd "$(dirname "$0")/.." || exit 2
CC=${CC:-gcc}
T=$(mktemp -d) || exit 2
trap 'rm -r "$T"' EXIT
bad=0
[ -n "$OGK" ] || echo "-- layouts: not done (OGK=)"
for d in $OGK; do
    s=$d/src/nvidia
    v=$(sed -n 's/^NVIDIA_VERSION *= *//p' "$d/version.mk")
    set -- $(sed -n "s/.*{\"$v\", \([0-9]*\), \(0x[0-9a-f]*\)}.*/\1 \2/p" gsp.c)
    [ $# = 2 ] || { echo "FAIL gsp.c has no version $v"; bad=1; continue; }
    # nonWprHeapSize is a number in a function that is chosen for the GB202 and its kind
    f=$(sed -n '/ChipHal: GB202 | GB203 | GB205/,/}/s/.*__kgspGetNonWprHeapSize__ = &\(.*\);.*/\1/p' "$s/generated/g_kernel_gsp_nvoc.c" | head -1)
    h=$(sed -n "/NvU32 $f(struct/,/}/s/.*return \([0-9]*\);.*/\1/p" "$s/generated/g_kernel_gsp_nvoc.h")
    [ "$h" = $(($2)) ] || { echo "FAIL $v: nonWprHeapSize is $h, not $(($2))"; bad=1; }
    inc=$(sed -n 's/^CFLAGS += -I *//p' "$s/Makefile" | sed "s#^\$(SRC_COMMON)#$d/src/common#;/^\//!s#^#$s/#;s#^#-I#")
    def=$(sed -n 's/^CFLAGS += \(-D[A-Za-z0-9_=]*\)$/\1/p' "$s/Makefile")
    if $CC -w $inc $def -include "$d/src/common/sdk/nvidia/inc/cpuopsys.h" -I. -DSYSTEM_SIZE="$1" -fsyntax-only tests/gsp_layout.c 2>"$T/err"; then
        echo "ok layouts: as in NVIDIA's $v"
    else
        grep error "$T/err" | head -20
        echo "FAIL layouts: not as in NVIDIA's $v"; bad=1
    fi
done
if [ -n "$NVRMTOOL" ]; then # the first program, as our own assembler makes it
    "$NVRMTOOL" cubin t/vadd.ptx "$T/vadd" >/dev/null && $CC -O2 -o "$T/vadd_check" tests/gsp_vadd.c && "$T/vadd_check" "$T/vadd" || bad=1
else echo "-- gsp_vadd.h: not done (NVRMTOOL=)"; fi
[ -n "$TINYGRAD" ] || { echo "-- tinygrad: not done (TINYGRAD=)"; exit $bad; }
$CC -O2 -shared -fPIC -o "$T/card.so" tests/fakecard.c && $CC -O2 -o "$T/t_gsp" tests/t_gsp.c tests/t_gsp_mem.c tests/t_gsp_chan.c tests/fakecard.c gsp.c gsp_mem.c gsp_chan.c && "$T/t_gsp" firmware "$T/fw" || exit 1
for fw in "$T/fw" $FW; do
    for what in log golden; do
        "$T/t_gsp" $what "$fw" > "$T/ours" && python3 tests/gsp_tinygrad.py "$TINYGRAD" "$T/card.so" "$fw" "$T/theirs" ${what#log} || { cat "$T/ours"; bad=1; continue; }
        "$T/t_gsp" compare "$T/ours" "$T/theirs" || bad=1
        kept=tests/gsp_golden.txt
        [ $what = golden ] || kept=tests/gsp_tinygrad.txt
        [ "$fw" != "$T/fw" ] || cmp "$T/theirs" $kept || bad=1
    done
done
exit $bad
