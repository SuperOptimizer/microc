#!/bin/sh
# tests/torture/one.sh SUITE FILE: one test of another compiler's suite (tests/torture.sh runs this under
# xargs). Prints one line per optimisation level:
#     NAME <tab> LEVEL <tab> STATUS <tab> detail
# STATUS: PASS; SKIP (not for this target, or a test of diagnostics);
#   CFAIL (mcc refused it), CCRASH (mcc died of a signal), CTIMEOUT;
#   RFAIL (wrong exit status or a signal), RTIMEOUT, OUTDIFF (output differs from the suite's).
# Environment (set by torture.sh): MCC, T_ROOT (the suite's directory), T_OUT (scratch), T_LEVELS ("O0 O3"),
# T_SANDBOX (systemd bwrap | bwrap | none), T_HERE (tests/torture).
# The compiled test runs with no network, a read-only file system but its own scratch directory, 2 GB of
# memory, 64 tasks and 10 s of processor time; its source is never executed or sourced.
suite=$1; f=$2
name=${f#"$T_ROOT"/}
key=$(printf %s "$name" | tr '/ ' '__')
out=$T_OUT/$key
mkdir -p "$out"
RT=${T_RUNTIME:-10}
CT=${T_CCTIME:-60}

emit() { printf '%s\t%s\t%s\t%s\n' "$name" "$1" "$2" "$3"; }
all() { for l in $T_LEVELS; do emit "$l" "$1" "$2"; done; exit 0; }

lvflags() {
    case $1 in
    O0) echo "-O0" ;; O1) echo "-O1" ;; O2) echo "-O2" ;; O3) echo "-O3" ;; Os) echo "-Os" ;;
    O3n) echo "-O3 -march=native" ;;
    esac
}

# run CMD...: in the sandbox, stdin from $stdin, stdout to $out/stdout, stderr to $out/stderr
stdin=/dev/null
run() {
    case $T_SANDBOX in
    *bwrap*) set -- bwrap --unshare-all --die-with-parent --new-session --ro-bind / / --tmpfs /tmp --dev /dev --proc /proc \
                 --bind "$out" /tmp/t --chdir /tmp/t /bin/sh -c "ulimit -t $RT; ulimit -c 0; exec \"\$@\"" sh "$@" ;;
    *) set -- /bin/sh -c "cd '$out' && ulimit -t $RT && ulimit -c 0 && exec \"\$@\"" sh "$@" ;;
    esac
    case $T_SANDBOX in
    systemd*) set -- systemd-run --user --scope -q -p MemoryMax=2G -p MemorySwapMax=0 -p TasksMax=64 "$@" ;;
    esac
    timeout -k 2 $((RT * 6)) "$@" <"$stdin" >"$out/stdout" 2>"$out/stderr"
}
# compile LEVEL OUTPUT ARGS...: sets cstat (0, or the status emitted)
compile() {
    if [ -n "$altstd" ]; then
        a=$altstd; altstd=
        (compile1 "$@" >/dev/null) && { altstd=$a; return 0; }
        (compile1 "$@" "$a" >/dev/null) && { altstd=$a; return 0; }
        compile1 "$@"; r=$?; altstd=$a; return $r # (what the first standard said is the reason given)
    fi
    compile1 "$@"
}
compile1() {
    lv=$1; o=$2; shift 2
    # shellcheck disable=SC2046
    (ulimit -v 8000000; ulimit -c 0; exec timeout -k 2 "$CT" "$MCC" -mno-glibc $(lvflags "$lv") "$@" -o "$o") >"$out/cc.$lv.log" 2>&1
    rc=$?
    cstat=0
    [ $rc = 0 ] && return 0
    msg=$(grep -v '^ *$' "$out/cc.$lv.log" | grep -m1 -i 'error\|mcc:\|undefined\|:' | sed "s|$T_ROOT/||g;s|$out/||g;s|${MCC%/*}/||g" | cut -c1-200 | tr '\t' ' ')
    [ -n "$msg" ] || msg=$(head -1 "$out/cc.$lv.log" | cut -c1-200 | tr '\t' ' ')
    if [ $rc = 124 ] || [ $rc = 137 ]; then cstat=CTIMEOUT
    elif [ $rc -ge 128 ]; then cstat=CCRASH; msg="signal $((rc - 128)) $msg"
    else cstat=CFAIL; fi
    emit "$lv" $cstat "$msg"
    return 1
}
# exec_check LEVEL WANT_EXIT [EXPECTED_OUTPUT_FILE [filter]]: run $out/t.$lv
exec_check() {
    lv=$1; want=$2; exp=$3; filt=${4:-cat}
    run "./t.$lv" $runargs
    rc=$?
    if [ $rc = 124 ] || [ $rc = 137 ] || [ $rc = 152 ]; then emit "$lv" RTIMEOUT "exit $rc"; return; fi
    if [ "$want" != any ] && [ $rc != "$want" ]; then emit "$lv" RFAIL "exit $rc"; return; fi
    if [ -n "$exp" ]; then
        if [ "$exp_stderr" = 1 ]; then cat "$out/stdout" "$out/stderr" | $filt >"$out/got.$lv"; else $filt <"$out/stdout" >"$out/got.$lv"; fi
        [ "$exp_exit" = 1 ] && echo "exit $rc" >>"$out/got.$lv"
        if [ "$exp_hash" = 1 ]; then md5sum <"$out/got.$lv" | cut -d' ' -f1 >"$out/got.$lv.md5"; mv "$out/got.$lv.md5" "$out/got.$lv"; fi
        if ! $T_CMP "$exp" "$out/got.$lv" >/dev/null 2>&1; then emit "$lv" OUTDIFF "$(cmp "$exp" "$out/got.$lv" 2>&1 | cut -c1-80 | sed "s|$T_ROOT/||;s|$out/||")"; return; fi
    fi
    emit "$lv" PASS ""
}
T_CMP=${T_CMP:-cmp -s}
runargs=; exp_stderr=0; exp_exit=0; exp_hash=0; altstd=

