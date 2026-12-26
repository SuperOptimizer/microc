# sassy - mcc's own SASS backend: cubin reader/writer, SASS encoder/decoder (sm_120, sm_103, sm_89/86/80), the
# PTX-to-SASS compiler px (selection, register allocation, scheduling, hazard check) and their tools.
# microc vendors this tree at sass/ (deps.lock) and builds its sources into mcc and mcuda; this Makefile builds the
# tools and runs the CPU tests on their own.
#
#   make            build ./sasstool from the checked-in tables
#   make pxtool     build ./pxtool (PTX to cubin: bench, cc, elf, hazard ...)
#   make test       the CPU tests (tests/*.sh; MCC=path/to/mcc adds pxhost) and the public-repo check
#   make check-public   no host names, addresses, home paths or private e-mail in the tracked files
#   make pxreduce   build ./pxreduce (a PTX case reducer, see pxreduce.c)
#   make pxdiff     build ./pxdiff (runs a case's kernel from two cubins on the GPU; pxdiff.sh: ours against ptxas)
#   make tables     regenerate sasstab.c from sm120.def
#   make check WORK=dir PTX="dirs or files"
#                   compile the PTX with ptxas, then run the round-trip and
#                   nvdisasm-parity checks (needs the CUDA toolkit, no GPU)
#
# sm120.def itself is produced by gen/draft.py, which probes nvdisasm; see
# docs/sass-sm120.md, "Regenerating the tables".

CC ?= cc
CFLAGS = -std=c89 -pedantic -Wall -Wextra -Werror -O2

SRC = sasstool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c
PXSRC = pxtool.c $(filter-out sasstool.c,$(SRC))
HDRS = remark.c remark.h sass.h cubin.h pass.h roles.h eiattr.h px.h px_isel.h px_asm.h px_cc.h sched.h px_sm8x.h px_super.h

# With microbuild on PATH or in ~/.local/bin (github.com/SuperOptimizer/microbuild; or MB=path) the tools are built by it
# from BUILD (the same bytes; the library's sources compiled once for both tools, cached by content) and copied here;
# without it (MB=, or not installed) by the rules below.
MB ?= $(firstword $(shell command -v microbuild 2>/dev/null) $(wildcard $(HOME)/.local/bin/microbuild))
ifneq ($(strip $(MB)),)
pxtool sasstool pxreduce pxdiff: mb-force
	@CC='$(CC)' $(MB) $(if $(findstring s,$(firstword -$(MAKEFLAGS))),-s) $(patsubst -j,,$(filter -j%,$(MAKEFLAGS))) :$@ && cp -p build/$@ $@
mb-force:
.PHONY: mb-force
else
pxtool: $(PXSRC) $(HDRS) hazard.c
	$(CC) $(CFLAGS) -o $@ $(PXSRC) -lm

sasstool: $(SRC) remark.c remark.h sass.h cubin.h pass.h roles.h eiattr.h px.h px_isel.h px_asm.h px_cc.h sched.h px_sm8x.h px_super.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

# pxreduce: shrink a differential PTX case (CASEDIR: k.ptx, case.txt) to CASEDIR.min/; tests/pxreduce.sh
pxreduce: pxreduce.c
	$(CC) $(CFLAGS) -o $@ pxreduce.c

# pxdiff: the GPU half of pxdiff.sh, the own-SASS-against-ptxas predicate (libcuda.so.1 opened at run time)
pxdiff: pxdiff.c
	$(CC) $(CFLAGS) -o $@ pxdiff.c -ldl

endif

tables:
	python3 gen/mktab.py sm120.def sasstab.c

check: sasstool
	python3 corpus.py $(WORK) $(PTX)

# the CPU tests: each builds what it needs into $$TMPDIR (the tree stays clean: microc checks its vendored copy)
test: check-public
	@CC=$(CC) sh tests/pxasm.sh
	@CC=$(CC) sh tests/pxreduce.sh
	@CC=$(CC) sh tests/pxstale.sh
	@CC=$(CC) sh tests/pxstall.sh
	@CC=$(CC) sh tests/pxhazard.sh
	@CC=$(CC) sh tests/golden.sh
	@if [ -n "$(MCC)" ]; then sh tests/pxhost.sh $(dir $(MCC)); fi

check-public:
	@sh tools/check-public.sh

clean:
	rm -f sasstool pxtool pxreduce pxdiff

.PHONY: tables check test check-public clean
