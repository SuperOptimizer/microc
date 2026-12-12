#!/bin/sh
# vgo.sh SCRATCH DIR: DIR/v.ptx + v.names: ptxas -O3 on the pod, our code into its cubin here, both run there;
# DIR/v.res: kernel, same / DIFF / kept, shape
SP=$1; D=$2
# (the pod from the environment: PX_REMOTE=user@host: as scp names it, PX_SCP the scp command with its port and key,
#  PX_SRC this source tree)
: "${PX_REMOTE:?PX_REMOTE=user@host: the pod}"; PX_SRC=${PX_SRC:-$(cd "$(dirname "$0")/../../.." && pwd)}
S=${PX_SCP:-scp -q}
$S $D/v.ptx $D/v.names $PX_SRC/sass/exp/px/vrun.c $PX_REMOTE/root/px/ || exit 1
$SP/pod "export PATH=/usr/local/cuda/bin:\$PATH; cd /root/px && rm -f v.O3.cubin; ptxas -arch=sm_120a -O3 -o v.O3.cubin v.ptx 2>&1 | head -5; gcc -O1 -w -I/usr/local/cuda/include -o vrun vrun.c -lcuda" || exit 1
rm -f $D/v.O3.cubin; $S $PX_REMOTE/root/px/v.O3.cubin $D/ || { echo "ptxas made no cubin"; exit 1; }
$SP/px/pxtool cc $D/v.O3.cubin $D/v.ptx $D/v.ours.cubin > $D/v.cc.log || { tail -3 $D/v.cc.log; exit 1; }
tail -1 $D/v.cc.log
$S $D/v.ours.cubin $PX_REMOTE/root/px/ || exit 1
$SP/pod "cd /root/px && ./vrun v.O3.cubin v.names > v.ref.out; ./vrun v.ours.cubin v.names > v.ours.out; tail -1 v.ours.out"
$S $PX_REMOTE/root/px/v.ref.out $PX_REMOTE/root/px/v.ours.out $D/ || exit 1
python3 -I - $D <<'PY'
import sys
D=sys.argv[1]
ref=dict(l.split(None,1) for l in open(D+'/v.ref.out') if ' ' in l)
our=dict(l.split(None,1) for l in open(D+'/v.ours.out') if ' ' in l)
kept={l.split()[1].rstrip(':'):l.split('kept',1)[1].strip() for l in open(D+'/v.cc.log') if ': kept' in l}
res=[];n={'same':0,'DIFF':0,'kept':0}
for l in open(D+'/v.names'):
    k,shape,ex=l.rstrip('\n').split('\t')
    r='kept' if k in kept else 'same' if k in our and ref.get(k)==our.get(k) else 'DIFF'
    n[r]+=1; res.append('%s\t%s\t%s\t%s\t%s'%(k,r,shape,ex,kept.get(k,'') if r=='kept' else (our.get(k,'none').strip() if r=='DIFF' else '')))
open(D+'/v.res','w').write('\n'.join(res)+'\n'); print(n)
PY
