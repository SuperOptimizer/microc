#!/bin/sh
# asmreg.sh MCC CUDAINC: inline-assembly operands constrained to registers are registers in the PTX, constants too (tests/asmreg/k.cu);
# with a ptxas on PATH (or PTXAS=), the module assembles for sm_120a. No GPU.
M=${1:?MCC}; I=${2:?CUDA include dir}; T=build/test/asmreg; mkdir -p $T
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { echo "FAIL asmreg: $1"; fail=$((fail + 1)); }
if $M -isystem $I -include $I/mcuda_device.h --cuda-arch=1200a -c tests/asmreg/k.cu -o $T/k.o --ptx-out=$T/k.ptx > $T/k.log 2>&1; then
    grep 'mma.sync' $T/k.ptx | grep -q '2139062143' && bad "mma: a constant scale as an immediate" || ok
    grep 'add.s32' $T/k.ptx | grep -qE 'add.s32 %r[0-9]+, 5,' && bad "add.s32: the constant as an immediate" || ok
    grep 'add.s64' $T/k.ptx | grep -qE 'add.s64 %rd[0-9]+, 7,' && bad "add.s64: the constant as an immediate" || ok
    grep 'mma.sync' $T/k.ptx | grep -q '{0, 0}' && ok || bad "mma: the \"n\" operands are not numbers"
    P=${PTXAS:-$(command -v ptxas || echo /usr/local/cuda/bin/ptxas)}
    if [ -x "$P" ]; then
        "$P" -arch=sm_120a $T/k.ptx -o $T/k.cubin > $T/k.pas 2>&1 && ok || bad "ptxas: $(head -2 $T/k.pas)"
    fi
else bad "compile: $(tail -2 $T/k.log)"; fi
echo "asmreg: $pass passed, $fail failed"
[ $fail = 0 ]
