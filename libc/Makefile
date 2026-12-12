# microlibc: mcc's C library. It is built by mcc (github.com/SuperOptimizer/microc), which vendors this repository at
# libc/ and runs these scripts from its own root (sh libc/mklibc.sh ...). Standalone, with an mcc on PATH or MCC=path:
#   make test                  each flavour built into a scratch directory; hello linked and run (x86-64 Linux)
#   make install MCC=... DIR=  the library for arm64 macOS (DIR/lib/libc.a) and for Linux (DIR/linux, DIR/linux-x64)
#                              beside an mcc in DIR
MCC ?= $(shell command -v mcc 2>/dev/null)

test: check-public
	@sh tests/build.sh $(MCC)

install:
	@test -n "$(DIR)" || { echo "make install DIR=dir (an mcc in it)"; exit 1; }
	sh mklibc.sh $(DIR)/mcc $(DIR)
	sh mklxlibc.sh $(DIR)/mcc $(DIR)
	sh mklxlibc.sh $(DIR)/mcc $(DIR) x86_64

check-public:
	@sh tools/check-public.sh

.PHONY: test install check-public
