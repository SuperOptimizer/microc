#!/bin/sh
# enccheck.sh AMDTOOL OPS [MCPU [GFXV]]: every instruction of OPS (cuda/amd/gcn_ops.txt) through amdtool's encoder, compared
# with LLVM's assembler (LLVM_MC, default llvm-mc; a check only). Prints the differences; exit 1 if any.
T=$1; OPS=$2; CPU=${3:-gfx1030}; V=${4:-100300}
MC=${LLVM_MC:-llvm-mc}
"$T" enc "$OPS" $V > /tmp/enccheck.$$ || true
bad=0; n=0
while IFS= read -r l; do
    case "$l" in "#"*) echo "$l"; bad=$((bad+1)); continue;; esac
    txt=${l%% ; *}; rest=${l#* ; }; ours=${rest%% ; *}
    ref=$(echo "$txt" | $MC -arch=amdgcn -mcpu=$CPU -show-encoding 2>&1 | sed -n 's/.*encoding: \(\[[^]]*\]\).*/\1/p' | tr -d ' ')
    n=$((n+1))
    if [ "$ref" != "$ours" ]; then echo "DIFF $txt: ours $ours llvm $ref"; bad=$((bad+1)); fi
done < /tmp/enccheck.$$
rm -f /tmp/enccheck.$$
echo "enccheck $CPU: $n checked, $bad differ"
[ $bad = 0 ]
