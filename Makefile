# Stage 0: build mcc with the host C compiler, in strict C89.
CC = cc
CFLAGS = -std=c89 -pedantic -Wall -Wextra -Werror -O2
# Floating point: everything of ours - the compiler, the C library, mbox, the tools - is built with -ffast-math (FP = fast),
# by the host compiler and by mcc alike; `make FP=strict` builds it all IEEE. What needs IEEE arithmetic for its results says so
# in its source (#pragma float_control(precise, on): the math library, strtod, the float emulators), and the compiler computes
# constants with integers (src/sf.c), so the two builds compile every program to the same bytes (tests/fastrepro.sh).
FP = fast
FPFLAGS = $(if $(filter strict,$(FP)),,-ffast-math)
export FPFLAGS
# ($(sort): byte order. $(wildcard) sorts by the locale (glob(3)), and the link order with it: under en_US.UTF-8
# src/arm64_asm.c came before src/arm64.c and stage 0 differed from a C-locale build of the same tree)
SRC = $(sort $(wildcard src/*.c))
HDR = $(sort $(wildcard src/*.h))
MCC = build/stage0/mcc
LIBC = build/stage0/lib/libc.a
LIBC_SRC = $(sort $(wildcard libc/src/*.c) $(wildcard libc/sys/*.s) $(wildcard libc/include/*.h) $(wildcard libc/include/sys/*.h))

all: $(MCC) $(LIBC)

# The C library, built by mcc itself, next to the compiler that built it.
libc: $(LIBC)

# With microbuild on PATH or in ~/.local/bin (github.com/SuperOptimizer/microbuild; or MB=path), stage 0 (mcc and the C
# library) is built by it from BUILD: the same commands and bytes, mcc's sources compiled in parallel (68 s -> 15 s at -j4),
# cached by content. Without it (MB=, or not installed) by the rules below, as before.
MB ?= $(firstword $(shell command -v microbuild 2>/dev/null) $(wildcard $(HOME)/.local/bin/microbuild))
MBRUN = CC='$(CC)' CFLAGS='$(CFLAGS)' FPFLAGS='$(FPFLAGS)' $(MB) $(if $(findstring s,$(firstword -$(MAKEFLAGS))),-s) $(patsubst -j,,$(filter -j%,$(MAKEFLAGS)))
# tools, x64, cuda: from BUILD too when microbuild is there and STAGE=0 (the same scripts; their trees cached by content)
MBT = $(and $(strip $(MB)),$(filter 0,$(STAGE)))
ifneq ($(strip $(MB)),)
$(MCC) $(LIBC): mb-stage0 ;
mb-stage0:
	@$(MBRUN) :default
.PHONY: mb-stage0
else
# (src/sx_*.c include sass/'s sources: a change there rebuilds mcc too)
$(MCC): $(SRC) $(HDR) $(wildcard sass/*.c) $(wildcard sass/*.h)
	@mkdir -p build/stage0
	$(CC) $(CFLAGS) $(FPFLAGS) -o $@ $(SRC)

$(LIBC): $(MCC) $(LIBC_SRC) libc/mklibc.sh
	@sh libc/mklibc.sh $(MCC) build/stage0
endif

# The tests: tests/run.sh and tests/std.sh run theirs J at a time (default the CPUs; make test J=1: one at a time), 35 s
# for what took 5-6 min one at a time (x86-64, 24 threads)
test: $(MCC) $(LIBC)
	@sh mkdeps.sh --check
	@sh tests/run.sh build/stage$(STAGE)/mcc
	@sh tests/std.sh build/stage$(STAGE)/mcc
	@sh tests/static.sh build/stage$(STAGE)/mcc
	@sh tests/attr.sh build/stage$(STAGE)/mcc
	@sh tests/prefixmap.sh build/stage$(STAGE)/mcc
	@sh tests/ubsan.sh build/stage$(STAGE)/mcc
	@sh tests/perf.sh build/stage$(STAGE)/mcc
	@sh tests/asanmcc.sh build/stage$(STAGE)/mcc
	@cd sass && sh tests/pxreduce.sh
	@cd sass && sh tests/pxasm.sh
	@cd sass && sh tests/pxstale.sh
	@cd sass && sh tests/pxstall.sh
	@cd sass && sh tests/pxhazard.sh
	@cd sass && sh tests/golden.sh
	@if [ "$(TEST_GPU)" = 1 ]; then cd sass && sh tests/pxdiff.sh; fi
	@sh cuda/tests/cuarch.sh build/stage$(STAGE)
	@sh cuda/tests/tc5.sh build/stage$(STAGE)
	@if [ "$(TEST_GPU)" = 1 ]; then sh cuda/tests/hwpre.sh build/stage$(STAGE); fi
	@if command -v python3 > /dev/null 2>&1; then python3 sass/tests/evalorder.py sass/*.c; fi

# The rest of the toolchain, all built by mcc: the C libraries for Linux programs and for programs of this
# machine, and mbox (the shell and the Unix tools a build needs). build/stage$(STAGE)/bin then holds every
# tool by name, and a build run with only that directory on PATH uses nothing of the system's.
tools: $(MCC) $(LIBC)
	$(if $(MBT),@$(MBRUN) :tools)
	@$(if $(MBT),:,sh libc/mklxlibc.sh build/stage$(STAGE)/mcc build/stage$(STAGE))
	@$(if $(MBT),:,sh libc/mkhostlibc.sh build/stage$(STAGE)/mcc build/stage$(STAGE))
	@$(if $(MBT),:,sh rootfs/mkbox.sh build/stage$(STAGE)/mcc build/stage$(STAGE))
	@$(if $(MBT),:,sh mkvm.sh build/stage$(STAGE)/mcc build/stage$(STAGE))
	@$(if $(MBT),:,sh rootfs/mkdesk.sh build/stage$(STAGE)/mcc build/stage$(STAGE))

test-tools: tools
	@sh rootfs/tests/box.sh build/stage$(STAGE)
	@sh tests/vm.sh build/stage$(STAGE)

# Atomics, thread-local storage and threads, in Linux programs run in mvm (needs a built kernel, see tests/thr.sh).
test-threads: tools
	@sh tests/thr.sh build/stage$(STAGE)

# x86-64 Linux: the C library for it, and the tests on an x86-64 machine (X64_SSH says how to reach one, see
# tests/x64.sh): the C tests, the thread tests, and the calling convention against that machine's C compiler.
x64: $(MCC) $(LIBC)
	$(if $(MBT),@$(MBRUN) :x64)
	@$(if $(MBT),:,sh libc/mklxlibc.sh build/stage$(STAGE)/mcc build/stage$(STAGE) x86_64)
test-x64: x64
	@sh tests/x64.sh build/stage$(STAGE)
	@SUITE=thr sh tests/x64.sh build/stage$(STAGE)
	@SUITE=x64c sh tests/x64.sh build/stage$(STAGE)
	@sh tests/x64as.sh build/stage$(STAGE)
	@sh tests/x64kern.sh build/stage$(STAGE)
	@sh tests/x64abi.sh build/stage$(STAGE)
# Dynamic linking for x86-64 Linux (on an x86-64 Linux machine): our linker, libc.so and loader (tests/dyn.sh)
test-dyn: x64
	@SELF=$(SELF) ORACLE=$(ORACLE) GPU=$(GPU) sh tests/dyn.sh build/stage$(STAGE)
SELF =
ORACLE =
# The third-party libraries (see ulibs) for x86-64 Linux, and their tests on the x86-64 machine
ulibs-x64: tools x64
	@ARCH=x86_64 THREADS=$(THREADS) build/stage$(STAGE)/bin/sh rootfs/mkulibs.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
test-ulibs-x64: ulibs-x64
	@sh tests/x64ulibs.sh build/stage$(STAGE)
# hostfs: a root file system for x86-64 Linux containers (build/hostfs/rootfs, hostfs.tar and a Dockerfile, see
# rootfs/mkhostfs.sh) in which every program is built by mcc from this tree: the shell and tools, the compiler, the C
# library, the CUDA headers and, when their sources are under build/ext (libc/ext/fetch.sh), the third-party
# libraries. test-hostfs runs rootfs/tests/hostfs/smoke.sh inside it on the x86-64 machine (X64_SSH, X64_DIR; X64_SSH=local:
# on this machine, 10 s once the image is built; it
# needs bubblewrap there, not Docker and not root; DOCKER=1: in Docker as well); with UFSM=dir also ufsm's tests that need no GPU.
hostfs: tools x64 cuda
	@[ ! -d $(EXT)/zlib-1.4 ] || EXT=$(EXT) ARCH=x86_64 THREADS=$(THREADS) build/stage$(STAGE)/bin/sh rootfs/mkulibs.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@[ ! -d $(EXT)/dropbear-$(DROPBEAR_VERSION) ] || EXT=$(EXT) DROPBEAR_VERSION=$(DROPBEAR_VERSION) STATIC=$(STATIC) build/stage$(STAGE)/bin/sh rootfs/mkssh.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@[ ! -d $(EXT)/bash-$(BASH_SRC_VERSION) ] || EXT=$(EXT) BASH_SRC_VERSION=$(BASH_SRC_VERSION) STATIC=$(STATIC) build/stage$(STAGE)/bin/sh rootfs/mkbash.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@[ ! -d $(EXT)/git-$(GIT_VERSION) ] || [ ! -d $(EXT)/curl-8.11.0 ] || EXT=$(EXT) GIT_VERSION=$(GIT_VERSION) STATIC=$(STATIC) build/stage$(STAGE)/bin/sh rootfs/mkgit.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@[ ! -d $(EXT)/curl-8.11.0 ] || EXT=$(EXT) STATIC=$(STATIC) build/stage$(STAGE)/bin/sh rootfs/mkcurl.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@SSH=$(SSH) STATIC=$(STATIC) build/stage$(STAGE)/bin/sh rootfs/mkhostfs.sh build/stage$(STAGE)/mcc build/hostfs
# desk-install: the toolchain for x86-64 Linux in a directory of its own on a machine that is not the image (rootfs/mkinstall.sh):
# make desk-install DEST=$$HOME/.local/mcc-REV (a new directory; EXTFROM=an earlier install where build/ext has no sources). A static mcc, linux-x64 with libc.a, libc.so and the
# loader, cuda, VERSION; what it links is static unless -dynamic is said.
desk-install: tools x64 cuda
	@[ -n "$(DEST)" ] || { echo "make desk-install DEST=<new directory>"; exit 2; }
	@[ ! -d $(EXT)/zlib-1.4 ] || [ -f build/stage$(STAGE)/linux-x64/ext/lib/libz.a ] || EXT=$(EXT) ARCH=x86_64 THREADS=$(THREADS) build/stage$(STAGE)/bin/sh rootfs/mkulibs.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@EXTFROM=$(EXTFROM) NOEXT=$(NOEXT) sh rootfs/mkinstall.sh build/stage$(STAGE)/mcc $(DEST)
DEST =
# windows: the C library for x86-64 Windows programs (mcc --target=x86_64-windows), and the third-party libraries if their
# sources are in build/ext. win-install: the toolchain for use on Windows itself (rootfs/mkwininstall.sh; REPLACE=1: over an
# earlier one), e.g. from WSL make win-install DEST=/mnt/c/tools/mcc. test-windows: the C tests as Windows programs (WSL)
windows: $(MCC) $(LIBC)
	@sh libc/mkwinlibc.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@[ ! -d $(EXT)/zlib-1.4 ] || [ -f build/stage$(STAGE)/windows-x64/ext/lib/libzstd.a ] || { [ -d build/stage$(STAGE)/bin ] || $(MAKE) tools; \
	  EXT=$(EXT) ARCH=windows THREADS=$(THREADS) build/stage$(STAGE)/bin/sh rootfs/mkulibs.sh build/stage$(STAGE)/mcc build/stage$(STAGE); }
win-install: windows
	@[ -n "$(DEST)" ] || { echo "make win-install DEST=<directory on a Windows drive>"; exit 2; }
	@REPLACE=$(REPLACE) sh rootfs/mkwininstall.sh build/stage$(STAGE)/mcc $(DEST)
REPLACE =
test-windows: windows
	@sh tests/win.sh build/stage$(STAGE)
	@sh tests/winself.sh build/stage$(STAGE)
.PHONY: windows win-install test-windows
# dlcheck: the same check on this machine (build/dlcheck FILE.so ...: copies of a driver's libraries)
dlcheck: $(MCC)
	@build/stage$(STAGE)/mcc -Ilibc/linux -o build/dlcheck libc/linux/dlcheck.c && echo "build/dlcheck"
test-hostfs: hostfs
	@UFSM=$(UFSM) GPU=$(GPU) DOCKER=$(DOCKER) UFSM_GPU_TESTS="$(UFSM_GPU_TESTS)" sh rootfs/tests/hostfs.sh build/hostfs
# The programs of the image that are built apart from mbox (curl, git) and mbox's archivers, msync and scp against this
# machine's tools, on this machine if it is x86-64 Linux (tests/tools.sh; NET=1: also what needs the Internet)
test-rootfs-tools:
	@NET=$(NET) sh tests/tools.sh build/stage$(STAGE)
NET =
STATIC =
EXT = $(CURDIR)/build/ext
UFSM =
GPU =
SSH =
DOCKER =
DROPBEAR_VERSION = 2026.90
BASH_SRC_VERSION = 5.3
GIT_VERSION = 2.56.1
UFSM_GPU_TESTS =
# mcc cross-built for x86-64 Linux, then building itself and running the C tests there
test-x64-self: x64
	@sh tests/x64self.sh build/stage$(STAGE)
test-x64-pgo: x64
	@PGO=1 sh tests/x64self.sh build/stage$(STAGE)
# the optimiser against itself on a real program: sass/'s px (30000 lines) built at each level must write the
# cubins its -O0 build writes for the PTX of ultra's kernels (sass/exp/px/ultra.sh self; x86-64 Linux, run where
# the build is, no GPU; PXDIFF_FLAGS: how mcc finds a C library, default -mglibc; PXDIFF_LEVELS)
PXDIFF_LEVELS = -O1 -O2 -O3
test-pxdiff: x64
	@LEVELS="$(PXDIFF_LEVELS)" sh sass/exp/px/ultra.sh self build/stage$(STAGE)/mcc $(PXDIFF_FLAGS)
	@sh tests/asmreg.sh build/stage$(STAGE)/mcc $(CURDIR)/build/stage$(STAGE)/cuda/include
# mcc's output does not depend on the floating-point options mcc was built with (mcc built with and without -ffast-math, and by cc -Ofast; x86-64 Linux)
test-fastrepro: x64
	@sh tests/fastrepro.sh build/stage$(STAGE)
# mcc's output does not depend on the compiler that built mcc (cc-built against mcc-built, every src/*.c at -O3 / -O0; x86-64 Linux)
test-selfrepro: x64
	@sh tests/selfrepro.sh build/stage$(STAGE)
# the own SASS assembler's cubins do not depend on the compiler that built it (pxtool built by mcc against cc -O2 on nwc's
# kernels and ultra's; x86-64 Linux, no GPU)
test-pxhost: x64
	@cd sass && sh tests/pxhost.sh $(CURDIR)/build/stage$(STAGE)
# x86-64 Linux with the machine's GNU C library (--sysroot / -mglibc): mcc self-hosting and the C and thread
# tests there; the third-party libraries built that way and their tests. GLIBC_SYSROOT: the machine's
# /usr/include mirrored here (tests/x64glibc.sh fetches it).
GLIBC_SYSROOT = $(CURDIR)/build/x64glibc/sysroot
test-x64-glibc: x64
	@sh tests/x64glibc.sh build/stage$(STAGE)
ulibs-x64-glibc: tools x64
	@ARCH=x86_64 GLIBC=$(GLIBC_SYSROOT) THREADS=$(THREADS) build/stage$(STAGE)/bin/sh rootfs/mkulibs.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
test-ulibs-x64-glibc: ulibs-x64-glibc
	@GLIBC=$(GLIBC_SYSROOT) sh tests/x64ulibs.sh build/stage$(STAGE)
# Random programs compared with the C compiler of the x86-64 machine (FUZZ_FIRST, FUZZ_COUNT: seeds)
fuzz-x64: x64
	@sh tests/x64fuzz.sh build/stage$(STAGE) $(FUZZ_FIRST) $(FUZZ_COUNT)

# The third-party libraries that ufsm links (zlib, zstd, blosc, libjpeg-turbo, libcurl + BearSSL, ...) for aarch64
# Linux, from the sources under build/ext (libc/ext/fetch.sh gets them), and their tests in mvm. THREADS=0: without pthreads.
ulibs: tools
	@THREADS=$(THREADS) build/stage$(STAGE)/bin/sh rootfs/mkulibs.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
test-ulibs: ulibs
	@build/stage$(STAGE)/bin/sh tests/ulibs.sh build/stage$(STAGE)

# mcuda: the CUDA runtime that runs the PTX mcc writes for device code on the CPU (cuda/)
cuda: tools
	$(if $(MBT),@$(MBRUN) :cuda)
	@$(if $(MBT),:,build/stage$(STAGE)/bin/sh cuda/mkcuda.sh build/stage$(STAGE)/mcc build/stage$(STAGE))
# for x86-64 Windows, its C library with it: build/stage0/windows-x64; tests: X64_OS=windows cuda/tests/x64cuda.sh
cuda-windows: cuda
	@sh libc/mkwinlibc.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
	@CUDA_FLAVOURS=windows-x64 sh cuda/mkcuda.sh build/stage$(STAGE)/mcc build/stage$(STAGE)
test-cuda: cuda
	@build/stage$(STAGE)/bin/sh cuda/tests/cuda.sh build/stage$(STAGE)
# the same run time and tests for x86-64 Linux, on the x86-64 machine (X64_SSH, X64_DIR)
test-x64-cuda: x64 cuda
	@GPU=$(GPU) sh cuda/tests/x64cuda.sh build/stage$(STAGE)
# mcuda-smi (nvrm/smi.c) against this machine's GPUs, and nvidia-smi where it runs (tests/smi.sh)
test-smi: $(MCC)
	@sh tests/smi.sh build/stage$(STAGE)/mcc
# a driver older than the PTX: one message naming the CUDA it needs (an sm_120 GPU, x86-64 Linux)
test-ptxcap: x64 cuda
	@sh cuda/tests/ptxcap.sh build/stage$(STAGE)

# Other compilers' test suites (gcc.c-torture, llvm-test-suite, c-testsuite, tcc, chibicc, 8cc, lcc) against mcc on x86-64 Linux:
# tests/torture/fetch.sh DIR gets them (they are not kept here), tests/torture.sh runs them and compares with the lists in
# tests/torture/expect. TORTURE: where they are; SUITE: some of them (default all); LEVELS, NIGHTLY, JOBS, ONLY: see tests/torture.sh
TORTURE = $(CURDIR)/build/torture-suites
SUITE =
test-torture: x64
	@sh tests/torture.sh build/stage$(STAGE)/mcc $(TORTURE) $(SUITE)

# -flto through the system's linker (glibc mode, x86-64 Linux): tests/ltoglibc.sh
test-lto: $(MCC) $(LIBC)
	@sh tests/ltoglibc.sh build/stage$(STAGE)

# C diagnostics (tests/cerr.sh): no implicit function declarations or implicit int from C99 on
test-cerr: $(MCC) $(LIBC)
	@sh tests/cerr.sh build/stage$(STAGE)

# mcudahw's device library: every C library function mcuda_device.h declares is defined on the device (cuda/tests/devlib.sh); sinpi / cospi
# against a long double reference (tests/sinpi.sh)
# (needs mcudahw built: HWCC="build/stage$(STAGE)/mcc -mglibc" sh cuda/mkcuda.sh build/stage$(STAGE)/mcc build/stage$(STAGE) hw, as install_mcc.sh)
test-devlib: $(MCC)
	@sh cuda/tests/devlib.sh build/stage$(STAGE)
test-sinpi: $(MCC) $(LIBC)
	@sh tests/sinpi.sh build/stage$(STAGE)

# CUDA / C++ diagnostics and C++17 inline variables (cuda/tests/cuerr.sh)
test-cuerr: $(MCC) $(LIBC)
	@sh cuda/tests/cuerr.sh build/stage$(STAGE)

# mcudahw on a card (cuda/tests/hwflags.sh; opt-in, not in `test`: it needs a GPU and the machine's GPU lock): cudaSetDeviceFlags reaches
# the primary context, a blocking-sync wait sleeps
test-hwflags: cuda
	@sh cuda/tests/hwflags.sh build/stage$(STAGE)

# stream capture and CUDA graphs on a card (cuda/tests/hwgraph.sh; opt-in like test-hwflags)
test-hwgraph: cuda
	@sh cuda/tests/hwgraph.sh build/stage$(STAGE)

# __mcuda_precompile and __mcuda_load of a module made at run time, on a card (cuda/tests/hwpre.sh; in `make test TEST_GPU=1`, on the
# GPU machine under its GPU lock, not on the laptop; GPU=1 is tc5's, for an sm_100 / sm_103 device)
test-hwpre: cuda
	@sh cuda/tests/hwpre.sh build/stage$(STAGE)

# kernel names (tests/mangle.sh): the Itanium C++ ABI's, as nvcc writes them, so profiles of mcc and nvcc builds match
test-mangle: cuda
	@sh tests/mangle.sh build/stage$(STAGE)
THREADS = 1

# Self-hosting check: each stage is built by the previous one, against the
# C library the previous stage built. Stages 2 and 3 must be identical.
# On x86-64 Linux: the same three stages there, static, with mcc's C library for Linux (tests/lxboot.sh, in
# build/lxboot; also under the name bootstrap-linux).
ifeq ($(shell uname -s)-$(shell uname -m),Linux-x86_64)
bootstrap: x64
	@sh tests/lxboot.sh build/stage$(STAGE)
else
bootstrap: $(MCC) $(LIBC)
	@for n in 1 2 3; do \
		prev=build/stage$$((n - 1)); cur=build/stage$$n; \
		mkdir -p $$cur && $$prev/mcc $(FPFLAGS) -o $$cur/mcc $(SRC) && sh libc/mklibc.sh $$cur/mcc $$cur || exit 1; \
	done
	@cmp build/stage2/mcc build/stage3/mcc && cmp build/stage2/lib/libc.a build/stage3/lib/libc.a \
		&& echo "bootstrap: stage2 and stage3 are identical"
endif

# The same on an x86-64 Linux machine, static against our own C library there (tests/lxboot.sh): stage 0 builds
# stage 1, and stages 1, 2 and 3 must be identical, compiler and library.
bootstrap-linux: x64
	@sh tests/lxboot.sh build/stage$(STAGE)

# The tests with a compiler that checks itself (tests/asan.sh): stage 0 built by the system's compiler with the address
# and undefined-behaviour sanitizers and with every growing table moving on each addition, in a copy of the tree under
# build/asan; make test and test-x64 there. Several times the time of the tests themselves: not part of `make test`.
test-asan:
	@sh tests/asan.sh
# mcuda (the CUDA run time on the CPU, cuda/) built by the system's compiler with the same sanitizers, against
# cuda/tests/cuda (cuda/tests/asanrt.sh; x86-64 Linux with the GNU C library; half a minute). Part of test-asan.
test-asan-rt:
	@sh cuda/tests/asanrt.sh build/stage$(STAGE)

STAGE = 0
clean:
	rm -rf build

.PHONY: cuda-windows test-smi bootstrap-linux test-pxdiff test-pxhost test-dyn desk-install dlcheck hostfs test-hostfs test-x64-cuda all libc test tools test-tools test-threads ulibs test-ulibs cuda test-cuda test-mangle test-lto test-cuerr bootstrap clean
