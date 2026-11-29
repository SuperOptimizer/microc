#!/bin/sh
# ego.sh SCRATCH FILE.ptx KERNEL: a cubin of our own from the PTX (pxtool elf, no ptxas), run on the pod against
# what ptxas -O3's code gave (NAME.ref.out there, from go.sh)
SP=$1; f=$2; b=$(basename ${f%.ptx}); k=$3
S="scp -q -P 27381 -i $HOME/.ssh/id_ed25519"
$SP/px/pxtool elf $SP/px/run/$b.elf.cubin $f > $SP/px/run/$b.elf.log 2>&1 || { echo "$b: $(tail -1 $SP/px/run/$b.elf.log)"; exit 1; }
$S $SP/px/run/$b.elf.cubin root@213.173.104.72:/root/px/ || exit 1
$SP/pod "cd /root/px && ./krun $b.elf.cubin $k > $b.elf.out 2>&1; a=\$(cut -d: -f2 $b.ref.out); b=\$(cut -d: -f2 $b.elf.out); if [ \"\$a\" = \"\$b\" ]; then echo \"$b $k: our cubin: same \$a\"; else echo \"$b $k: our cubin: DIFFER\"; cat $b.ref.out $b.elf.out | cut -c1-200; fi"