# ---- GCC's dg directives, as far as a test's meaning needs them ----
FOREIGN='aarch64\|arm[^a-z]\|arm\*\|powerpc\|rs6000\|mips\|s390\|sparc\|ia64\|alpha\|hppa\|m68k\|riscv\|avr\|msp430\|sh-\|sh\*\|nvptx\|xtensa\|cris\|bfin\|pdp11\|vax\|h8300\|loongarch\|darwin\|mingw\|cygwin\|solaris\|vxworks\|hpux\|aix\|nios2\|arc-\|csky\|epiphany\|frv\|ft32\|iq2000\|lm32\|m32c\|m32r\|mcore\|microblaze\|mmix\|mn10300\|moxie\|nds32\|or1k\|pru\|rl78\|rx-\|stormy\|tic6x\|tilegx\|v850\|visium\|bpf\|ilp32\|ia32\|x32\|llp64\|int16\|avr_\|arm_\|freebsd\|netbsd\|openbsd\|dragonfly\|uclibc\|musl\|newlib\|tpf'
# a target selector that names other targets only: not for us
foreign_sel() {
    case $1 in *'!'*) return 1 ;; esac
    printf %s "$1" | grep -q "$FOREIGN" || return 1
    printf %s "$1" | grep -q 'x86_64\|i?86\|x86\|lp64\|\*-\*-linux\|\*-\*-\*\|int128\|int32plus\|size32plus' && return 1
    return 0
}
# selector naming us under "!" (or skip-if naming us)
ours_sel() { printf %s "$1" | grep -q 'x86_64\|i?86-\*\|x86\b\|lp64\|\*-\*-linux\|\*-\*-\*\|int128\|int32plus\|size32plus\|ptr32plus'; }
dg_plan() {
    dflt=$1
    dgdo=$(sed -n 's/.*{ *dg-do  *\([a-z]*\)\(.*\)/\1 \2/p' "$f" | head -1)
    action=${dgdo%% *}; [ -n "$action" ] || action=$dflt
    sel=${dgdo#* }
    case $sel in *target*) foreign_sel "$sel" && all SKIP "dg-do target: $(printf %s "$sel" | cut -c1-60)" ;; esac
    case $sel in *'target { ! '*) : ;; esac
    grep -q 'dg-error\|dg-shouldfail\|dg-excess-errors\|dg-ice' "$f" && all SKIP "diagnostics test (dg-error)"
    if [ "$suite" != gcc-execute ] && [ "$action" != run ] && grep -q 'dg-warning\|dg-bogus\|dg-message\|dg-note' "$f" && ! grep -q 'main *(' "$f"; then
        all SKIP "diagnostics test (dg-warning)"; fi
    req=$(sed -n 's/.*dg-require-effective-target  *\([A-Za-z0-9_]*\).*/\1/p' "$f" | tr '\n' ' ')
    for r in $req; do
        case $r in
        dfp|dfprt|dfp_bid|fixed_point|lto|fopenmp|fopenacc|fgraphite|profiling|split_stack|ilp32|ia32|x32|llp64|int16|avr_*|arm*|aarch64*|powerpc*|ppc*|mips*|s390*|sparc*|riscv*|vxworks*|offload*|cet|ifunc|pie|shared|fpic|plugin|sanitizer*|fsanitize*|bitint*|float128|float128x|float64x|float32x|float16|__float128|ibm128|gcov|naked_functions|tls_emulated|strub|analyzer|large_long_double|long_double_ibm*|short_enums|default_packed|pcc_bitfield_type_matters|non_strict_align|keeps_null_pointer_checks|natural_alignment_32|pdp_endian|be|store_merge|vect_*|sync_*|section_anchors|c++*|objc*|stack_size|global_constructor|simulator|masm_intel|cxa_atexit|init_priority|nonlocal_goto_x|run_expensive_tests|freorder|hwaddress*|power10*|vma_equals_lma|symver|weak_undefined|visibility|named_sections|gas|gld|lp64_x)
            all SKIP "dg-require-effective-target $r" ;;
        esac
    done
    # dg-skip-if "" { selector } / dg-require of a foreign thing
    sk=$(sed -n 's/.*{ *dg-skip-if  *"[^"]*"  *\(.*\)/\1/p' "$f" | head -1)
    if [ -n "$sk" ]; then
        case $sk in
        *'!'*|*-O*|*-f*) : ;;
        *) if ours_sel "$sk" && ! printf %s "$sk" | grep -q "$FOREIGN"; then all SKIP "dg-skip-if $(printf %s "$sk" | cut -c1-60)"; fi ;;
        esac
    fi
    dgopts=
    for o in $(sed -n 's/.*{ *dg-options  *"\([^"]*\)" *}.*/\1/p; s/.*{ *dg-additional-options  *"\([^"]*\)" *}.*/\1/p; s/.*{ *dg-\(additional-\)\{0,1\}options  *"\([^"]*\)"  *{ *target.*\(x86_64\|i?86\|lp64\|\*-\*-linux\|\*-\*-\*\|int128\).*/\2/p' "$f" | tr '\n' ' '); do
        case $o in
        -std=*|-ansi|-D*|-U*|-fwrapv|-fno-strict-aliasing|-fno-strict-overflow|-fpermissive|-ffast-math|-fno-builtin*|-fsigned-char|-funsigned-char|-fgnu89-inline|-fno-common|-fcommon|-ffp-contract=*|-pthread|-fno-inline|-fno-math-errno|-ffinite-math-only|-fno-signed-zeros|-fsigned-zeros|-Wno-error=*|-mavx*|-msse*|-mfma|-mbmi*|-mpopcnt|-mf16c|-mlzcnt|-march=*|-include|-I*|-fms-extensions|-fplan9-extensions|-funsigned-bitfields|-fsigned-bitfields|-ftrapv|-fshort-enums|-fpack-struct*|-fexcess-precision=*|-frounding-math|-fno-trapping-math|-fsignaling-nans|-fcx-*|-fopenmp-simd|-ftrack-macro-expansion=*|-fextended-identifiers|-finput-charset=*|-fexec-charset=*|-fchar8_t|-fno-char8_t|-fdollars-in-identifiers|-traditional-cpp|-trigraphs|-pedantic|-pedantic-errors|-w|-lm)
            dgopts="$dgopts $o" ;;
        esac
    done
    # no -std: GCC 15 means gnu23 and still takes old-style definitions there (with a warning), which mcc
    # (as clang) does not: such a test is compiled as gnu17, and as gnu23 if that is refused
    altstd=
    case " $dgopts " in *" -std="*|*" -ansi "*) : ;; *) dgopts="-std=gnu17 $dgopts"; altstd=-std=gnu23 ;; esac
    case " $dgopts " in *" -fshort-enums "*|*" -fpack-struct"*|*" -ftrapv "*|*" -traditional-cpp "*|*" -fexec-charset="*|*" -finput-charset="*)
        all SKIP "option not provided: $dgopts" ;; esac
    extra=
    for s in $(sed -n 's/.*{ *dg-additional-sources  *"\([^"]*\)".*/\1/p' "$f"); do extra="$extra $(dirname "$f")/$s"; done
}
dg_test() {
    dg_plan "$1"
    for lv in $T_LEVELS; do
        case $action in
        run)
            # shellcheck disable=SC2086
            compile "$lv" "$out/t.$lv" $dgopts -w "$f" $extra $more -lm || continue
            exec_check "$lv" 0 ;;
        link)
            # shellcheck disable=SC2086
            compile "$lv" "$out/t.$lv" $dgopts -w "$f" $extra $more -lm && emit "$lv" PASS "" ;;
        preprocess)
            # shellcheck disable=SC2086
            compile "$lv" "$out/t.$lv.i" $dgopts -w -E "$f" && emit "$lv" PASS "" ;;
        *)
            # shellcheck disable=SC2086
            compile "$lv" "$out/t.$lv.o" $dgopts -w -c "$f" && emit "$lv" PASS "" ;;
        esac
    done
}

