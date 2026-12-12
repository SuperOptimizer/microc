#!/bin/sh
# tests/gpu_smoke.sh BUILD [GPU]: nvrm on a real GPU, which it should have to itself (two nvrm processes on one GPU are
# fine; nvrm beside another driver's context is too, but timings then mean little): mcuda-smi answers, the spike's
# kernels compile with our own SASS and run (vadd's result checked by nvrmtool), a launch's round trip is timed.
B=${1:-build} G=${2:-0}
T=$(mktemp -d) || exit 2
trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL gpu_smoke: $*"; exit 1; }
"$B/mcuda-smi" -L | grep -q . || fail "mcuda-smi lists no GPU"
"$B/nvrmtool" info "$G" || fail "nvrmtool info"
"$B/nvrmtool" cubin "$(dirname "$0")/../t/vadd.ptx" "$T/vadd.cubin" || fail "vadd.ptx does not compile"
"$B/nvrmtool" run "$T/vadd.cubin" 1000 "$G" || fail "vadd does not run"
echo "ok gpu_smoke"
