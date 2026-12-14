#!/bin/sh
# cusass.sh DIR: a unit compiled with --cuda-sass=own must not link with a run time that would hand its kernels
# to the driver's compiler without a word (one from before the run time read the unit's "// sass: own" line):
# its object names __mcuda_sass_own, which only a run time that reads the line defines (cuda/hw/mod.c, cuda/rt.c).
# A unit compiled without the option, or with --cuda-sass=driver, does not name it. (mcc is DIR/mcc.)
D=${1:?DIR}; T=build/test/cusass; fail=0
mkdir -p $T
while read want opts; do
    $D/mcc ${MCC_FLAGS:--mglibc} -O2 -isystem cuda/devinc -include cuda/devinc/mcuda_device.h --cuda-arch=1200a $opts \
        -c cuda/tests/cufp/minmax.cu -o $T/minmax.o || { echo "FAIL cusass [$opts]: does not compile"; fail=1; continue; }
    got=$(grep -c __mcuda_sass_own $T/minmax.o)
    [ "$got" = "$want" ] || { echo "FAIL cusass [$opts]: __mcuda_sass_own named in $got places of the object, want $want"; fail=1; }
done <<'LIST'
0
0 --cuda-sass=driver
1 --cuda-sass=own
LIST
for f in cuda/hw/mod.c cuda/rt.c; do
    grep -q '^void __mcuda_sass_own(void)' $f || { echo "FAIL cusass: $f does not define __mcuda_sass_own"; fail=1; }
done
[ $fail = 0 ] && echo "cusass: --cuda-sass=own names the run time's __mcuda_sass_own, 3 option sets"
exit $fail
