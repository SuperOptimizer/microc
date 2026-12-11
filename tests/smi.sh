#!/bin/sh
# tests/smi.sh MCC: mcuda-smi (cuda/nvrm/smi.c) built by MCC and checked on this machine's GPUs: it answers through the RM
# API (not libcuda's fallback); every query field parses; and where nvidia-smi runs, the same memory.total and
# memory.reserved, and memory.used / free within 64 MiB (other processes move them between the two calls)
MCC=${1:?usage: tests/smi.sh MCC}
T=$(mktemp -d) || exit 1
trap 'rm -rf "$T"' EXIT
"$MCC" -static -O2 -o "$T/mcuda-smi" "$(dirname "$0")/../cuda/nvrm/smi.c" || { echo "FAIL smi: does not build"; exit 1; }
S=$T/mcuda-smi
[ -e /dev/nvidiactl ] || { echo "skip smi: no NVIDIA GPU"; exit 0; }
bad=0
"$S" > "$T/t" 2>&1 || { echo "FAIL smi: no GPU answered: $(head -2 "$T/t")"; exit 1; }
grep -q '(libcuda)' "$T/t" && { echo "FAIL smi: the RM API did not answer (libcuda's fallback)"; bad=1; }
"$S" --query index,name,pstate,memory.total,memory.used,memory.free,memory.reserved,utilization.gpu,utilization.memory > "$T/q" || { echo "FAIL smi: --query"; bad=1; }
"$S" --query bogus > /dev/null 2>&1 && { echo "FAIL smi: a bad field accepted"; bad=1; }
if command -v nvidia-smi > /dev/null && nvidia-smi -L > /dev/null 2>&1; then
    "$S" --query index,memory.total,memory.reserved,memory.used,memory.free > "$T/a"
    nvidia-smi --query-gpu=index,memory.total,memory.reserved,memory.used,memory.free --format=csv,noheader,nounits > "$T/b"
    paste -d, "$T/a" "$T/b" | awk -F', *' '{ d1 = $4 - $9; d2 = $5 - $10; if ($1 != $6 || $2 != $7 || $3 != $8 || d1 > 64 || d1 < -64 || d2 > 64 || d2 < -64) { print "FAIL smi: gpu " $1 ": total, reserved, used, free " $2 " " $3 " " $4 " " $5 ", nvidia-smi " $7 " " $8 " " $9 " " $10; bad = 1 } } END { exit bad }' || bad=1
    [ $bad = 0 ] && echo "ok smi: $(wc -l < "$T/a") GPUs, as nvidia-smi"
else
    [ $bad = 0 ] && echo "ok smi: $(wc -l < "$T/q") GPUs (no nvidia-smi to compare)"
fi
exit $bad