# mcc without -std is GNU C89 (restrict is no keyword); the suites that name no standard were written for
# a compiler that defaults to C11 or C17 and still takes implicit declarations
STD="-std=gnu17 -fpermissive"
more=
case $suite in
gcc-execute) dg_test run ;;
gcc-ieee) more="-fno-fast-math"; dg_test run ;;
gcc-builtins)
    d=$(dirname "$f"); b=$(basename "$f" .c)
    more="$d/$b-lib.c $d/lib/main.c"; dg_test run ;;
gcc-compile|gcc-dg|gcc-dg-torture|gcc-c-common) dg_test compile ;;
c-testsuite)
    tags=$(cat "$f.tags" 2>/dev/null)
    for lv in $T_LEVELS; do
        compile "$lv" "$out/t.$lv" $STD -w "$f" -lm || continue
        exec_check "$lv" 0 "$f.expected"
    done ;;
tcc-tests2)
    b=$(basename "$f" .c); d=$(dirname "$f")
    [ -f "$d/$b.expect" ] || all SKIP "no .expect"
    case $b in
    60_errors_and_warnings|96_nodata_wanted|125_atomic_misc|126_bound_global|112_backtrace|113_btdll|114_bound_signal|115_bound_setjmp|116_bound_setjmp2|117_builtins|122_vla_reuse|128_run_atexit|34_array_assignment|98_al_ax_extend|99_fastcall|106_versym|108_constructor|120_alias|127_asm_goto|85_asm-outside-function|124_atomic_counter|95_bitfields_ms|136_atomic_gcc_style)
        case $b in 60_*|96_*|125_*|126_*|112_*|113_*|114_*|115_*|116_*|122_*|128_*|34_*|98_*|99_*|106_*) all SKIP "tcc-specific (its Makefile's SKIP / -run / -b / -dt / i386)" ;; esac ;;
    esac
    fl=; exp_stderr=1
    T_CMP="diff -b" # (as its Makefile compares; the file's name in a message is the bare name there)
    tccfilt() { sed "s|$d/||g"; }
    case $b in
    46_grep) runargs='[^* ]*[:a:d]*hello*[:a:d]*hello* 46_grep.c'; cp "$f" "$out/46_grep.c" ;;
    31_args) runargs="arg1 arg2 arg3 arg4 arg5" ;;
    76_dollars_in_identifiers) fl=-fdollars-in-identifiers ;;
    22_floating_point|24_math_library) fl=-lm ;;
    esac
    for lv in $T_LEVELS; do
        # shellcheck disable=SC2086
        compile "$lv" "$out/t.$lv" $STD -w -I"$d" -I"$d/.." $fl "$f" -lm -pthread || continue
        exec_check "$lv" any "$d/$b.expect" tccfilt
    done ;;
