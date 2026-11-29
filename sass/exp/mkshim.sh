#!/bin/sh
# mkshim.sh OUT.so SRC... : build the libcuda stand-in (shim.c).  The entries
# to forward are the "cu..." names in SRC (cuda/hw/hw.h).
set -e
H=$(cd "$(dirname "$0")" && pwd); OUT=$1; shift; T=$(mktemp -d)
names=$(cat "$@" | grep -o '"cu[A-Za-z_0-9]*"' | tr -d '"' | sort -u)
[ -n "$names" ] || { echo "mkshim.sh: no entry names in $*"; exit 1; }
{
    echo '.text'
    i=0
    for n in $names; do
        case $n in cuInit|cuModuleLoadData|cuModuleLoadDataEx|cuLinkAddData_v2|cuLinkComplete|cuLinkDestroy) ;; *)
            printf '.globl %s\n.type %s,@function\n%s: jmp *sassshim_slots+%d(%%rip)\n.size %s,.-%s\n' $n $n $n $((i * 8)) $n $n;;
        esac
        i=$((i + 1))
    done
    echo '.section .note.GNU-stack,"",@progbits'
} > $T/fwd.S
{
    echo 'const char *const sassshim_names[] = {'
    for n in $names; do echo "    \"$n\","; done
    echo '    0};'
    echo "void *sassshim_slots[$(echo $names | wc -w) + 1];"
} > $T/names.c
gcc -O2 -fno-stack-protector -U_FORTIFY_SOURCE -shared -fPIC -Wl,-Bsymbolic -o "$OUT" $H/shim.c $T/fwd.S $T/names.c \
    ${PASS_C:-$H/../pass.c} -I$H/.. $H/../sass.c $H/../sasstab.c $H/../cubin.c $H/../roles.c $H/../flow.c $H/../sched.c $H/../schedtab.c \
    $H/../pxpass.c $H/../px_parse.c $H/../px_isel.c $H/../px_ra.c $H/../px_asm.c $H/../px_cc.c $H/../px_elf.c -ldl
