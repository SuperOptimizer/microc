#!/bin/sh
# ultra.sh: the kernels of ultra (fp4 tensor-core convolutions and their gradients for sm_120a) as PTX, kept in
# ultra/ as mcc writes them, so that px sees them at every change: they are the code its speed is measured on.
#
#   ultra.sh regen MCC SRC     the texts again from an ultra source tree: SRC/*.cu compiled by MCC (its CUDA
#                              headers beside it: MCC's directory /cudahw/include or /cuda/include)
#   ultra.sh check PXTOOL     every kernel of every text through px (pxtool elf): none may be refused. A text
#                              that calls the device library (elem.ptx: exp, log, round) is skipped: the run
#                              time puts the pieces of the library it needs beside it, pxtool does not.
#                              With ptxas and SASSTOOL=path/to/sasstool: instructions and the sum of stall
#                              counts of each text, ptxas -O3 against ours.
#   ultra.sh same PXTOOL1 PXTOOL2   two builds of pxtool (two compilers) must write the same cubins
#   ultra.sh self MCC [FLAGS]      pxtool built by MCC at -O0 and at -O1, -O2, -O3 (LEVELS): the same cubins
# What runs the kernels and compares results is ultra's own `ultra test` with MCUDA_SASS=own and =driver.
D=$(cd "$(dirname "$0")" && pwd)/ultra
case $1 in
regen)
    MCC=${2:?MCC}; SRC=${3:?SRC}; B=$(dirname "$MCC")
    I=$B/cudahw/include; [ -d "$I" ] || I=$B/cuda/include
    T=$(mktemp -d) || exit 1
    for f in "$SRC"/*.cu; do
        n=$(basename "$f" .cu)
        "$MCC" -O3 -D_GNU_SOURCE -I"$SRC" -isystem "$I" -include "$I/mcuda_device.h" --cuda-arch=1200a --cuda-fast-math --ptx-out="$T/$n.ptx" -c "$f" -o "$T/$n.o" || exit 1
        { echo "// ultra's src/$n.cu as mcc writes it (--cuda-arch=1200a --cuda-fast-math -O3): generated, not edited."
          echo "// Again from a source tree: sass/exp/px/ultra.sh regen MCC SRC"
          cat "$T/$n.ptx"; } > "$D/$n.ptx"
        echo "$n.ptx: $(grep '^\.visible \.entry\|^\.entry' "$D/$n.ptx" | sed 's/(.*//' | sort -u | wc -l) kernels"
    done
    if grep -l "/home/\|/Users/" "$D"/*.ptx; then echo "FAIL: a path in a text"; exit 1; fi
    ;;
check)
    PX=${2:?PXTOOL}; T=$(mktemp -d) || exit 1; bad=0
    for f in "$D"/*.ptx; do
        n=$(basename "$f" .ptx)
        if grep -q "call.*, __mcuda_" "$f"; then echo "SKIP $n: calls the device library"; continue; fi
        want=$(grep '^\.visible \.entry\|^\.entry' "$f" | sed 's/(.*//' | sort -u | wc -l)
        if "$PX" elf "$T/$n.cubin" "$f" > "$T/$n.log" 2>&1; then
            got=$(grep -c "instructions, " "$T/$n.log")
            line="ok   $n: $got kernels of $want"
            [ "$got" -ge "$want" ] || { line="FAIL $n: $got kernels of $want"; bad=1; }
            if [ -n "$SASSTOOL" ] && command -v ptxas > /dev/null && ptxas -arch=sm_120a -O3 -o "$T/$n.O3.cubin" "$f" > /dev/null 2>&1; then
                st() { "$SASSTOOL" dis "$1" | awk 'match($0, /:S[0-9][0-9]/) { n++; s += substr($0, RSTART + 2, 2) } END { printf "%d instructions, stall %d", n, s }'; }
                line="$line; ptxas $(st "$T/$n.O3.cubin"); ours $(st "$T/$n.cubin")"
            fi
            echo "$line"
        else
            echo "FAIL $n: $(tail -1 "$T/$n.log")"; bad=1
        fi
    done
    exit $bad
    ;;
same)
    # ultra.sh same PXTOOL1 PXTOOL2: two builds of pxtool (two compilers, two optimisation levels) must write the
    # same cubin byte for byte for every text: px has no reason to differ, so a difference is a miscompiled px
    A=${2:?PXTOOL1}; B=${3:?PXTOOL2}; T=$(mktemp -d) || exit 1; bad=0
    for f in "$D"/*.ptx; do
        n=$(basename "$f" .ptx)
        if grep -q "call.*, __mcuda_" "$f"; then continue; fi
        "$A" elf "$T/$n.a.cubin" "$f" > /dev/null 2>&1; "$B" elf "$T/$n.b.cubin" "$f" > /dev/null 2>&1
        if cmp -s "$T/$n.a.cubin" "$T/$n.b.cubin"; then echo "same $n"; else echo "FAIL $n: the two builds' cubins differ"; bad=1; fi
    done
    exit $bad
    ;;
self)
    # ultra.sh self MCC [FLAGS...]: pxtool built from sass/ by MCC (FLAGS: how it finds a C library, default
    # -mglibc) at -O0 and at each of LEVELS (default "-O1 -O2 -O3"): every level's cubins must be the -O0
    # build's, byte for byte, for every text. One command from anywhere: a wrong-code test of the compiler on
    # 30,000 lines that have a checkable output.
    MCC=${2:?MCC}; case $MCC in /*) ;; *) MCC=$(pwd)/$MCC ;; esac; shift 2; FL=${*:--mglibc}; S=$(cd "$D/../../.." && pwd); T=$(mktemp -d) || exit 1; bad=0
    SRC="pxtool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c"
    for o in -O0 ${LEVELS:--O1 -O2 -O3}; do
        (cd "$S" && "$MCC" $FL $o -w -o "$T/px$o" $SRC) || { echo "FAIL self: pxtool does not build at $o"; exit 1; }
    done
    for f in "$D"/*.ptx; do
        n=$(basename "$f" .ptx)
        if grep -q "call.*, __mcuda_" "$f"; then continue; fi
        "$T/px-O0" elf "$T/$n.0.cubin" "$f" > /dev/null 2>&1 || { echo "FAIL $n: the -O0 build refuses it"; bad=1; continue; }
        for o in ${LEVELS:--O1 -O2 -O3}; do
            "$T/px$o" elf "$T/$n.x.cubin" "$f" > /dev/null 2>&1
            if cmp -s "$T/$n.0.cubin" "$T/$n.x.cubin"; then echo "same $n $o"; else echo "FAIL $n: the $o build's cubin is not the -O0 build's"; bad=1; fi
        done
    done
    exit $bad
    ;;
*) sed -n 2,13p "$0"; exit 2;;
esac
