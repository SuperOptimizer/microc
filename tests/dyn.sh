#!/bin/sh
# dyn.sh DIR: dynamic linking for x86-64 Linux with our own linker, C library (libc.so) and loader
# (ld-mcc-x86_64.so.1, which is libc.so): the programs of tests/dyn built by DIR/mcc and run on this machine,
# which must be an x86-64 Linux. NAME.expect is what a program prints, with its status ("exit N") as the last line.
# Each program is built in several "worlds" and must print the same in all of them:
#   static    one static executable from all the sources (where the test does not need a loader)
#   dynamic   shared objects (-fPIC -shared) and an executable at a fixed address, not position-independent
#   pie       the same with the executable loadable anywhere (-pie)
#   picpie    and compiled -fPIC as well
#   staticpie -static-pie: one static executable that is loadable anywhere
#   gcc       the machine's gcc and GNU C library, as an oracle for the expectations: only if there is a gcc, never
#             needed, and nothing of it is linked into or run with what mcc builds (ORACLE=0 leaves it out;
#             UPDATE=1 writes the .expect files from it)
# Then, by mcc alone: the loader run as a command, search paths, errors, a static program that loads a shared
# object, the C and thread tests (tests/c, tests/thr) linked dynamically and as -static-pie, and mcc itself linked dynamically
# building mcc (SELF=0 leaves the last two out: they take the longest).
# On a machine with NVIDIA's driver (a libcuda.so.1 where the loader looks): that library and libnvidia-ml.so.1, which
# are built for the GNU C library, loaded by dlopen from a static, a dynamic and a -fPIC -pie program (tests/dyn/gpu.c);
# no device is touched. GPU=1: cuInit, the devices' names, NVML's count, and a context on the first device with a megabyte
# of its memory set and read back (a few hundred megabytes of device memory for a second, per program).
D=$1
S=tests/dyn
T=build/dyntest
if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
    echo "tests/dyn.sh: this machine is not an x86-64 Linux; nothing run"; exit 0
