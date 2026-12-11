#!/bin/sh
# ownoracle.sh WORK [N] FILE_OR_DIR...: the encoder oracle on our own SASS. corpus.py measures the tables on ptxas's
# words; this measures them on the words our assembler writes. Every PTX file given (a directory: its *.ptx, e.g. an
# NWC_CACHE; N > 0: N of them, spread over the list) is made a cubin by `pxtool bench` as the run time makes a kernel's,
# and corpus.py gives those cubins to nvdisasm and to sasstool: every distinct word must be one nvdisasm takes, decode
# and encode back to itself, and print as nvdisasm prints it (sasstool check), and every file must re-encode byte for
# byte (sasstool rt). A word our assembler makes and nvdisasm reads otherwise is a wrong encoding nothing at run time
# would show until the instruction misbehaves.
#   CUDA_BIN (nvdisasm; default /usr/local/cuda-13/bin), JOBS (default 12), SASS_SM (the tables, default 120). No GPU.
# Texts that call the device library (__mcuda_*: linked in by the run time) are left out; texts pxtool refuses are
# counted, with the first reasons.
W=$1; shift
N=0
case "$1" in ''|*[!0-9]*) ;; *) N=$1; shift;; esac
[ -n "$W" ] && [ $# -gt 0 ] || { echo "usage: ownoracle.sh WORK [N] FILE_OR_DIR..."; exit 2; }
H=$(cd "$(dirname "$0")" && pwd)
J=${JOBS:-12}
mkdir -p $W/own $W/db
SRC="pxtool.c remark_tool.c sass.c sasstab.c cubin.c pass.c roles.c flow.c sched.c schedtab.c pxpass.c px_parse.c px_isel.c px_ra.c px_asm.c px_cc.c px_elf.c sasstab89.c schedtab89.c schedtab86.c px_sm8x.c px_super.c sasstab103.c schedtab103.c"
(cd $H && ${CC:-cc} -O2 -w -o $W/pxtool $SRC) || { echo "ownoracle: cannot build pxtool"; exit 2; }
(cd $H && make -s sasstool > /dev/null) || { echo "ownoracle: cannot build sasstool"; exit 2; }
for a in "$@"; do
    if [ -d "$a" ]; then find "$a" -maxdepth 1 -name '*.ptx'; else echo "$a"; fi
done | sort > $W/all.txt
n=$(wc -l < $W/all.txt)
if [ "$N" -gt 0 ] && [ "$n" -gt "$N" ]; then
    s=$((n / N)); i=0
    while read -r f; do [ $((i % s)) = 0 ] && echo "$f"; i=$((i + 1)); done < $W/all.txt | head -n $N > $W/list.txt
else cp $W/all.txt $W/list.txt; fi
# (the device library's callers left out)
while read -r f; do grep -q "call.*__mcuda_" "$f" || echo "$f"; done < $W/list.txt > $W/texts.txt
echo "ownoracle: $(wc -l < $W/texts.txt) texts of $n (the device library's callers left out)"
xargs -P $J -n 16 $W/pxtool bench $W/own < $W/texts.txt > $W/bench.log 2>&1
nc=$(find $W/own -name '*.cubin' | wc -l)
echo "ownoracle: $nc cubins; refused: $(grep -ci 'refus\|cannot\|error' $W/bench.log)"
grep -i 'refus\|cannot\|error' $W/bench.log | sed 's/^[^:]*: //' | sort | uniq -c | sort -rn | head -5
JOBS=$J python3 $H/corpus.py $W/db $W/own
