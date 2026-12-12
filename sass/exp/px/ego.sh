#!/bin/sh
# ego.sh SCRATCH FILE.ptx KERNEL: a cubin of our own from the PTX (pxtool elf, no ptxas), run on the pod against
# what ptxas -O3's code gave (NAME.ref.out there, from go.sh)
SP=$1; f=$2; b=$(basename ${f%.ptx}); k=$3
# (the pod from the environment: PX_REMOTE=user@host: as scp names it, PX_SCP the scp command with its port and key,
#  PX_SRC this source tree)
: "${PX_REMOTE:?PX_REMOTE=user@host: the pod}"; PX_SRC=${PX_SRC:-$(cd "$(dirname "$0")/../../.." && pwd)}
S=${PX_SCP:-scp -q}
$SP/px/pxtool elf $SP/px/run/$b.elf.cubin $f > $SP/px/run/$b.elf.log 2>&1 || { echo "$b: $(tail -1 $SP/px/run/$b.elf.log)"; exit 1; }
$S $SP/px/run/$b.elf.cubin $PX_REMOTE/root/px/ || exit 1
$SP/pod "cd /root/px && ./krun $b.elf.cubin $k > $b.elf.out 2>&1; a=\$(cut -d: -f2 $b.ref.out); b=\$(cut -d: -f2 $b.elf.out); if [ \"\$a\" = \"\$b\" ]; then echo \"$b $k: our cubin: same \$a\"; else echo \"$b $k: our cubin: DIFFER\"; cat $b.ref.out $b.elf.out | cut -c1-200; fi"
