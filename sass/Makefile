# sass/ - cubin reader/writer and SASS encoder/decoder for sm_120 / sm_120a.
# Stand-alone; nothing here is built by the top-level Makefile.
#
#   make            build ./sasstool from the checked-in tables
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
sasstool: $(SRC) remark.c remark.h sass.h cubin.h pass.h roles.h eiattr.h px.h px_isel.h px_asm.h px_cc.h sched.h px_sm8x.h px_super.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

tables:
	python3 gen/mktab.py sm120.def sasstab.c

check: sasstool
	python3 corpus.py $(WORK) $(PTX)

# pxreduce: shrink a differential PTX case (CASEDIR: k.ptx, case.txt) to CASEDIR.min/; tests/pxreduce.sh
pxreduce: pxreduce.c
	$(CC) $(CFLAGS) -o $@ pxreduce.c

# pxdiff: the GPU half of pxdiff.sh, the own-SASS-against-ptxas predicate (libcuda.so.1 opened at run time)
pxdiff: pxdiff.c
	$(CC) $(CFLAGS) -o $@ pxdiff.c -ldl

clean:
	rm -f sasstool pxreduce pxdiff

.PHONY: tables check clean
