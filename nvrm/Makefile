# nvrm: NVIDIA GPUs through the kernel driver's RM API, no NVIDIA user space. Built by mcc (microc).
#   make [MCC=path/to/mcc] [SASS=path/to/sassy]   libnvrm.a, nvrmtool, mcuda-smi, ioctlspy.so, cubench, nvgsp
#   make test                                     CPU-side tests (no GPU needed)
#   make gpu-test [GPU=0]                         smoke test on a GPU the process can have to itself
#   make kit MICROC=DIR [MICROS=DIR]              cardkit.tar.xz: to try nvrm without NVIDIA's driver on another machine
# SASS: sassy's sources (github.com/SuperOptimizer/sassy; or a microc checkout's sass/): the cubin reader for the library,
# the whole PTX-to-SASS compiler for nvrmtool. Site settings (paths, hosts) go in config.mk, which git ignores.
-include config.mk
MCC ?= mcc
SASS ?= ../sassy
GPU ?= 0
B ?= build
CFLAGS ?= -O2
NVCFLAGS = $(CFLAGS) -I. -I$(SASS) -DNVRM_CUBIN_H='"$(abspath $(SASS))/cubin.h"'
OWN = own.c share.c gsp.c gsp_mem.c gsp_chan.c gsp_vfio.c   # the card without a kernel driver
OWNH = own.h share.h gsp.h gsp_abi.h gsp_vadd.h ranges.h
SASSMAIN = pxdiff.c sasstool.c pxreduce.c pxtool.c remark_tool.c hazard.c   # (programs, and hazard.c, which sched.c includes)
SASSSRC = $(filter-out $(addprefix $(SASS)/,$(SASSMAIN)),$(sort $(wildcard $(SASS)/*.c)))   # (sorted: wildcard's order is the locale's)

all: $(B)/libnvrm.a $(B)/nvrmtool $(B)/mcuda-smi $(B)/ioctlspy.so $(B)/cubench $(B)/nvgsp

# With microbuild on PATH or in ~/.local/bin (github.com/SuperOptimizer/microbuild; or MB=path) and B=build, the
# targets come from BUILD (the same commands and bytes, cached by content); without it (MB=) from the rules below.
MB ?= $(firstword $(shell command -v microbuild 2>/dev/null) $(wildcard $(HOME)/.local/bin/microbuild))
ifneq ($(and $(strip $(MB)),$(filter build,$(B))),)
$(B)/libnvrm.a $(B)/nvrmtool $(B)/mcuda-smi $(B)/ioctlspy.so $(B)/cubench $(B)/nvgsp $(B)/t_cpu $(B)/t_gsp $(B)/t_own $(B)/t_share: mb ;
mb:
	@MCC='$(MCC)' SASS='$(SASS)' CFLAGS='$(CFLAGS)' $(MB) $(if $(findstring s,$(firstword -$(MAKEFLAGS))),-s) $(patsubst -j,,$(filter -j%,$(MAKEFLAGS))) :default :t_cpu_bin :t_gsp_bin :t_own_bin :t_share_bin
.PHONY: mb
else
$(B)/%.o: %.c nvrm.h $(OWNH) | $(B)
	$(MCC) $(NVCFLAGS) -c -o $@ $<
$(B)/cubin.o: $(SASS)/cubin.c | $(B)
	$(MCC) $(CFLAGS) -I$(SASS) -c -o $@ $(SASS)/cubin.c
$(B)/libnvrm.a: $(B)/nvrm.o $(OWN:%.c=$(B)/%.o) $(B)/cubin.o
	rm -f $@ && ar rcs $@ $^
$(B)/nvrmtool: nvrmtool.c nvrm.c $(OWN) nvrm.h $(OWNH) $(SASSSRC) | $(B)
	$(MCC) $(NVCFLAGS) -DNVRM_SASS_DIR=$(abspath $(SASS)) -o $@ nvrmtool.c nvrm.c $(OWN) $(SASSSRC) -lm -lpthread
$(B)/mcuda-smi: smi.c | $(B)
	$(MCC) -static $(CFLAGS) -o $@ smi.c
$(B)/ioctlspy.so: ioctlspy.c | $(B)
	$(MCC) $(CFLAGS) -shared -fPIC -o $@ ioctlspy.c -ldl
$(B)/cubench: cubench.c | $(B)
	$(MCC) $(CFLAGS) -o $@ cubench.c -ldl
$(B)/nvgsp: gsptool.c serve.c $(OWN) $(OWNH) | $(B)
	$(MCC) -static $(CFLAGS) -o $@ gsptool.c serve.c $(OWN)
$(B):
	mkdir -p $(B)

$(B)/t_cpu: tests/t_cpu.c nvrm.c $(OWN) nvrm.h $(OWNH) $(SASS)/cubin.c | $(B)
	$(MCC) $(NVCFLAGS) -o $@ tests/t_cpu.c $(OWN) $(SASS)/cubin.c
$(B)/t_gsp: tests/t_gsp.c tests/t_gsp_mem.c tests/t_gsp_chan.c tests/fakecard.c tests/fakecard.h tests/fakechan.h tests/fakefw.h gsp.c gsp_mem.c gsp_chan.c gsp.h gsp_abi.h gsp_vadd.h ranges.h | $(B)
	$(MCC) $(CFLAGS) -o $@ tests/t_gsp.c tests/t_gsp_mem.c tests/t_gsp_chan.c tests/fakecard.c gsp.c gsp_mem.c gsp_chan.c
$(B)/t_own: tests/t_own.c tests/fakevfio.c tests/fakevfio.h tests/fakecard.c tests/fakecard.h tests/fakechan.h tests/fakefw.h tests/vadd_cubin.h nvrm.c $(OWN) nvrm.h $(OWNH) $(SASS)/cubin.c | $(B)
	$(MCC) $(NVCFLAGS) -o $@ tests/t_own.c tests/fakevfio.c tests/fakecard.c nvrm.c $(filter-out gsp_vfio.c,$(OWN)) $(SASS)/cubin.c -lpthread
$(B)/t_share: tests/t_share.c serve.c tests/fakevfio.c tests/fakevfio.h tests/fakecard.c tests/fakecard.h tests/fakechan.h tests/fakefw.h tests/vadd_cubin.h nvrm.c $(OWN) nvrm.h $(OWNH) $(SASS)/cubin.c | $(B)
	$(MCC) $(NVCFLAGS) -o $@ tests/t_share.c serve.c tests/fakevfio.c tests/fakecard.c nvrm.c $(filter-out gsp_vfio.c,$(OWN)) $(SASS)/cubin.c -lpthread
endif

test: $(B)/t_cpu $(B)/t_gsp $(B)/t_own $(B)/t_share $(B)/mcuda-smi $(B)/nvgsp
	$(B)/t_cpu
	$(B)/t_gsp
	$(B)/t_own
	$(B)/t_share
	for s in kit/cardtest.sh kit/mkkit.sh; do sh -n $$s || exit 1; done
	sh scripts/precommit.sh --all
gpu-test: $(B)/nvrmtool $(B)/mcuda-smi
	sh tests/gpu_smoke.sh $(B) $(GPU)

# All that a machine with a card needs, in one file, to try nvrm on it. MICROC, MICROS: checkouts, built (MICROS may be left out); FAKE=fake: with the made-up card
KIT ?= $(B)/cardkit.tar.xz
kit: | $(B)
	MCC='$(filter /%,$(MCC))' sh kit/mkkit.sh '$(MICROC)' '$(MICROS)' $(KIT) $(FAKE)
hooks:   # the pre-commit check of site details (scripts/precommit.sh)
	git config core.hooksPath .githooks
clean:
	rm -rf $(B)
.PHONY: all test gpu-test kit hooks clean