fi
HERE=$(pwd)
case $D in /*) ;; *) D=$HERE/$D ;; esac
MCC="$D/mcc --target=x86_64-linux-gnu -mno-glibc"
LIB=$D/linux-x64/lib
[ -f $LIB/libc.so ] || { echo "tests/dyn.sh: $LIB/libc.so is not there (make x64)"; exit 1; }
MCC_INTERP=$LIB/ld-mcc-x86_64.so.1; export MCC_INTERP
unset LD_LIBRARY_PATH LD_PRELOAD MCC_DYNAMIC
rm -rf $T; mkdir -p $T
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "FAIL: $1"; }
is() { if [ "$2" = "$3" ]; then ok; else bad "$1: got '$2', want '$3'"; fi; }

so() { out=$1; shift; $XCC $XSO -shared -o $W/$out "$@" -Wl,-rpath,'$ORIGIN' 2>> $W/err || echo "$WORLD: cannot build $out" >> $W/failed; }
exe() { out=$1; shift; $XCC $XEXE -o $W/$out "$@" -Wl,-rpath,'$ORIGIN' 2>> $W/err || echo "$WORLD: cannot build $out" >> $W/failed; }

# the programs with their shared objects, by $XCC, in $W
build_shared() {
    so libbasic.so $S/basic_lib.c
    exe basic $S/basic.c -L$W -lbasic
    so liborder_c.so $S/order_c.c
    so liborder_b.so $S/order_b.c -L$W -lorder_c
    so liborder_a.so $S/order_a.c -L$W -lorder_b -lorder_c
    exe order $S/order.c -L$W -lorder_a -lorder_c
    so libinterpose.so $S/interpose_lib.c
    so libinterpose_sym.so -Wl,-Bsymbolic $S/interpose_sym.c
    so libinterpose_pre.so $S/interpose_pre.c
    exe interpose $S/interpose.c -L$W -linterpose -linterpose_sym
    so libweak.so $S/weak_lib.c
    exe weak $S/weak.c -L$W -lweak
    exe data $S/data.c
    so libtls.so $S/tls_lib.c
    so tls_dl.so $S/tls_dl.c
    exe tls -DTLS_DL='"./tls_dl.so"' $S/tls.c -L$W -ltls -lpthread
    # (the same with the third object reading its offsets from the thread pointer: it gets a place in every thread when loaded)
    so tls_ie.so -ftls-model=initial-exec $S/tls_dl.c
    exe tlsie -DTLS_DL='"./tls_ie.so"' $S/tls.c -L$W -ltls -lpthread
    so dl_one.so $S/dl_one.c
    so dl_two.so $S/dl_two.c $W/dl_one.so
    exe dl -rdynamic -DDL_ONE='"./dl_one.so"' -DDL_TWO='"./dl_two.so"' $S/dl.c
}

# one program run in $W: its output and status against NAME.expect ($2: another name for the expectation, $3...: environment)
run() {
    t=$1; want=${2:-$1}; shift; [ $# -gt 0 ] && shift
    [ -x $W/$t ] || { bad "$WORLD $t (not built)"; return; }
    (cd $W && { timeout 60 env "$@" ./$t 2> $t.err; echo "exit $?"; } > $want.out)
    if [ -n "$UPDATE" ] && [ $WORLD = gcc ]; then cp $W/$want.out $S/$want.expect; fi
    if cmp -s $W/$want.out $S/$want.expect; then ok; else bad "$WORLD $want (output)"; fi
}

world() {
    WORLD=$1; XCC=$2; XEXE=$3; XSO=$4
    W=$HERE/$T/$WORLD; mkdir -p $W
    build_shared
    [ ! -f $W/failed ] || { cat $W/failed; head -5 $W/err; }
    for t in basic order interpose weak data tls dl; do run $t; done
    run tlsie tls
    run interpose interpose_pre LD_PRELOAD=./libinterpose_pre.so
}

if [ "$ORACLE" != 0 ] && command -v gcc > /dev/null 2>&1; then
    world gcc "gcc -O1 -w" "" "-fPIC"
else
    echo "(no gcc on this machine, or ORACLE=0: the expectations are not checked against it)"
fi
world dynamic "$MCC" "-dynamic" "-fPIC"
world pie "$MCC" "-pie" "-fPIC"
world picpie "$MCC" "-fPIC -pie" "-fPIC"
world O0 "$MCC -O0" "-fPIC -pie" "-fPIC"

# one static executable from the same sources: the tests that need no loader
WORLD=static; W=$HERE/$T/static; mkdir -p $W; XCC="$MCC"; XEXE=
$MCC -o $W/basic $S/basic.c $S/basic_lib.c 2>> $W/err
$MCC -o $W/weak $S/weak.c $S/weak_lib.c 2>> $W/err
$MCC -o $W/data $S/data.c 2>> $W/err
$MCC -fPIC -o $W/tls_static $S/tls_lib.c $S/tlsmain.c -lpthread 2>> $W/err
for t in basic weak data; do run $t; done
is "static, objects compiled -fPIC, thread-local" "$($W/tls_static)" "ok 4"
# -static-pie: static and loadable anywhere; it has no interpreter and relocates itself
WORLD=staticpie; W=$HERE/$T/staticpie; mkdir -p $W
$MCC -static-pie -o $W/basic $S/basic.c $S/basic_lib.c 2>> $W/err
$MCC -static-pie -o $W/weak $S/weak.c $S/weak_lib.c 2>> $W/err
$MCC -fPIC -static-pie -o $W/data $S/data.c 2>> $W/err
for t in basic weak data; do run $t; done
is "-static-pie: a position-independent executable without an interpreter" "$(od -An -tx1 -j16 -N1 $W/data | tr -d ' ') $(grep -c ld-mcc $W/data)" "03 0"
$MCC -fPIC -static-pie -o $W/tls_static $S/tls_lib.c $S/tlsmain.c -lpthread 2>> $W/err
is "-static-pie, thread-local" "$($W/tls_static)" "ok 4"
# a program with its own allocator: libc.so calls it, and what strdup gives is the program's to free
for how in -dynamic "-dynamic -pie" "-fPIC -dynamic -pie" -static-pie; do
    $MCC $how -o $W/ownalloc tests/x64c/ownalloc.c 2>> $W/err
    is "a program with its own malloc and free ($how)" "$($W/ownalloc 2>&1)" "$(cat tests/x64c/ownalloc.expect)"
done

# ---- by mcc alone ----
W=$HERE/$T/dynamic; P=$HERE/$T/pie
# the loader as a command, and what it lists
is "loader as a command" "$(cd $W && $LIB/ld-mcc-x86_64.so.1 ./basic | tail -1)" "big 5"
is "loader as a command, a PIE with arguments" "$(cd $P && $LIB/libc.so ./data x y 2>/dev/null | tail -1)" "name ok"
is "loader --list" "$(cd $W && $LIB/libc.so --list ./order | sed 's/ =>.*//' | tr -d '\t' | tr '\n' ' ')" "liborder_a.so liborder_c.so libc.so liborder_b.so "
is "loader without a program" "$($LIB/libc.so > /dev/null 2>&1; echo $?)" 127
# where shared objects are looked for: the program's own list ($ORIGIN), LD_LIBRARY_PATH, --library-path; a missing one
mkdir -p $T/away/lib
$MCC -fPIC -shared -o $T/away/lib/libbasic.so $S/basic_lib.c
$MCC -dynamic -o $T/away/basic $S/basic.c -L$T/away/lib -lbasic
is "a shared object that is nowhere" "$($T/away/basic 2>&1; echo $?)" "ld-mcc: no such shared object: libbasic.so (needed by $T/away/basic)
127"
is "LD_LIBRARY_PATH" "$(LD_LIBRARY_PATH=/nonexistent:$T/away/lib $T/away/basic | tail -1)" "big 5"
is "--library-path" "$($LIB/libc.so --library-path $T/away/lib $T/away/basic | tail -1)" "big 5"
$MCC -dynamic -o $T/away/basic2 $S/basic.c -L$T/away/lib -lbasic -Wl,-rpath,'$ORIGIN/lib'
is "DT_RUNPATH with \$ORIGIN" "$($T/away/basic2 | tail -1)" "big 5"
# a symbol that is gone when the program is loaded
echo 'int lib_counter; int lib_array[8]; const char *lib_string; long lib_big[4096]; int lib_add(int a, int b) { return a + b; }' > $T/away/less.c
mkdir -p $T/away/less
$MCC -fPIC -shared -o $T/away/less/libbasic.so $T/away/less.c
is "an undefined symbol at load" "$(LD_LIBRARY_PATH=$T/away/less $T/away/basic 2>&1 | grep -c '^ld-mcc: undefined symbol: lib_')" 1
is "is the end of the program" "$(LD_LIBRARY_PATH=$T/away/less $T/away/basic > /dev/null 2>&1; echo $?)" 127
# what the linker refuses
echo 'extern int v; int f(void) { return v; }' > $T/away/nopic.c
is "a shared object from code not compiled -fPIC" "$($MCC -shared -o $T/away/nopic.so $T/away/nopic.c 2>&1 | grep -c 'compile with -fPIC')" 1
# a static program loads a shared object of ours (its C library calls go to the program's own)
cat > $T/away/sdl.c <<'XEOF'
#include <dlfcn.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    void *h = dlopen(argv[1], RTLD_NOW);
    int (*f)(void) = h ? (int (*)(void))dlsym(h, "present_fn") : 0;
    (void)argc;
    printf("%d\n", f ? f() : -1);
    return 0;
}
XEOF
$MCC -o $T/away/sdl $T/away/sdl.c
is "a static program's dlopen" "$($T/away/sdl $W/libweak.so)" 99
$MCC -static-pie -o $T/away/sdlpie $T/away/sdl.c
is "a -static-pie program's dlopen" "$($T/away/sdlpie $W/libweak.so)" 99
# options of the driver
$MCC -dynamic -o $T/away/hello_d $S/data.c; $MCC -o $T/away/hello_s $S/data.c; MCC_DYNAMIC=1 $MCC -o $T/away/hello_e $S/data.c
MCC_DYNAMIC=1 $MCC -static -o $T/away/hello_es $S/data.c
is "MCC_DYNAMIC=1 links dynamically" "$(cmp -s $T/away/hello_d $T/away/hello_e && echo same)" same
is "-static overrides it" "$(cmp -s $T/away/hello_s $T/away/hello_es && echo same)" same
# the interpreter's name: the loader beside the compiler's libc.so unless said; set afterwards (mcc elf interp), the file
# is what a link with that name gives, wherever it was first linked
(unset MCC_INTERP; $MCC -dynamic -o $T/away/i_tree $S/data.c)
is "the interpreter is the loader beside the compiler's libc.so" "$($D/mcc elf interp $T/away/i_tree)" "$LIB/ld-mcc-x86_64.so.1"
$MCC -dynamic -Wl,--dynamic-linker=/usr/lib/ld-mcc-x86_64.so.1 -o $T/away/i_fixed $S/data.c
MCC_INTERP=/a/much/longer/place/than/the/other/one/and/then/some/more/of/it/ld.so $MCC -dynamic -o $T/away/i_long $S/data.c
$D/mcc elf interp $T/away/i_tree /usr/lib/ld-mcc-x86_64.so.1; $D/mcc elf interp $T/away/i_long /usr/lib/ld-mcc-x86_64.so.1
is "mcc elf interp gives the bytes of a link with that name" "$(cmp -s $T/away/i_tree $T/away/i_fixed && cmp -s $T/away/i_long $T/away/i_fixed && echo same)" same
is "mcc elf interp on a static program" "$($D/mcc elf interp $T/away/hello_s; echo $?)" 1
is "a dynamic executable is the smaller" "$([ $(wc -c < $T/away/hello_d) -lt $(($(wc -c < $T/away/hello_s) / 4)) ] && echo yes)" yes
# ASan's run time is in libc.so: it maps its 16 TB shadow only for a program built with -fsanitize=address (a constructor
# that mapped it in every program left NVIDIA's driver no room for its own reservation: cuInit gave 2, out of memory)
$MCC -dynamic -o $T/away/sh_d $S/shadow.c; $MCC -fPIC -pie -o $T/away/sh_p $S/shadow.c
$MCC -dynamic -fsanitize=address -o $T/away/sh_a $S/shadow.c
is "no ASan shadow in a dynamic or -pie program" "$($T/away/sh_d) $($T/away/sh_p)" "none none"
is "a dynamic program built with -fsanitize=address finds a heap overflow" "$($T/away/sh_a x 2>&1 | grep -q 'heap-buffer-overflow' && echo found)" found

