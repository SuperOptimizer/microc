#!/bin/sh
# tests/torture.sh MCC DIR [SUITE...]: other compilers' test suites against mcc (x86-64 Linux, mcc's own C
# library, static). DIR is where tests/torture/fetch.sh put them; a suite that is not there is skipped.
# Each test is compiled at every level of LEVELS (default "O0 O3"; NIGHTLY=1: O0 O1 O2 O3 Os O3n, O3n being
# -O3 -march=native) and run in a sandbox (tests/torture/one.sh). The results go to OUT/<suite>.res and are
# compared with tests/torture/expect/<suite>: every test that does not pass at every level is listed there
# with a category and a reason, and anything that differs from the list (a new failure, or a listed test
# that passes now) is reported and fails the run.
# Scope. The lists are not a to-do list. mcc is to be correct, and complete for what its own programs are written in
# (C23 and CUDA C, optimised, with fast math) and for what the root file system is built from; a failure of category a
# is a bug to fix. What is left out on purpose stays listed, by intent: nested functions, _Complex integers, asm goto,
# __builtin_shuffle and the long tail of GCC's builtins (-fno-builtin-NAME among them), _FloatN and decimal types,
# _BitInt, the attributes hardbool, ms_struct and scalar_storage_order, GNU89 extern inline, the spacing of tcc's -E
# output, and tests of what GCC's optimiser folds (link_error and friends) or of the floating-point environment.
#   suites: gcc-execute gcc-ieee gcc-builtins gcc-compile gcc-dg gcc-dg-torture c-testsuite tcc-tests2 tcc-pp
#           chibicc 8cc lcc llvm-unit llvm-regression llvm-bench llvm-torture
#   JOBS (8), LEVELS, NIGHTLY, OUT (build/torture), ONLY (a grep pattern on test names), UPDATE=1 (print the
#   expectation lines for what differs instead of failing)
MCC=$(realpath "$1"); D=$(realpath "${2:-.}"); shift 2
HERE=$(cd "$(dirname "$0")" && pwd)/torture
OUT=${OUT:-build/torture}; mkdir -p "$OUT"; OUT=$(realpath "$OUT")
JOBS=${JOBS:-8}
LEVELS=${LEVELS:-O0 O3}; [ -n "$NIGHTLY" ] && LEVELS="O0 O1 O2 O3 Os O3n"
[ $# -gt 0 ] || set -- gcc-execute gcc-ieee gcc-builtins gcc-compile gcc-dg gcc-dg-torture c-testsuite tcc-tests2 tcc-pp chibicc 8cc lcc llvm-unit llvm-regression llvm-bench llvm-torture
[ "$(uname -s)-$(uname -m)" = Linux-x86_64 ] || { echo "torture: skipped (runs on x86-64 Linux)"; exit 0; }
[ -f "$(dirname "$MCC")/linux-x64/lib/libc.a" ] || { echo "torture: skipped (no linux-x64 C library beside $MCC: make x64)"; exit 0; }

SB=none
if bwrap --unshare-all --ro-bind / / --tmpfs /tmp --dev /dev --proc /proc /bin/true 2>/dev/null; then SB=bwrap; fi
if systemd-run --user --scope -q -p MemoryMax=2G /bin/true 2>/dev/null; then SB="systemd $SB"; fi
case $SB in *bwrap*) : ;; *) echo "torture: no bubblewrap here: tests run with resource limits only" ;; esac

