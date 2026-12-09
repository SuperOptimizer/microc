#!/bin/sh
# Test harness. usage: tests/run.sh path/to/mcc
#   The files of tests/pp, tests/c (each with all its variants: plain, -flto, -Os, -O3, a profile), tests/c99 and
#   tests/c89 are tested J at a time (default: the CPUs; J=1 one at a time), each file in a process of its own
#   (tests/run.sh MCC --unit KIND FILE), its variants in turn. The counts are the same at any J; the failures are
#   printed together at the end, sorted.
MCC=$1
OUT=build/test
mkdir -p "$OUT"
RES=$OUT/res # a file a unit: "ok" a line for each pass, "FAIL: ..." for each failure
pass=0
fail=0
skipped=0
U=main

ok() { echo ok >>"$RES/$U"; }
bad() { echo "FAIL: $1" >>"$RES/$U"; }

# ---- the units: one file of a directory, each a section of the old serial run ----
u_pp() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    "$MCC" -E "$src" >"$OUT/pp_$name.out" 2>&1
    if cmp -s "$OUT/pp_$name.out" "tests/pp/$name.expect"; then ok; else bad "pp-$name"; fi
}
u_c() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    if ! "$MCC" -o "$OUT/$name" "$src" 2>"$OUT/$name.err"; then
        bad "$name (compile)"; return
    fi
    { "$OUT/$name"; echo "exit $?"; } >"$OUT/$name.out" 2>/dev/null
    if cmp -s "$OUT/$name.out" "tests/c/$name.expect"; then ok; else bad "$name (output)"; fi
}
u_c99() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    if ! "$MCC" -std=iso9899:1999 -o "$OUT/c99_$name" "$src" 2>"$OUT/c99_$name.err"; then
        bad "c99-$name (compile)"; return
    fi
    { "$OUT/c99_$name"; echo "exit $?"; } >"$OUT/c99_$name.out" 2>/dev/null
    if cmp -s "$OUT/c99_$name.out" "tests/c99/$name.expect"; then ok; else bad "c99-$name (output)"; fi
}
u_c89() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    if ! "$MCC" -std=gnu89 -w -o "$OUT/c89_$name" "$src" 2>"$OUT/c89_$name.err"; then
        bad "c89-$name (compile)"; return
    fi
    { "$OUT/c89_$name"; echo "exit $?"; } >"$OUT/c89_$name.out" 2>/dev/null
    if cmp -s "$OUT/c89_$name.out" "tests/c89/$name.expect"; then ok; else bad "c89-$name (output)"; fi
}
u_lto() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    if ! "$MCC" -flto -o "$OUT/${name}_lto" "$src" 2>"$OUT/$name.err"; then
        bad "$name (lto compile)"; return
    fi
    { "$OUT/${name}_lto"; echo "exit $?"; } >"$OUT/${name}_lto.out" 2>/dev/null
    if cmp -s "$OUT/${name}_lto.out" "tests/c/$name.expect"; then ok; else bad "$name (lto output)"; fi
}
u_os() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    if ! "$MCC" -Os -o "$OUT/${name}_os" "$src" 2>"$OUT/$name.err"; then
        bad "$name (-Os compile)"; return
    fi
    { "$OUT/${name}_os"; echo "exit $?"; } >"$OUT/${name}_os.out" 2>/dev/null
    if cmp -s "$OUT/${name}_os.out" "tests/c/$name.expect"; then ok; else bad "$name (-Os output)"; fi
}
u_o3() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    for flags in "-O3" "-O3 -flto" "-O3 -ffast-math"; do
        if ! "$MCC" $flags -o "$OUT/${name}_o3" "$src" 2>"$OUT/$name.err"; then
            bad "$name ($flags compile)"; continue
        fi
        { "$OUT/${name}_o3"; echo "exit $?"; } >"$OUT/${name}_o3.out" 2>/dev/null
        if cmp -s "$OUT/${name}_o3.out" "tests/c/$name.expect"; then ok; else bad "$name ($flags output)"; fi
    done
}
u_prof() {
    src=$1
    [ -f "$src" ] || return
    name=$(basename "$src" .c)
    rm -f "$OUT/$name.prof"
    if ! "$MCC" -fprofile-generate -o "$OUT/${name}_pg" "$src" 2>"$OUT/$name.err"; then
        bad "$name (profile-generate compile)"; return
    fi
    { MCC_PROFILE="$OUT/$name.prof" "$OUT/${name}_pg"; echo "exit $?"; } >"$OUT/${name}_pg.out" 2>/dev/null
    if cmp -s "$OUT/${name}_pg.out" "tests/c/$name.expect"; then ok; else bad "$name (instrumented output)"; fi
    [ -f "$OUT/$name.prof" ] || return # the program did not leave through exit
    for flags in "" "-flto"; do
        if ! "$MCC" $flags "-fprofile-use=$OUT/$name.prof" -o "$OUT/${name}_pu" "$src" 2>"$OUT/$name.err"; then
            bad "$name (profile-use $flags compile)"; continue
        fi
        { "$OUT/${name}_pu"; echo "exit $?"; } >"$OUT/${name}_pu.out" 2>/dev/null
        if cmp -s "$OUT/${name}_pu.out" "tests/c/$name.expect"; then ok; else bad "$name (profile-use $flags output)"; fi
    done
}
# a C test: every variant
u_call() { u_c "$1"; u_lto "$1"; u_os "$1"; u_o3 "$1"; u_prof "$1"; }
if [ "${2:-}" = --unit ]; then
    U=$3.$(basename "$4" .c)
    u_$3 "$4"
    exit 0
