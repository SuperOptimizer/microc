#!/bin/sh
# cmp.sh NAME KERNEL: on the pod; NAME.ptx by ptxas -O3, NAME.ours.cubin made from it locally; both run
export PATH=/usr/local/cuda/bin:$PATH
cd /root/px
[ -x krun ] && [ krun -nt krun.c ] || gcc -O1 -w -I/usr/local/cuda/include -o krun krun.c -lcuda
./krun $1.O3.cubin $2 > $1.ref.out; ./krun $1.ours.cubin $2 > $1.ours.out
a=$(cut -d: -f2 $1.ref.out); b=$(cut -d: -f2 $1.ours.out)
if [ "$a" = "$b" ]; then echo "$1 $2: same $a"; else echo "$1 $2: DIFFER"; cat $1.ref.out $1.ours.out; fi
