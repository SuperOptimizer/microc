#!/bin/sh
# all.sh SCRATCH: every probe of this directory on the pod: ptxas -O3 against our code in its cubin (go.sh) and
# against a cubin of our own (ego.sh)
SP=$1; D=$(dirname $0)
for k in "l1 k_loc" "g1 k_g1" "sp1 k_sp1" "c1 k_c1" "d1 k_d1" "m1 k_m1" "m2 k_m2" "s1 k_s1" "c2 k_c2" "e1 k_e1" "f1 k_f1" "f1 k_f2" "rn1 k_rn" "sq2 k_sq" "cv1 k_cv" "rd1 k_rd" "rc1 k_rc" "mm1 k_mm" "ba1 k_ba" "br1 k_br" "fo1 k_fo" "bs1 k_bs_w512"; do
  set -- $k
  sh $D/go.sh $SP $D/$1.ptx $2 | tail -1
  sh $D/ego.sh $SP $D/$1.ptx $2 | tail -1
done
