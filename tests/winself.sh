#!/bin/sh
# winself.sh DIR: mcc on Windows, from Linux (WSL). DIR/mcc cross-builds mcc.exe; that, on Windows, builds mcc and the C
# library again (its scripts run by our own shell and tools, rootfs/mkwinbox.sh), and the bytes must be the same. Then what
# it makes there runs: a program, one of an archive, a shared object, a make with parallel jobs.
#   WIN_DIR   as in tests/win.sh
D=$(cd "$1" && pwd)
case $(uname -r) in *icrosoft*) ;; *) echo "tests/winself.sh: not in WSL"; exit 1;; esac
W=${WIN_DIR:-/mnt/c/Users/$(basename "$(wslpath "$(cmd.exe /c 'echo %USERPROFILE%' 2>/dev/null | tr -d '\r')")")/win/t}/self
rm -rf "$W"; mkdir -p "$W/one/windows-x64/lib" "$W/two" || exit 1
LC_ALL=C; export LC_ALL
f=0
is() { if [ "$2" = "$3" ]; then echo "ok $1"; else echo "FAIL $1: $2"; f=1; fi; }
$D/mcc --target=x86_64-windows ${FPFLAGS--ffast-math} -o "$W/one/mcc.exe" src/*.c || exit 1
cp -R $D/windows-x64/include "$W/one/windows-x64/"; cp $D/windows-x64/lib/crt1.o $D/windows-x64/lib/libc.a "$W/one/windows-x64/lib/"
MCC=$D/mcc OBJ=build/winbox sh rootfs/mkwinbox.sh "$W/bin" || exit 1
cp -R src sass libc cuda "$W/"
cd "$W" || exit 1
cat > go.sh <<'XE'
one/mcc.exe -ffast-math -o two/mcc.exe src/*.c && sh libc/mkwinlibc.sh two/mcc.exe two
XE
PATH=$W/bin:/usr/bin:/bin WSLENV=PATH/l bin/sh.exe go.sh; is "mcc and the C library built on Windows" $? 0
for x in mcc.exe windows-x64/lib/crt1.o windows-x64/lib/libc.a; do cmp -s one/$x two/$x; is "$x is the cross-built one" $? 0; done
printf 'int f(void) { return 40; }\n' > f.c
printf 'int f(void);\n#include <stdio.h>\nint main(void) { printf("%%d\\n", f() + 2); return 0; }\n' > m.c
printf 'int g(void) { return 9; }\n' > g.c
printf '#include <dlfcn.h>\n#include <stdio.h>\nint main(void) { void *h = dlopen("./g.so", RTLD_NOW); printf("%%d\\n", h ? ((int (*)(void))dlsym(h, "g"))() : -1); return 0; }\n' > d.c
printf 'all: m.exe d.exe g.so\nm.exe: m.o libf.a\n\ttwo/mcc.exe -o $@ m.o -L. -lf\nlibf.a: f.o\n\ttwo/mcc.exe ar $@ f.o\n%%.o: %%.c\n\ttwo/mcc.exe -O2 -c -o $@ $<\nd.exe: d.c\n\ttwo/mcc.exe -o $@ d.c\ng.so: g.c\n\ttwo/mcc.exe -shared -fPIC -o $@ g.c\n' > Makefile
PATH=$W/bin:/usr/bin:/bin WSLENV=PATH/l two/mcc.exe make -s -j4; is "make -j4" $? 0
is "objects and an archive linked" "$(./m.exe)" 42
is "a shared object" "$(./d.exe)" 9
exit $f
