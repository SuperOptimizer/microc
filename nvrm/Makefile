# nvrm: NVIDIA GPUs through the kernel driver's RM API, no NVIDIA user space. Built by mcc (microc).
#   make [MCC=path/to/mcc] [SASS=path/to/sassy]   libnvrm.a, nvrmtool, mcuda-smi, ioctlspy.so, cubench
#   make test                                     CPU-side tests (no GPU needed)
#   make gpu-test [GPU=0]                         smoke test on a GPU the process can have to itself
# SASS: sassy's sources (github.com/SuperOptimizer/sassy; or a microc checkout's sass/): the cubin reader for the library,
# the whole PTX-to-SASS compiler for nvrmtool. Site settings (paths, hosts) go in config.mk, which git ignores.
-include config.mk
MCC ?= mcc
SASS ?= ../sassy
GPU ?= 0
B ?= build
CFLAGS ?= -O2
NVCFLAGS = $(CFLAGS) -I. -I$(SASS) -DNVRM_CUBIN_H='"$(abspath $(SASS))/cubin.h"'
SASSMAIN = pxdiff.c sasstool.c pxreduce.c pxtool.c remark_tool.c hazard.c   # (programs, and hazard.c, which sched.c includes)
SASSSRC = $(filter-out $(addprefix $(SASS)/,$(SASSMAIN)),$(wildcard $(SASS)/*.c))

all: $(B)/libnvrm.a $(B)/nvrmtool $(B)/mcuda-smi $(B)/ioctlspy.so $(B)/cubench

$(B)/nvrm.o: nvrm.c nvrm.h | $(B)
	$(MCC) $(NVCFLAGS) -c -o $@ nvrm.c
$(B)/cubin.o: $(SASS)/cubin.c | $(B)
	$(MCC) $(CFLAGS) -I$(SASS) -c -o $@ $(SASS)/cubin.c
$(B)/libnvrm.a: $(B)/nvrm.o $(B)/cubin.o
	rm -f $@ && ar rcs $@ $^
$(B)/nvrmtool: nvrmtool.c nvrm.c nvrm.h $(SASSSRC) | $(B)
	$(MCC) $(NVCFLAGS) -DNVRM_SASS_DIR=$(abspath $(SASS)) -o $@ nvrmtool.c nvrm.c $(SASSSRC) -lm -lpthread
$(B)/mcuda-smi: smi.c | $(B)
	$(MCC) -static $(CFLAGS) -o $@ smi.c
$(B)/ioctlspy.so: ioctlspy.c | $(B)
	$(MCC) $(CFLAGS) -shared -fPIC -o $@ ioctlspy.c -ldl
$(B)/cubench: cubench.c | $(B)
	$(MCC) $(CFLAGS) -o $@ cubench.c -ldl
$(B):
	mkdir -p $(B)

$(B)/t_cpu: tests/t_cpu.c nvrm.c nvrm.h $(SASS)/cubin.c | $(B)
	$(MCC) $(NVCFLAGS) -o $@ tests/t_cpu.c $(SASS)/cubin.c
test: $(B)/t_cpu $(B)/mcuda-smi
	$(B)/t_cpu
	sh scripts/precommit.sh --all
gpu-test: $(B)/nvrmtool $(B)/mcuda-smi
	sh tests/gpu_smoke.sh $(B) $(GPU)

hooks:   # the pre-commit check of site details (scripts/precommit.sh)
	git config core.hooksPath .githooks
clean:
	rm -rf $(B)
.PHONY: all test gpu-test hooks clean
