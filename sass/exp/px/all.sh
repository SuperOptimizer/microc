#!/bin/sh
# all.sh SCRATCH: every probe of this directory through go.sh (ptxas -O3 against our code, on the pod)
SP=$1; D=$(dirname $0)
for k in "l1 k_loc" "g1 k_g1" "sp1 k_sp1" "c1 k_c1" "d1 k_d1" "m1 k_m1" "m2 k_m2" "s1 k_s1"; do
  set -- $k
  sh $D/go.sh $SP $D/$1.ptx $2 | tail -1
done