fi
rm -rf "$RES"
mkdir -p "$RES"
# skip COUNT what and why: tests that this machine cannot run are said and counted, never taken for passed
skip() { n=$1; shift; skipped=$((skipped + n)); echo "SKIP: $*"; }
# the Mach-O writer, mcc's Mach-O linker and the arm64 assembler are checked against an arm64 Mac's own tools
# (running the executable, codesign, cc, otool): only there
MAC=0
[ "$(uname -s)-$(uname -m)" = Darwin-arm64 ] && MAC=1
# an x86-64 Linux with mcc's C library beside mcc: the static link with mcc's own linker can be tested too
LXLIBC=0
[ "$(uname -s)-$(uname -m)" = Linux-x86_64 ] && [ -f "$(dirname "$MCC")/linux-x64/lib/libc.a" ] && LXLIBC=1

# expect_exit name want command...
expect_exit() {
    name=$1; want=$2; shift 2
    "$@" >/dev/null 2>&1
    got=$?
    if [ "$got" = "$want" ]; then ok; else bad "$name (exit $got, want $want)"; fi
}

# --- Mach-O executable writer ---
if [ $MAC = 1 ]; then
    if "$MCC" --test-exe "$OUT/exe42"; then expect_exit exe42 42 "$OUT/exe42"; else bad "exe42 (not written)"; fi
    if "$MCC" --test-exe "$OUT/exe42d" data; then expect_exit exe42-data 42 "$OUT/exe42d"; else bad "exe42-data (not written)"; fi
    expect_exit exe42-codesign 0 codesign -v "$OUT/exe42"
    expect_exit exe42d-codesign 0 codesign -v "$OUT/exe42d"
else
    # (the writer still has to write them: that much is checked anywhere)
    expect_exit exe42-written 0 "$MCC" --test-exe "$OUT/exe42"
    expect_exit exe42-data-written 0 "$MCC" --test-exe "$OUT/exe42d" data
    skip 4 "exe42, exe42-data, exe42-codesign, exe42d-codesign: arm64 Mach-O executables run and are verified by codesign on an arm64 Mac only"
fi