tcc-pp)
    b=${f##*/}; b=${b%.*}; d=$(dirname "$f")
    for lv in $T_LEVELS; do
        [ "$lv" = O0 ] || { emit "$lv" SKIP "preprocessor only"; continue; }
        "$MCC" -mno-glibc -E -P "$f" >"$out/pp.out" 2>&1
        if diff -B -b "$d/$b.expect" "$out/pp.out" >/dev/null 2>&1; then emit "$lv" PASS ""; else emit "$lv" OUTDIFF "diff -B -b $b.expect"; fi
    done ;;
chibicc)
    d=$(dirname "$f")
    for lv in $T_LEVELS; do
        compile "$lv" "$out/t.$lv" $STD -w -I"$d" "$f" -xc "$d/common" -lm -pthread || continue
        exec_check "$lv" 0
    done ;;
8cc)
    d=$(dirname "$f")
    case ${f##*/} in testmain.c) all SKIP "the suite's main" ;; esac
    for lv in $T_LEVELS; do
        compile "$lv" "$out/t.$lv" $STD -w -I"$d" "$f" "$d/testmain.c" -lm || continue
        exec_check "$lv" 0
    done ;;
lcc)
    d=$(dirname "$f"); b=$(basename "$f" .c)
    exp=$T_ROOT/x86/linux/tst/$b.1bk
    [ -f "$exp" ] || all SKIP "no expected output"
    [ -f "$d/$b.0" ] && stdin=$d/$b.0
    for lv in $T_LEVELS; do
        compile "$lv" "$out/t.$lv" -std=gnu89 -w "$f" -lm || continue
        exec_check "$lv" any "$exp"
    done ;;
