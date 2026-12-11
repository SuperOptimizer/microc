#!/bin/sh
# tests/smi.sh MCC: mcuda-smi (cuda/nvrm/smi.c) built by MCC and checked on this machine's GPUs: it answers through the RM
# API (not libcuda's fallback); every query field parses; and where nvidia-smi runs, the same memory.total and
# memory.reserved, and memory.used within 64 MiB (nvidia-smi's read between two of ours: other processes move it)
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
    # (nvidia-smi read between two of ours, its used within theirs +-64 MiB: other processes move memory while each
    # runs; up to 5 tries, a busy GPU's)
    ok=0
    for try in 1 2 3 4 5; do
        "$S" --query index,memory.total,memory.reserved,memory.used > "$T/a"
        nvidia-smi --query-gpu=index,memory.total,memory.reserved,memory.used --format=csv,noheader,nounits > "$T/b"
        "$S" --query index,memory.total,memory.reserved,memory.used > "$T/c"
        paste -d, "$T/a" "$T/b" "$T/c" | awk -F', *' '{ lo = $4 < $12 ? $4 : $12; hi = $4 < $12 ? $12 : $4
            if ($1 != $5 || $2 != $6 || $3 != $7 || $8 < lo - 64 || $8 > hi + 64) { print "gpu " $1 ": total, reserved, used " $2 " " $3 " " lo "-" hi ", nvidia-smi " $6 " " $7 " " $8; bad = 1 } } END { exit bad }' > "$T/d" && { ok=1; break; }
        sleep 1
    done
    [ $ok = 1 ] || { echo "FAIL smi: not nvidia-smi's numbers: $(tr '\n' ';' < "$T/d")"; bad=1; }
    [ $bad = 0 ] && echo "ok smi: $(wc -l < "$T/a") GPUs, as nvidia-smi"
else
    [ $bad = 0 ] && echo "ok smi: $(wc -l < "$T/q") GPUs (no nvidia-smi to compare)"
fi
exit $bad