# --- Linker, fed with objects from the host compiler ---
if [ $MAC != 1 ]; then
    skip 6 "ld-objects, ld-rewritten, ld-rewritten-nm, ld-host-accepts, ld-host-linked, ld-undefined: mcc ld links arm64 Mach-O objects, which this machine's cc does not make (ELF links: tests/x64.sh, tests/dyn.sh)"
elif [ -d tests/ld ]; then
    for f in a b lib1 lib2 lib3; do
        cc -c -O1 -fcommon -o "$OUT/ld_$f.o" "tests/ld/$f.c" || bad "ld (host cc $f)"
    done
    rm -f "$OUT/ld_lib.a"
    ar rcs "$OUT/ld_lib.a" "$OUT/ld_lib1.o" "$OUT/ld_lib2.o" "$OUT/ld_lib3.o" 2>/dev/null
    "$MCC" ld -o "$OUT/ld1" "$OUT/ld_a.o" "$OUT/ld_b.o" "$OUT/ld_lib.a" && expect_exit ld-objects 42 "$OUT/ld1"
    # round trip: rewrite each object with our writer, link the copies
    for f in a b; do "$MCC" ld --rewrite -o "$OUT/ld_$f.rw.o" "$OUT/ld_$f.o"; done
    "$MCC" ld -o "$OUT/ld2" "$OUT/ld_a.rw.o" "$OUT/ld_b.rw.o" "$OUT/ld_lib.a" && expect_exit ld-rewritten 42 "$OUT/ld2"
    expect_exit ld-rewritten-nm 0 nm "$OUT/ld_a.rw.o"
    # our objects must also be acceptable to the system linker
    expect_exit ld-host-accepts 0 cc -o "$OUT/ld3" "$OUT/ld_a.rw.o" "$OUT/ld_b.rw.o" "$OUT/ld_lib1.o" "$OUT/ld_lib2.o"
    expect_exit ld-host-linked 42 "$OUT/ld3"
    expect_exit ld-undefined 1 "$MCC" ld -o "$OUT/ld4" "$OUT/ld_a.o"
fi