llvm-*)
    d=$(dirname "$f"); b=${f##*/}; b=${b%.c}
    exp=$d/$b.reference_output
    [ -f "$exp" ] || all SKIP "no reference output"
    exp_exit=1; exp_stderr=1
    fl=
    [ -f "$d/$b.reference_output.small" ] && { exp=$d/$b.reference_output.small; fl=-DSMALL_PROBLEM_SIZE; }
    case $name in *Polybench*) [ -z "$fl" ] || fl="$fl -DSMALL_DATASET"; fl="$fl -I$T_ROOT/Benchmarks/Polybench/utilities -DPOLYBENCH_DUMP_ARRAYS -DFP_ABSTOLERANCE=1e-5 -DFMA_DISABLED=1" ;; esac
    case $name in */Vector/AVX512*)
        grep -q avx512bw /proc/cpuinfo || all SKIP "no AVX-512 on this machine"
        # (their build passes -fms-extensions, for __int64 and __declspec(align(n)))
        fl="$fl -mavx512f -mavx512bw -mavx512dq -mavx512vl -D__int64=long -D__declspec(x)=__attribute__((x)) -Dalign=aligned" ;;
    esac
    # the arguments their build runs the program with (RUN_OPTIONS in the directory's Makefile; read, never run)
    case $name in */SignlessTypes/*) runargs=31415926 ;; esac
    T_CMP="sh $T_HERE/fpcmp.sh"
    # (benchmarks: some run for most of a minute, with any compiler)
    case $suite in llvm-bench) RT=${T_RUNTIME:-90} ;; esac
    # the reference is the MD5 of the output where their build says so (HASH_PROGRAM_OUTPUT in CMakeLists.txt; read, never run)
    if grep -q 'HASH_PROGRAM_OUTPUT' "$d/CMakeLists.txt" 2>/dev/null; then exp_hash=1; T_CMP="cmp -s"; fi
    for lv in $T_LEVELS; do
        # shellcheck disable=SC2086
        compile "$lv" "$out/t.$lv" $STD -w -I"$d" -I"$d/.." $fl "$f" -lm -pthread || continue
        exec_check "$lv" any "$exp"
    done ;;
*) echo "one.sh: unknown suite $suite" >&2; exit 2 ;;
esac
exit 0
