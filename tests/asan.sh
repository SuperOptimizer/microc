#!/bin/sh
# asan.sh [TARGETS...]: the tests with a compiler that checks itself. A copy of the tracked sources is made in
# build/asan/tree and stage 0 is built there by the system's compiler with the address and undefined-behaviour
# sanitizers and -DMCC_MOVE_TABLES (mcc.h: every table that grows moves each time something is added, so a pointer
# into it held across the addition is a use after free that is seen wherever the tests go). Then `make TARGETS` there
# (default: all x64 test test-x64 test-asan-rt, test-x64 with X64_SSH=local; the last is the CUDA run time on the
# CPU built with the sanitizers too, cuda/tests/asanrt.sh): any complaint of a sanitizer ends that compilation
# with an error, which the tests count as a failure. Not in `make test`: it takes several times as long.
#   CC=cc   the system's compiler (gcc or clang with -fsanitize=address,undefined)
#   ASAN_SURVEY=1   a complaint does not end the compilation (to see all of them in one run of a large build, say
#                   `ASAN_SURVEY=1 sh tests/asan.sh all x64 tools hostfs EXT=dir 2> log`; then nothing fails: read the log)
set -e
[ -f src/parse.c ] || { echo "tests/asan.sh: run in the top directory of the tree"; exit 2; }
T=build/asan/tree
mkdir -p $T
if git rev-parse --git-dir > /dev/null 2>&1; then
    git ls-files -z | tar -c --null -T - -f - | tar -x -f - -C $T
else
    tar -c --exclude=./build -f - . | tar -x -f - -C $T
fi
ASAN_OPTIONS=detect_leaks=0:${ASAN_OPTIONS:-}; UBSAN_OPTIONS=print_stacktrace=1:${UBSAN_OPTIONS:-}
export ASAN_OPTIONS UBSAN_OPTIONS
S="${CC:-cc} -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g"
if [ -n "$ASAN_SURVEY" ]; then
    S="${CC:-cc} -fsanitize=address,undefined -fsanitize-recover=all -fno-omit-frame-pointer -g"
    ASAN_OPTIONS=halt_on_error=0:$ASAN_OPTIONS
fi
[ $# -gt 0 ] || set -- all x64 test test-x64 test-asan-rt
t0=$(date +%s)
# (stage 0 by itself: CC and CFLAGS given to make would also reach the test scripts, which have variables of those names)
make -C $T CC="$S" CFLAGS="-std=gnu99 -O1 -w -DMCC_MOVE_TABLES" build/stage0/mcc
X64_SSH=${X64_SSH:-local} make -C $T "$@"
if [ -n "$ASAN_SURVEY" ]; then
    echo "asan: make $* done, $(( $(date +%s) - t0 )) s; the complaints, if any, are in what was printed (\"runtime error\", \"AddressSanitizer\")"
else
    echo "asan: make $* without a complaint, $(( $(date +%s) - t0 )) s"
fi
