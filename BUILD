# microc, built by microbuild (github.com/SuperOptimizer/microbuild): stage 0 (mcc by the host compiler, then the C library
# by that mcc), the same commands as the Makefile's and libc/mklibc.sh's, so the same bytes. mcc is compiled one source per
# action and then linked (the Makefile compiles and links in one command: the same binary, in parallel).
#   microbuild              build/stage0/mcc and build/stage0/lib/libc.a
# CC may carry flags (podmcc.sh: CC="cc -w"); FPFLAGS as the Makefile's (FP=strict: FPFLAGS= for IEEE throughout).
CCW = words(env("CC", "cc"))
CFLAGS = CCW[1:] + words(env("CFLAGS", "-std=c89 -pedantic -Wall -Wextra -Werror -O2")) + words(env("FPFLAGS", "-ffast-math"))

c_binary(
    name = "mcc",
    out = "stage0/mcc",
    cc = CCW[0],
    srcs = glob(["src/*.c"]),
    obj_dir = ".mb/stage0-mcc",  # (not in build/stage0: install scripts copy from there)
    # (src/sx_*.c include sass/'s sources; -MMD tracks every header and included source)
    # (the link keeps the flags: gcc's -ffast-math links crtfastmath.o)
    copts = CFLAGS + ["-MMD"],
)

# the C library: built by that mcc (for arm64 macOS: named, so that an mcc built elsewhere cross-builds it), headers copied
# beside it first (mcc finds its headers next to itself)
copy(name = "libc_headers", srcs = glob(["libc/include/*.h"]), out_dir = "stage0/include")
copy(name = "libc_sys_headers", srcs = glob(["libc/include/sys/*.h"]), out_dir = "stage0/include/sys")
c_library(
    name = "libc",
    out = "stage0/lib/libc.a",
    cc = ":mcc",
    srcs = glob(["libc/src/*.c", "libc/sys/*.s"]),
    obj_dir = "stage0/libc",
    flat = True,
    copts = ["--target=arm64-apple-darwin", "-mno-glibc"] + words(env("FPFLAGS", "-ffast-math")),
    compile = ["$cc", "$copts", "-c", "-o", "$out", "$src"],
    inputs = [":libc_headers", ":libc_sys_headers"],
)

filegroup(name = "default", srcs = [":mcc", ":libc"])