# --- Assembler: encodings must match the host assembler ---
[ $MAC = 1 ] || skip "$(ls tests/as/*.s 2>/dev/null | wc -l | tr -d ' ')" "as-*: the arm64 encodings are compared with an arm64 Mac's assembler through otool (x86-64: tests/x64as.sh)"
for src in tests/as/*.s; do
    [ $MAC = 1 ] || break
    [ -f "$src" ] || continue
    name=$(basename "$src" .s)
    "$MCC" as -o "$OUT/as_$name.o" "$src" && cc -c -o "$OUT/as_$name.ref.o" "$src"
    otool -t "$OUT/as_$name.o" | tail -n +2 >"$OUT/as_$name.txt"
    otool -t "$OUT/as_$name.ref.o" | tail -n +2 >"$OUT/as_$name.ref.txt"
    if cmp -s "$OUT/as_$name.txt" "$OUT/as_$name.ref.txt"; then ok; else bad "as-$name"; fi
done

# --- Preprocessor (tests/pp/NAME.c with NAME.expect, verified against the host cpp), C execute tests (tests/c/NAME.c with
# NAME.expect: stdout, then "exit N"; and each again with -flto, -Os, -O3 / -O3 -flto / -O3 -ffast-math, and with a profile:
# instrumented, then rebuilt from the counts), the same in C99 mode (-std=iso9899:1999, tests/c99: what depends on the
# standard) and in GNU C89 mode (-std=gnu89, tests/c89: what C99 and C23 took away): J at a time ---
J=${J:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}
{
    for s in tests/c/*.c; do [ -f "$s" ] && echo "call $s"; done
    for s in tests/pp/*.c; do [ -f "$s" ] && echo "pp $s"; done
    for s in tests/c99/*.c; do [ -f "$s" ] && echo "c99 $s"; done
    for s in tests/c89/*.c; do [ -f "$s" ] && echo "c89 $s"; done
} | xargs -P "$J" -L 1 sh "$0" "$MCC" --unit




# --- Link-time optimisation: several files at once ---
# --- Sums of products rounded once (fmadd), and switches without jump tables ---
for t in "fma -ffp-contract=fast" "switch -fno-jump-tables"; do
    name=${t%% *}; flags=${t#* }
    if "$MCC" $flags -o "$OUT/${name}_fl" "tests/c/$name.c" 2>"$OUT/$name.err"; then
        { "$OUT/${name}_fl"; echo "exit $?"; } >"$OUT/${name}_fl.out" 2>/dev/null
        if cmp -s "$OUT/${name}_fl.out" "tests/c/$name.expect"; then ok; else bad "$name ($flags output)"; fi
    else
        bad "$name ($flags compile)"
    fi
done
if [ -d tests/lto ]; then
    # in one go
    "$MCC" -flto -o "$OUT/lto1" tests/lto/a.c tests/lto/b.c tests/lto/c.c && "$OUT/lto1" >"$OUT/lto1.out"
    if cmp -s "$OUT/lto1.out" tests/lto/expect; then ok; else bad "lto (one command)"; fi
    # through object files and an archive, mixed with an ordinary object
    for f in a c; do "$MCC" -flto -c -o "$OUT/lto_$f.o" "tests/lto/$f.c"; done
    "$MCC" -c -o "$OUT/lto_b.o" tests/lto/b.c
    rm -f "$OUT/lto_c.a"
    # (mcc ar writes a Mac's archive, mcc elf ar an ELF system's, with the index its linker asks for)
    if [ "$(uname -s)" = Darwin ]; then "$MCC" ar "$OUT/lto_c.a" "$OUT/lto_c.o"; else "$MCC" elf ar rcs "$OUT/lto_c.a" "$OUT/lto_c.o"; fi
    : >"$OUT/lto2.out"
    "$MCC" -o "$OUT/lto2" "$OUT/lto_a.o" "$OUT/lto_b.o" "$OUT/lto_c.a" && "$OUT/lto2" >"$OUT/lto2.out"
    if cmp -s "$OUT/lto2.out" tests/lto/expect; then ok; else bad "lto (objects)"; fi
    if [ $LXLIBC = 1 ]; then
        # the same two, static, with mcc's C library and its own linker (the -flto objects went to that linker
        # uncompiled: main was at address 0)
        : >"$OUT/lto3.out"; : >"$OUT/lto4.out"
        "$MCC" -mno-glibc -flto -o "$OUT/lto3" tests/lto/a.c tests/lto/b.c tests/lto/c.c && "$OUT/lto3" >"$OUT/lto3.out"
        if cmp -s "$OUT/lto3.out" tests/lto/expect; then ok; else bad "lto (one command, static)"; fi
        "$MCC" -mno-glibc -o "$OUT/lto4" "$OUT/lto_a.o" "$OUT/lto_b.o" "$OUT/lto_c.a" && "$OUT/lto4" >"$OUT/lto4.out"
        if cmp -s "$OUT/lto4.out" tests/lto/expect; then ok; else bad "lto (objects, static)"; fi
        if nm "$OUT/lto3" | grep -q unused; then bad "lto (dead functions kept, static)"; else ok; fi
    else
        skip 3 "lto (static): the static link with mcc's linker is for x86-64 Linux with its C library built (make x64)"
    fi
    # functions nothing refers to are left out
    if nm "$OUT/lto1" | grep -q unused; then bad "lto (dead functions kept)"; else ok; fi
fi

cat "$RES"/* | grep '^FAIL' | sort
pass=$(cat "$RES"/* | grep -c '^ok$')
fail=$(cat "$RES"/* | grep -c '^FAIL')
echo "$pass passed, $fail failed, $skipped skipped"
[ "$fail" = 0 ]