first() { for x in "$D"/$1; do [ -d "$x" ] && { echo "$x"; return; }; done; }
G=$(first 'gcc-*'); L=$(first 'llvm-test-suite-*'); L=${L:+$L/SingleSource}
rc=0
for s; do
    case $s in
    gcc-execute) root=$G; list="$G/gcc.c-torture/execute/*.c" ;;
    gcc-ieee) root=$G; list="$G/gcc.c-torture/execute/ieee/*.c" ;;
    gcc-builtins) root=$G; list=$(ls "$G"/gcc.c-torture/execute/builtins/*.c 2>/dev/null | grep -v -- '-lib\.c$') ;;
    gcc-compile) root=$G; list="$G/gcc.c-torture/compile/*.c" ;;
    gcc-dg) root=$G; list="$G/gcc.dg/c90-*.c $G/gcc.dg/c99-*.c $G/gcc.dg/c11-*.c $G/gcc.dg/c17-*.c $G/gcc.dg/c23-*.c $G/gcc.dg/c2y-*.c" ;;
    gcc-dg-torture) root=$G; list="$G/gcc.dg/torture/*.c" ;;
    c-testsuite) root=$(first 'c-testsuite-*'); list="$root/tests/single-exec/*.c" ;;
    tcc-tests2) root=$(first 'tcc-*'); list="$root/tests/tests2/*.c" ;;
    tcc-pp) root=$(first 'tcc-*'); list="$root/tests/pp/*.c $root/tests/pp/*.S" ;;
    chibicc) root=$(first 'chibicc-*'); list="$root/test/*.c" ;;
    8cc) root=$(first '8cc-*'); list="$root/test/*.c" ;;
    lcc) root=$(first 'lcc-*'); list="$root/tst/*.c" ;;
    llvm-unit) root=$L; list=$(find "$L/UnitTests" -name '*.c' 2>/dev/null | grep -v '/AArch64/\|/Mips/\|/ObjC\|/Matrix/\|/LoongArch/\|/LASX/\|/LSX/\|/HVX/\|/Altivec/\|/NEON/\|/RISCV/\|/PowerPC/' | sort) ;;
    llvm-regression) root=$L; list=$(find "$L/Regression/C" -name '*.c' 2>/dev/null | grep -v gcc-c-torture | sort) ;;
    llvm-torture) root=$L; list="$L/Regression/C/gcc-c-torture/execute/*.c $L/Regression/C/gcc-c-torture/execute/ieee/*.c" ;;
    llvm-bench) root=$L; list=$(find "$L/Benchmarks" -name '*.c' 2>/dev/null | grep -v '/utilities/' | sort) ;;
    *) echo "torture: unknown suite $s"; rc=1; continue ;;
    esac
    case $root in ''|/SingleSource) echo "torture: $s: skipped (not fetched under $D: tests/torture/fetch.sh)"; continue ;; esac
    res=$OUT/$s.res
    # shellcheck disable=SC2086
    ls $list 2>/dev/null | { if [ -n "$ONLY" ]; then grep -e "$ONLY"; else cat; fi; } >"$OUT/$s.list"
    [ -s "$OUT/$s.list" ] || { echo "torture: $s: skipped (no tests under $root)"; continue; }
    MCC=$MCC T_ROOT=$root T_OUT=$OUT/$s.d T_LEVELS=$LEVELS T_SANDBOX=$SB T_HERE=$HERE \
        xargs -P "$JOBS" -n 1 sh "$HERE/one.sh" "$s" <"$OUT/$s.list" | LC_ALL=C sort >"$res"
    # the summary, and the comparison with the expectations
    awk -F'\t' -v suite="$s" -v levels="$LEVELS" -v EXP="$HERE/expect/$s" -v update="$UPDATE" -v only="$ONLY" '
    BEGIN {
        nl = split(levels, L, " ")
        while ((getline line < EXP) > 0) {
            if (line ~ /^#/ || line == "") continue
            split(line, e, "\t"); want[e[1]] = e[3]; cat[e[1]] = e[2]; why[e[1]] = e[4]
        }
    }
    {
        st = $3; n[$2, st]++; seen[$1] = 1
        if (st == "SKIP") { skip[$1] = $4; next }
        if (st != "PASS") { got[$1] = got[$1] (got[$1] == "" ? "" : ",") st "@" $2; if (!($1 in det)) det[$1] = $4 }
    }
    END {
        for (i = 1; i <= nl; i++) {
            l = L[i]; f = n[l, "CFAIL"] + n[l, "CCRASH"] + n[l, "CTIMEOUT"] + n[l, "RFAIL"] + n[l, "RTIMEOUT"] + n[l, "OUTDIFF"]
            printf "torture: %-16s %-3s  run %4d  pass %4d  fail %4d (compile %d, crash %d, cc-timeout %d, run %d, timeout %d, output %d)  skip %d\n",
                suite, l, n[l, "PASS"] + f, n[l, "PASS"], f, n[l, "CFAIL"], n[l, "CCRASH"], n[l, "CTIMEOUT"], n[l, "RFAIL"], n[l, "RTIMEOUT"], n[l, "OUTDIFF"], n[l, "SKIP"]
        }
        bad = 0
        for (t in seen) {
            g = got[t]; listed = (t in want)
            if (g == (listed ? want[t] : "")) continue
            if (update) { if (g != "") printf "%s\t%s\t%s\t%s\n", t, (t in cat) ? cat[t] : "?", g, (t in why) ? why[t] : det[t]; continue }
            bad++
            if (g == "") printf "torture: %s: %s passes now (listed: %s)\n", suite, t, want[t]
            else printf "torture: %s: %s: %s%s (%s)\n", suite, t, g, listed ? ", listed as " want[t] : ", not listed", det[t]
        }
        if (!only && !update) for (t in want) if (!(t in seen)) { bad++; printf "torture: %s: %s is listed and was not run\n", suite, t }
        exit bad > 0
    }' "$res" || rc=1
done
exit $rc
