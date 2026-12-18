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

# The run times and tools that `make x64`, `make tools` and `make cuda` build: the same scripts, run as make runs
# them, so the same bytes. Each script writes trees, not files known up front (out_dirs: removed before it runs,
# stored file by file, restored whole); a tree inside another's (linux/obj/cuda in linux/obj) is its own action's.
# They read the whole source tree of what they build: srcs is the directories, keyed by content.
FP = {"FPFLAGS": env("FPFLAGS", "-ffast-math")}
STAGE0 = [":mcc", ":libc", ":libc_headers", ":libc_sys_headers"]
LIBC_TREE = glob(["libc/**"], exclude = ["libc/tests/**", "libc/BUILD"])

# x86-64 Linux: libc.a, libc.so and its loader, and the glibc-mode headers and libmcc.a
gen(
    name = "x64",
    srcs = STAGE0 + LIBC_TREE,
    out_dirs = ["stage0/linux-x64/include", "stage0/linux-x64/lib", "stage0/linux-x64/obj", "stage0/glibc"],
    cmd = "sh libc/mklxlibc.sh build/stage0/mcc build/stage0 x86_64",
    env = FP,
)

# aarch64 Linux's C library, this machine's (on x86-64 Linux: x64, already built), mbox and DIR/bin, mvm (macOS),
# mdesk. (mkhostlibc.sh rebuilds linux-x64 only when it is missing or older than libc/: never here, :x64 is an input)
gen(
    name = "tools",
    srcs = STAGE0 + [":x64"] + LIBC_TREE + glob(["rootfs/box/**", "vm/**", "rootfs/desk/**"]) + ["rootfs/mkbox.sh", "mkvm.sh", "rootfs/mkdesk.sh"],
    outs = ["stage0/mbox", "stage0/linux/mdesk"] + select({"darwin-arm64": ["stage0/mvm"], "default": []}),
    out_dirs = ["stage0/linux/include", "stage0/linux/lib", "stage0/linux/obj", "stage0/host/include", "stage0/host/lib",
                "stage0/host/obj", "stage0/bin"],
    cmd = "set -e; for s in libc/mklxlibc.sh libc/mkhostlibc.sh rootfs/mkbox.sh mkvm.sh rootfs/mkdesk.sh; do sh $s build/stage0/mcc build/stage0; done",
    env = FP,
)

# mcuda for each flavour whose C library is built, NVIDIA-toolkit-shaped lib64, x86-64 Linux's mcudahw and mux
gen(
    name = "cuda",
    srcs = STAGE0 + [":x64", ":tools"] + glob(["cuda/**", "sass/**", "nvrm/**"]) + ["cuda/mkcuda.sh", "libc/src/f16.c"],
    out_dirs = ["stage0/cuda", "stage0/host/cuda", "stage0/host/obj/cuda", "stage0/linux/cuda", "stage0/linux/obj/cuda",
                "stage0/linux-x64/cuda", "stage0/linux-x64/obj/cuda", "stage0/linux-x64/obj/cudahw"],
    cmd = "build/stage0/bin/sh cuda/mkcuda.sh build/stage0/mcc build/stage0",
    env = FP,
)

# The x86-64 Linux container image (make hostfs): rootfs/mkhostfs.sh's root file system as a tar, then an OCI image layout
# of it with a zstd layer, the lockfile's hash in its manifest (microbuild's rootfs_image). The builder reads only this
# tree and the built toolchain, and one file of the machine: the certificate authorities (CACERTS; none: left out),
# an input like the rest. SOURCE_DATE_EPOCH: rootfs/mkhostfs.sh's own default, so the tar is make's.
CACERTS = env("CACERTS", "/etc/ssl/certs/ca-certificates.crt")
rootfs_image(
    name = "hostfs",
    srcs = STAGE0 + [":x64", ":tools", ":cuda", "rootfs/mkhostfs.sh", "deps.lock"] + LIBC_TREE + glob(["rootfs/box/**", "rootfs/desk/**", "microbuild/src/**"]),
    tools = [CACERTS] if exists(CACERTS) else [],
    lock = "deps.lock",
    epoch = "1700000000",
    env = {"FPFLAGS": env("FPFLAGS", "-ffast-math"), "CACERTS": CACERTS if exists(CACERTS) else "none"},
    cmd = "build/stage0/bin/sh rootfs/mkhostfs.sh build/stage0/mcc build/hostfs && mv build/hostfs/hostfs.tar $(TAR)",
)
