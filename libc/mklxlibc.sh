#!/bin/sh
# mklxlibc.sh MCC DIR [ARCH]: build the Linux C library with MCC and install it under DIR/linux
# (ARCH aarch64, the default) or DIR/linux-x64 (ARCH x86_64)
set -e
# L: this library's directory (where this script is; "libc" when microc runs it as `sh libc/mklxlibc.sh`, so the
# commands, and with them the objects, are the same as when the script lived in microc)
L=$(dirname "$0")
MCC=$1; D=$2/linux; T=$D/obj
# FPFLAGS: the floating-point options everything here is compiled with; -ffast-math unless set (FPFLAGS= for IEEE throughout).
# What needs IEEE arithmetic says so in its source (#pragma float_control(precise, on): the math library, strtod, ...).
FP=${FPFLAGS--ffast-math}
CC="$MCC --target=aarch64-linux-gnu $FP"
SYS=$L/linux/sys
ARCHSRC=
if [ "$3" = x86_64 ]; then
    D=$2/linux-x64; T=$D/obj
    CC="$MCC --target=x86_64-linux-gnu -mno-glibc $FP" # (an mcc built on glibc defaults to its headers)
    SYS=$L/linux/sys/x86_64
    ARCHSRC="$SYS/arch_x64.c $SYS/math_x64.c $SYS/math99_x64.c $SYS/string_x64.c"
    # the compiler's own headers for use with the GNU C library (--sysroot, -mglibc)
    rm -rf $2/glibc && mkdir -p $2/glibc && cp -R $L/glibc/include $2/glibc/include
    # glibc/lib/libmcc.a: what compiled code calls unasked in glibc mode (the 16-bit float conversions, 128-bit division);
    # the driver adds it to every glibc link, and a program with _Float16 does not link without it
    # (against the machine's headers on an x86-64 Linux, or GLIBC_SYSROOT's elsewhere; skipped when there are neither)
    GS=; [ -n "$GLIBC_SYSROOT" ] && GS=--sysroot=$GLIBC_SYSROOT
    if [ -n "$GS" ] || { [ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ]; }; then
        mkdir -p $2/glibc/lib $2/glibc/obj
        # (prof: the -fprofile-generate run time, __mcc_prof_enter, which writes MCC_PROFILE / mcc.prof at exit)
        for f in f16 int128 prof ubsan asan; do $MCC --target=x86_64-linux-gnu -mglibc -DMCC_GLIBC_LIB $FP $GS -c $L/src/$f.c -o $2/glibc/obj/$f.o; done
        rm -f $2/glibc/lib/libmcc.a
        $MCC elf ar rcs $2/glibc/lib/libmcc.a $2/glibc/obj/f16.o $2/glibc/obj/int128.o $2/glibc/obj/prof.o $2/glibc/obj/ubsan.o $2/glibc/obj/asan.o 2>/dev/null ||
            ${AR:-llvm-ar} rcs $2/glibc/lib/libmcc.a $2/glibc/obj/f16.o $2/glibc/obj/int128.o $2/glibc/obj/prof.o $2/glibc/obj/ubsan.o $2/glibc/obj/asan.o
    fi
fi
mkdir -p $D/lib $T
rm -rf $D/include && cp -R $L/linux/include $D/include
objs=
for f in $SYS/syscall.S $ARCHSRC $L/linux/src/*.c $L/src/string.c $L/src/ctype.c $L/src/fmt.c \
         $L/src/stdlib.c $L/src/strtod.c $L/src/math.c $L/src/math99.c $L/src/mathgnu.c $L/src/mathd.c $L/src/mathx.c $L/src/mathf.c $L/src/stdio.c $L/src/misc.c $L/src/f16.c $L/src/int128.c $L/src/prof.c $L/src/ubsan.c $L/src/asan.c; do
    o=$T/$(basename ${f%.*}).o
    [ $f = $L/linux/src/sys.c ] && o=$T/lxsys.o
    $CC -D__environ=environ -c $f -o $o
    objs="$objs $o"
done
$CC -c $SYS/crt1.S -o $D/lib/crt1.o
rm -f $D/lib/libc.a
$MCC ar $D/lib/libc.a $objs 2>/dev/null || ${AR:-llvm-ar} rcs $D/lib/libc.a $objs
# x86-64: the same library as a shared object, which is also the program that loads a dynamically linked program
# and its shared objects (PT_INTERP: ld-mcc-x86_64.so.1, a link to it). Its own calls are bound inside it
# (-Bsymbolic-functions); its data is reached through slots, so that a program may hold the copy.
if [ "$3" = x86_64 ]; then
    mkdir -p $T/pic
    pobjs=
    for f in $SYS/syscall.S $ARCHSRC $L/linux/src/*.c $L/src/string.c $L/src/ctype.c $L/src/fmt.c \
             $L/src/stdlib.c $L/src/strtod.c $L/src/math.c $L/src/math99.c $L/src/mathgnu.c $L/src/mathd.c $L/src/mathx.c $L/src/mathf.c $L/src/stdio.c $L/src/misc.c $L/src/f16.c $L/src/int128.c $L/src/prof.c $L/src/ubsan.c $L/src/asan.c; do
        o=$T/pic/$(basename ${f%.*}).o
        [ $f = $L/linux/src/sys.c ] && o=$T/pic/lxsys.o
        $CC -fPIC -fno-semantic-interposition -ftls-model=initial-exec -D__MCC_LIBC_SO__ -D__environ=environ -c $f -o $o
        pobjs="$pobjs $o"
    done
    rm -f $D/lib/libc.so $D/lib/ld-mcc-x86_64.so.1
    # (the allocator stays the program's to replace: what the library allocates for the program, the program frees)
    pre=; for n in malloc free calloc realloc reallocarray memalign aligned_alloc posix_memalign valloc malloc_usable_size; do pre="$pre --export-dynamic-symbol=$n"; done
    $MCC elf ld -shared -Bsymbolic-functions $pre -soname libc.so -e _dlstart -o $D/lib/libc.so $pobjs
    chmod 755 $D/lib/libc.so
    ln -s libc.so $D/lib/ld-mcc-x86_64.so.1
fi
