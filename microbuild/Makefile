# The bootstrap: microbuild built by mcc (then it can build itself from BUILD).
#   make MCC=~/.local/mcc-<rev>/mcc
MCC ?= $(HOME)/.local/mcc/mcc
EXT ?= $(dir $(MCC))linux-x64/ext
CFLAGS := -static -std=c23 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -isystem $(EXT)/include
SRC := $(sort $(wildcard src/*.c))
build/microbuild: $(SRC) src/mb.h
	@mkdir -p build
	$(MCC) $(CFLAGS) -o $@ $(SRC) -L$(EXT)/lib -lzstd
clean:
	rm -rf build
.PHONY: clean