# NVIDIA's driver library from all three kinds of program
if [ -f /usr/lib/x86_64-linux-gnu/libcuda.so.1 ] || [ -f /usr/lib64/libcuda.so.1 ] || [ -n "$GPU" ]; then
    G=$HERE/$T/gpu; mkdir -p $G
    $MCC -o $G/static $S/gpu.c; $MCC -dynamic -o $G/dynamic $S/gpu.c; $MCC -fPIC -pie -o $G/pie $S/gpu.c
    $MCC -static-pie -o $G/static-pie $S/gpu.c
    for k in static dynamic pie static-pie; do
        is "libcuda.so.1 and libnvidia-ml.so.1 loaded by a $k program" "$(timeout 60 $G/$k nvml 2>&1 | tr '\n' ' ')" "libcuda loaded libnvidia-ml loaded "
        if [ -n "$GPU" ]; then
            is "cuInit and the devices from a $k program" "$(timeout 60 $G/$k init 2>&1 | grep -c -e '^cuInit: 0$' -e '^device 0: ')" 2
            is "a context and device memory from a $k program" "$(timeout 60 $G/$k ctx 2>&1 | grep -c -e '^cuCtxCreate: 0$' -e '^device memory: 0, 1048576 bytes as set$' -e '^cuCtxDestroy: 0$')" 3
            is "NVML from a $k program" "$(timeout 60 $G/$k nvml run 2>&1 | grep -c -e '^nvmlInit: 0$' -e '^nvml devices: [1-9]')" 2
        fi
    done
