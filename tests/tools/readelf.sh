# readelf.sh: mbox's readelf on what mcc makes (an object, a program) and, where the machine has them, on a shared library and a
# dynamic program: first that it reads them at all, then beside binutils' readelf -W, line for line. Without binutils: the first part only.
B=$D/bin
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; }
mkdir t
cat > t/a.c <<'EOC'
int g; extern int e(int); static int s(int x) { return x + 1; } int f(int x) { return e(x) + s(g); } const char *m = "hello";
static int tab[4] = { 1, 2, 3, 4 }; int *p = &tab[2]; __thread int tl;
EOC
cat > t/m.c <<'EOC'
#include <stdio.h>
int e(int x) { return x * 2; } int f(int); int main(void) { printf("%d\n", f(3)); return 0; }
EOC
$D/mcc --hosted -c -o t/a.o t/a.c && $D/mcc --hosted -c -o t/m.o t/m.c && $D/mcc --hosted -o t/prog t/a.o t/m.o || { bad "readelf: mcc made nothing to read"; exit 0; }
PATH=$B; export PATH
unset LC_ALL; LANG=C; export LANG
readelf -h t/prog | grep -q 'Class: *ELF64' && readelf -h t/prog | grep -q 'Type: *EXEC' && ok readelf-header || bad readelf-header
readelf -S t/a.o | grep -q ' \.text  *PROGBITS ' && readelf -s t/a.o | grep -q ' FUNC  *GLOBAL DEFAULT  *[0-9]* f$' && ok readelf-object || bad readelf-object
readelf -l t/prog | grep -q '^  LOAD  ' && readelf -l t/prog | grep -q ' 00  *\.text' && ok readelf-segments || bad readelf-segments
readelf -r t/a.o | grep -q 'R_X86_64_.* e ' && ok readelf-relocations || bad readelf-relocations
readelf -p .rodata t/a.o | grep -q hello && readelf -x .rodata t/a.o | grep -q '^  0x0' && ok readelf-dumps || bad readelf-dumps
readelf -h t/a.c > /dev/null 2> t/err; [ $? = 1 ] && grep -q 'Not an ELF file' t/err && ok readelf-refuses-text || bad readelf-refuses-text
readelf -h t/none > /dev/null 2>&1; [ $? = 1 ] && ok readelf-no-file || bad readelf-no-file
head -c 300 t/prog > t/cut; readelf -hlSsdr t/cut > /dev/null 2>&1; [ $? -le 1 ] && ok readelf-truncated || bad readelf-truncated
mkdir ref; [ -x /usr/bin/readelf ] && ln -s /usr/bin/readelf ref/readelf
R=ref/readelf
$R --version 2>/dev/null | grep -q Binutils || { echo "skip: readelf beside binutils (none on this machine)"; exit 0; }
n=0; nbad=0
files="t/prog t/a.o t/m.o $D/mbox $D/mcc"
for f in /usr/lib/x86_64-linux-gnu/libz.so.1 /usr/bin/git /usr/lib/x86_64-linux-gnu/crt1.o; do [ -f $f ] && files="$files $f"; done
for f in $files; do
    for o in -h -l -S -s --dyn-syms -d -r -e -hlS -hlSsdr "-x .data" "-x 1" "-p .shstrtab" "--file-header --sections" "--segments" "--syms" "--relocs --dynamic" "-x .nothing"; do
        n=$((n + 1))
        readelf -W $o $f > our.out 2> our.err; os=$?
        $R -W $o $f > ref.out 2> ref.err; rs=$?
        if cmp -s our.out ref.out && [ $os = $rs ] && [ "$([ -s our.err ] && echo y)" = "$([ -s ref.err ] && echo y)" ]; then continue; fi
        nbad=$((nbad + 1)); echo "FAIL readelf $o $f: status $os (binutils: $rs)"; diff our.out ref.out | head -6; head -2 our.err ref.err
    done
done
n=$((n + 3))
readelf -W -p .rodata t/m.o > our.out 2>&1; $R -W -p .rodata t/m.o > ref.out 2>&1; cmp -s our.out ref.out || { nbad=$((nbad + 1)); echo "FAIL readelf -p .rodata"; }
readelf -W -n t/prog $D/mbox > our.out 2>&1; $R -W -n t/prog $D/mbox > ref.out 2>&1; cmp -s our.out ref.out || { nbad=$((nbad + 1)); echo "FAIL readelf -n"; }
readelf -W -h t/a.o t/m.o > our.out 2>&1; $R -W -h t/a.o t/m.o > ref.out 2>&1; cmp -s our.out ref.out || { nbad=$((nbad + 1)); echo "FAIL readelf two files"; diff our.out ref.out | head -5; }
[ $nbad = 0 ] && ok "readelf-as-binutils ($n cases)" || bad "readelf-as-binutils: $nbad of $n cases differ"
exit 0
