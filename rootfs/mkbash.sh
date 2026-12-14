#!/bin/sh
# rootfs/mkbash.sh MCC DIR: build GNU bash (gnu.org/software/bash, GPL v3; not ours) from its source with MCC for x86-64 Linux
# against mcc's own C library, statically: DIR/linux-x64/bash/bash. rootfs/mkhostfs.sh puts it into the image as /usr/bin/bash when
# it is there (ufsm's test runner and its tests are bash scripts).
#   EXT=dir   where the unpacked release is: EXT/bash-$VERSION (default: build/ext; libc/ext/fetch.sh fetches and checks it)
# Its configure script and makefiles are not run (as rootfs/mkssh.sh does for Dropbear): libc/ext/bash holds what configure wrote
# for this C library (config.h, buildconf.h, pathnames.h; signames.h = the Linux signal table its mksignames prints, and
# builtins/pipesize.h, which configure measures by running a program), once, with bash's configure inside the hostfs image
# (CC=mcc --without-bash-malloc --disable-nls --enable-static-link --without-curses). The generated sources are made here:
# mksyntax and mkbuiltins are built by MCC for this machine and write syntax.c, builtins/builtins.c, builtext.h and one .c
# per builtins/*.def; version.h by support/mkversion.sh. The object lists are those bash's makefiles build with that config.
set -e
MCC=$1; D=$2
VERSION=${BASH_SRC_VERSION:-5.3}
E=${EXT:-build/ext}
Z=$E/bash-$VERSION
[ -n "$MCC" ] && [ -n "$D" ] || { echo "usage: rootfs/mkbash.sh MCC DIR" >&2; exit 2; }
[ -f $Z/shell.c ] || { echo "mkbash: no $Z (the unpacked release of bash $VERSION)" >&2; exit 1; }
case $MCC in /*) ;; *) MCC=$(pwd)/$MCC;; esac
mkdir -p $D/linux-x64; D=$(cd $D && pwd)
P=$(pwd)/libc/ext/bash
O=$D/linux-x64/obj/bash
PATH=$(cd $D/bin && pwd); LC_ALL=C; export PATH LC_ALL
rm -rf $O $D/linux-x64/bash
mkdir -p $O $D/linux-x64/bash
O=$(cd $O && pwd)
# a copy of the tree: the generated files are written into it, the release stays as it was unpacked
(cd $Z && tar cf - .) | (cd $O && tar xf -)
cp $P/config.h $P/buildconf.h $P/pathnames.h $P/signames.h $O/
cp $P/pipesize.h $O/builtins/
cp $O/include/stdckdint.in.h $O/stdckdint.h
# Linked dynamically against our own libc.so (the third-party libraries stay the static archives); the interpreter it
# names is the loader beside the compiler's libc.so, so that it runs where it is built (the tests), and rootfs/mkhostfs.sh
# gives it the image's when it puts it there. STATIC=1: linked statically, as it used to be.
LINK=-dynamic; [ -z "$STATIC" ] || LINK=-static
# (-Wno-discarded-qualifiers: bash assigns pointers to const to pointers to non-const (builtins/common.c and others):
# an error in mcc, a warning in gcc)
CC="$MCC --target=x86_64-linux-gnu -mno-glibc -std=gnu99 -O2 -Wno-discarded-qualifiers"
# the build tools run here, on this machine: on x86-64 Linux the target's own static form (no system cc / ld needed), elsewhere
# (macOS) mcc's default target
HCC="$MCC -std=gnu99 -O2 -Wno-discarded-qualifiers"
[ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ] && HCC=$CC
# (TOP goes through eval: each value keeps its double quotes, as the makefile's '"..."')
TOP="-DPROGRAM='\"bash\"' -DCONF_HOSTTYPE='\"x86_64\"' -DCONF_OSTYPE='\"linux-gnu\"' -DCONF_MACHTYPE='\"x86_64-pc-linux-gnu\"'"
TOP="$TOP -DCONF_VENDOR='\"pc\"' -DLOCALEDIR='\"/usr/local/share/locale\"' -DPACKAGE='\"bash\"'"
INC="-DHAVE_CONFIG_H -DSHELL -I$O -I$O/include -I$O/lib"
cd $O
sh support/mkversion.sh -b -S . -s release -d $VERSION -o version.h > /dev/null
$HCC -DHAVE_CONFIG_H -I. -I./include -I./lib -o mksyntax mksyntax.c
./mksyntax -o syntax.c
$HCC -DHAVE_CONFIG_H -DSHELL -I. -I./include -I./lib -o builtins/mkbuiltins builtins/mkbuiltins.c
defs="alias bind break builtin caller cd colon command declare echo enable eval getopts exec exit fc fg_bg hash help history
      jobs kill let read return set setattr shift source suspend test times trap type ulimit umask wait reserved pushd shopt
      printf complete mapfile"
(cd builtins
 dl=; for d in $defs; do dl="$dl $d.def"; done
 ./mkbuiltins -externfile builtext.h -includefile builtext.h -structfile builtins.c -noproduction -D . $dl
 for d in $defs; do [ $d = reserved ] || ./mkbuiltins -D . $d.def; done)
# the archives, in the order bash's link line names them
lib() {   # lib DIR NAME OBJ...: DIR/libNAME.a from DIR/OBJ.c, compiled in DIR
    d=$1; n=$2; shift 2; objs=
    for o in "$@"; do
        x=; [ $d/$o = lib/readline/tilde ] && x=-DREADLINE_LIBRARY   # (readline's own copy of tilde.c, as its makefile builds it)
        (cd $d && $CC $INC -I. $x -c $o.c -o $o.o); objs="$objs $d/$o.o"
    done
    rm -f $d/lib$n.a; $MCC ar $d/lib$n.a $objs
}
lib builtins builtins builtins alias bind break builtin caller cd colon command common declare echo enable eval evalfile evalstring \
    exec exit fc fg_bg hash help history jobs kill let mapfile pushd read return set setattr shift source suspend test times trap \
    type ulimit umask wait getopts shopt printf getopt bashgetopt complete
lib lib/glob glob glob strmatch smatch xmbsrtowcs gmisc
lib lib/sh sh clktck clock getenv oslib setlinebuf strnlen itos zread zwrite shtty shmatch eaccess netconn netopen timeval \
    makepath pathcanon pathphys tmpfile stringlist stringvec spell shquote strtrans snprintf mailstat fmtulong fmtullong fmtumax \
    zcatfd zmapfd winsize wcsdup fpurge zgetline mbscmp mbsncmp uconvert ufuncs casemod input_avail mbscasecmp fnxform unicode \
    shmbchar strvis strscpy anonfile compat utf8 random gettimeofday timers wcsnwidth mktime mbschr
lib lib/readline readline readline vi_mode funmap keymaps parens search rltty complete bind isearch display signals util kill \
    undo macro input callback terminal text nls misc history histexpand histfile histsearch shell savestring mbutil tilde colors \
    parse-colors xmalloc xfree compat
lib lib/readline history history histexpand histfile histsearch shell savestring mbutil xmalloc xfree
lib lib/termcap termcap termcap tparam
lib lib/tilde tilde tilde
objs=
for o in shell eval y.tab general make_cmd print_cmd dispose_cmd execute_cmd variables copy_cmd error expr flags jobs subst hashcmd \
    hashlib mailcheck trap input unwind_prot pathexp sig test version alias array arrayfunc assoc braces bracecomp bashhist bashline \
    list stringlib locale findcmd redir pcomplete pcomplib syntax xmalloc; do
    eval "$CC $TOP $INC -c $o.c -o $o.o"
    objs="$objs $o.o"
done
$CC $LINK -o $D/linux-x64/bash/bash $objs builtins/libbuiltins.a lib/glob/libglob.a lib/sh/libsh.a lib/readline/libreadline.a \
    lib/readline/libhistory.a lib/termcap/libtermcap.a lib/tilde/libtilde.a
echo "bash: $D/linux-x64/bash/bash (GNU bash $VERSION, $(wc -c < $D/linux-x64/bash/bash) bytes)"