fi

if [ "$SELF" != 0 ]; then
    # the C library's tests, dynamically linked, in two of the worlds
    for flags in "-dynamic" "-fPIC -pie" "-static-pie"; do
        for suite in c thr; do
            r=$(SUITE=$suite X64_SSH=local CFLAGS="$flags" sh tests/x64.sh $D 2>&1 | tail -1)
            case $r in *" 0 failed") ok ;; *) bad "tests/$suite with $flags: $r" ;; esac
            echo "tests/$suite $flags: $r"
        done
    done
    # mcc linked dynamically builds mcc: the same bytes as the static mcc builds
    X=$HERE/$T/self; mkdir -p $X/s $X/d $X/o
    LC_ALL=C; export LC_ALL
    $MCC -o $X/s/mcc src/*.c && $MCC -dynamic -o $X/d/mcc src/*.c
    ln -s $D/linux-x64 $X/s/linux-x64; ln -s $D/linux-x64 $X/d/linux-x64
    $X/s/mcc -o $X/o/by_static src/*.c; $X/d/mcc -o $X/o/by_dynamic src/*.c
    is "the static mcc builds itself to its own bytes" "$(cmp -s $X/o/by_static $X/s/mcc && echo same)" same
    is "mcc linked dynamically builds the same mcc" "$(cmp -s $X/o/by_static $X/o/by_dynamic && echo same)" same
    $X/d/mcc -dynamic -o $X/o/dyn2 src/*.c
    is "and the same dynamically linked mcc as it is itself" "$(cmp -s $X/o/dyn2 $X/d/mcc && echo same)" same
    # the toolchain installed into a directory of its own (rootfs/mkinstall.sh, make desk-install): static unless asked, on a machine
    # without the loader at its fixed place; -dynamic names the installed loader; it is moved nowhere
    if sh rootfs/mkinstall.sh $D/mcc $X/desk > $X/desk.log 2>&1; then ok; else bad "rootfs/mkinstall.sh: $(tail -1 $X/desk.log)"; fi
    (unset MCC_INTERP; $X/desk/mcc -o $X/o/desk_s $S/data.c; $X/desk/mcc -dynamic -o $X/o/desk_d $S/data.c; $X/desk/mcc -fPIC -shared -o $X/o/desk.so $S/basic_lib.c)
    if [ ! -e /usr/lib/ld-mcc-x86_64.so.1 ]; then
        is "the installed compiler links statically when nothing is said" "$($X/desk/mcc elf interp $X/o/desk_s; echo $?)" 1
        is "and -dynamic names its own loader" "$($X/desk/mcc elf interp $X/o/desk_d)" "$X/desk/linux-x64/lib/ld-mcc-x86_64.so.1"
    fi
    is "its programs run" "$($X/o/desk_s 2>/dev/null | tail -1) $($X/o/desk_d 2>/dev/null | tail -1) $([ -s $X/o/desk.so ] && echo so)" "name ok name ok so"
    is "it has its revision" "$([ -s $X/desk/VERSION ] && echo yes)" yes
fi
echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
