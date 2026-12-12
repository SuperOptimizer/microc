#!/bin/sh
# go.sh SCRATCH FILE.ptx KERNEL...: ptxas -O3 on the pod, our code put into its cubin here, both run there
SP=$1; f=$2; b=$(basename ${f%.ptx}); shift; shift
# (the pod from the environment: PX_REMOTE=user@host: as scp names it, PX_SCP the scp command with its port and key,
#  PX_SRC this source tree)
: "${PX_REMOTE:?PX_REMOTE=user@host: the pod}"; PX_SRC=${PX_SRC:-$(cd "$(dirname "$0")/../../.." && pwd)}
S=${PX_SCP:-scp -q}
$S $f $PX_SRC/sass/exp/px/krun.c $PX_SRC/sass/exp/px/cmp.sh $PX_REMOTE/root/px/ || exit 1
$SP/pod "export PATH=/usr/local/cuda/bin:\$PATH; cd /root/px && ptxas -arch=sm_120a -O3 -o $b.O3.cubin $b.ptx 2>&1 | grep -v warning" 
$S $PX_REMOTE/root/px/$b.O3.cubin $SP/px/run/ || exit 1
$SP/px/pxtool cc $SP/px/run/$b.O3.cubin $f $SP/px/run/$b.ours.cubin > $SP/px/run/$b.cc.log || exit 1
cat $SP/px/run/$b.cc.log
# (a kernel that was kept is ptxas's code twice: no test)
grep -q ": kept" $SP/px/run/$b.cc.log && { echo "$b: KEPT, nothing compared"; exit 1; }
$S $SP/px/run/$b.ours.cubin $PX_REMOTE/root/px/ || exit 1
for k in "$@"; do $SP/pod "sh /root/px/cmp.sh $b $k"; done
