#!/bin/sh
# tests/torture/fuzz.sh MCC KIND GEN OUT FIRST COUNT: differential testing with random programs.
#   KIND csmith:  GEN is the csmith binary; CSMITH_RT its run-time headers (csmith.h, safe_math.h)
#   KIND yarpgen: GEN is the yarpgen binary (run with --std=c)
# For each seed FIRST .. FIRST+COUNT-1 a program is generated and built with the reference compilers (REF1, REF2:
# gcc -O0 and clang -O1 by default) and with a sanitizing build (gcc -O1, UBSan and ASan). A program is thrown away
# if a reference does not finish in time, if the references disagree or if a sanitizer speaks: only programs whose
# one result is beyond doubt are used. mcc then builds it at each of LEVELS (static, its own C library) and every
# result must be the references'. One line a seed on stdout:  SEED ok | discard REASON | BUG LEVEL WHAT
# Everything a seed makes stays in OUT/KIND-SEED when it is a BUG; the rest is removed. JOBS programs at a time.
# Generators and programs run without network in a scratch directory, with a time and a memory limit.
set -u
MCC=$1; KIND=$2; GEN=$3; OUT=$4; FIRST=$5; COUNT=$6
: "${JOBS:=8}" "${LEVELS:=O0 O1 O2 O3 O3n}" "${RT:=10}" "${CSMITH_RT:=}" "${GENFLAGS:=}"
HERE=$(cd "$(dirname "$0")" && pwd)
case $MCC in /*) ;; *) MCC=$(pwd)/$MCC ;; esac
mkdir -p "$OUT"
if [ "${FUZZ_ONE:-}" != 1 ]; then
    seq "$FIRST" $((FIRST + COUNT - 1)) |
        FUZZ_ONE=1 JOBS=$JOBS LEVELS="$LEVELS" RT=$RT CSMITH_RT=$CSMITH_RT GENFLAGS="$GENFLAGS" \
            xargs -P "$JOBS" -I{} sh "$HERE/fuzz.sh" "$MCC" "$KIND" "$GEN" "$OUT" {} 1
    exit 0
fi

seed=$FIRST
d=$OUT/$KIND-$seed
mkdir -p "$d"
# sb SECONDS COMMAND...: in $d, no network, limited
sb() {
    t=$1; shift
    if command -v bwrap >/dev/null 2>&1 && command -v systemd-run >/dev/null 2>&1; then
        timeout -k 2 $((t * 6)) systemd-run --user --scope -q -p MemoryMax=2G -p MemorySwapMax=0 -p TasksMax=64 \
            bwrap --unshare-net --ro-bind / / --tmpfs /tmp --dev /dev --proc /proc --bind "$d" /tmp/t --chdir /tmp/t \
            /bin/sh -c "ulimit -t $t; ulimit -c 0; exec \"\$@\"" sh "$@"
    else
        (cd "$d" && ulimit -t "$t" && ulimit -c 0 && exec timeout -k 2 $((t * 6)) "$@")
    fi
}
done_() { # status text; keeps the directory only for a BUG
    echo "$seed $*"
    case $1 in
    BUG) echo "$*" > "$d/verdict" ;;
    *)
        for f in t.c driver.c func.c init.h ref1 ref2 san ref1.out ref2.out san.out san.err gen.err cc.err verdict \
            m.O0 m.O1 m.O2 m.O3 m.O3n m.Os out.O0 out.O1 out.O2 out.O3 out.O3n out.Os cc.O0 cc.O1 cc.O2 cc.O3 cc.O3n cc.Os \
            m.O2f m.O3f m.O3nf out.O2f out.O3f out.O3nf cc.O2f cc.O3f cc.O3nf; do
            rm -f "$d/$f"
        done
        rmdir "$d" 2>/dev/null
        ;;
    esac
    exit 0
}
case $KIND in
csmith)
    # shellcheck disable=SC2086
    sb 30 "$GEN" --seed "$seed" $GENFLAGS > "$d/t.c" 2> "$d/gen.err" || done_ discard generator
    srcs=t.c; inc="-I$CSMITH_RT" ;;
yarpgen)
    # shellcheck disable=SC2086
    sb 30 "$GEN" --std=c --seed="$seed" $GENFLAGS -o . > "$d/gen.err" 2>&1 || done_ discard generator
    srcs="driver.c func.c"; inc="-I." ;;
*) echo "fuzz: unknown kind $KIND" >&2; exit 2 ;;
esac
# shellcheck disable=SC2086
(cd "$d" && ${REF1:-gcc -O0} -w $inc $srcs -o ref1 -lm 2> cc.err) || done_ discard ref1-compile
sb "$RT" ./ref1 > "$d/ref1.out" 2>/dev/null || done_ discard ref1-run
# shellcheck disable=SC2086
(cd "$d" && ${REF2:-clang -O1} -w $inc $srcs -o ref2 -lm 2> cc.err) || done_ discard ref2-compile
sb "$RT" ./ref2 > "$d/ref2.out" 2>/dev/null || done_ discard ref2-run
cmp -s "$d/ref1.out" "$d/ref2.out" || done_ discard references-disagree
if [ "${NOSAN:-}" != 1 ]; then
    # shellcheck disable=SC2086
    (cd "$d" && gcc -O1 -w -fsanitize=undefined,address -fno-sanitize-recover=all $inc $srcs -o san -lm 2> cc.err) || done_ discard san-compile
    # (ASan reserves a great deal of address space: no memory-limited scope here, only the time limit)
    (cd "$d" && ulimit -t $((RT * 4)) && ulimit -c 0 && ASAN_OPTIONS=detect_leaks=0 timeout -k 2 $((RT * 12)) ./san > san.out 2> san.err) || done_ discard sanitizer
    cmp -s "$d/ref1.out" "$d/san.out" || done_ discard sanitizer-output
fi
for lv in $LEVELS; do
    case $lv in
    O3n) fl="-O3 -march=native" ;;
    O3nf) fl="-O3 -march=native -ffast-math" ;;
    O[0123s]f) fl="-${lv%f} -ffast-math" ;; # (the programs are integer ones: fast math must change nothing)
    *) fl="-$lv" ;;
    esac
    # shellcheck disable=SC2086
    (cd "$d" && ulimit -v 8000000 && ulimit -c 0 && timeout -k 2 120 "$MCC" -mno-glibc -std=gnu17 -w $fl $inc $srcs -o m.$lv > cc.$lv 2>&1)
    rc=$?
    if [ $rc = 124 ] || [ $rc = 137 ]; then done_ BUG "$lv" compile-timeout
    elif [ $rc -ge 128 ]; then done_ BUG "$lv" compiler-crash "signal $((rc - 128))"
    elif [ $rc != 0 ]; then done_ BUG "$lv" compile-error "$(grep -m1 . "$d/cc.$lv" | cut -c1-160)"; fi
    sb "$RT" ./m.$lv > "$d/out.$lv" 2>/dev/null
    rc=$?
    if [ $rc = 124 ] || [ $rc = 137 ] || [ $rc = 152 ]; then done_ BUG "$lv" run-timeout
    elif [ $rc != 0 ]; then done_ BUG "$lv" run-exit "$rc"; fi
    cmp -s "$d/ref1.out" "$d/out.$lv" || done_ BUG "$lv" wrong-output "$(head -c 60 "$d/out.$lv" | tr '\n' ' ') want $(head -c 60 "$d/ref1.out" | tr '\n' ' ')"
done
done_ ok
