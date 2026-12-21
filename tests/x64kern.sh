#!/bin/sh
# x64kern.sh DIR: x86-64 code for a kernel (tests/x64kern). With -mgeneral-regs-only nothing touches a vector register at any
# level, and floating point is refused; with -fno-omit-frame-pointer every function sets up rbp; a link by a script at
# the top 2 GiB keeps the debug information, and drops it when told. (micros, which is built this way, boots from it.)
M=$1/mcc
T=build/x64kern
rm -rf $T; mkdir -p $T
pass=0; fail=0
is() { if [ "$2" = "$3" ]; then pass=$((pass + 1)); else fail=$((fail + 1)); echo "FAIL: x64kern: $1: got '$2', want '$3'"; fi; }
if ! command -v objdump > /dev/null || ! command -v readelf > /dev/null; then echo "tests/x64kern.sh: needs objdump and readelf"; exit 1; fi
F="--target=x86_64-linux-gnu -mno-glibc -march=x86-64-v3 -ffreestanding -mno-red-zone -mcmodel=kernel -fno-strict-aliasing -mgeneral-regs-only -fno-omit-frame-pointer -g"
for o in -O0 -O1 -O2 -O3 -Os; do
    $M $F $o -c -o $T/k.o tests/x64kern/k.c || { is "compile $o" no yes; continue; }
    objdump -d --no-show-raw-insn $T/k.o > $T/k.dis
    is "$o: vector registers" "$(grep -c '%[xyz]mm' $T/k.dis)" 0
    is "$o: functions that set up rbp" "$(grep -c 'mov *%rsp,%rbp' $T/k.dis)" "$(grep -c '^[0-9a-f]* <.*>:' $T/k.dis)"
    $M $F $o -DFLOAT -c -o $T/f.o tests/x64kern/k.c > $T/f.log 2>&1
    is "$o: floating point refused" "$?-$(grep -c 'half: this function needs floating or vector registers' $T/f.log)" 1-1
done
$M $F -O2 -c -o $T/k.o tests/x64kern/k.c
for strip in "" -S; do
    $M elf ld -T tests/x64kern/k.ld $strip -o $T/k.elf $T/k.o; is "link $strip" $? 0
    is "segments $strip" "$(readelf -lW $T/k.elf | awk '$1 == "LOAD" { print $3 }' | tr '\n' ' ')" "0xffffffff80000000 0xffffffff80001000 "
    is "debug sections $strip" "$(readelf -SW $T/k.elf | grep -c '\.debug_line ')" "$([ -z "$strip" ] && echo 1 || echo 0)"
    is "the end of the image $strip" "$(readelf -sW $T/k.elf | awk '$8 == "image_end" { print $2 }')" \
        "$(readelf -SW $T/k.elf | sed 's/\[ */[/' | awk '$2 == ".bss" { print $4, $6 }' | while read -r a n; do printf 'ffffffff%x' $((0x${a#ffffffff} + 0x$n)); done)"
done
echo "x64kern: $pass passed, $fail failed"
[ $fail = 0 ]
