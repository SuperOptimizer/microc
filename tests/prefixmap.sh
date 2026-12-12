#!/bin/sh
# prefixmap.sh MCC: -ffile-prefix-map=OLD=NEW makes a -g object (DW_AT_comp_dir, DW_AT_name, the line table) and
# __FILE__ the same from any directory, so build caches keyed without the directory can share it; -fdebug-prefix-map
# the debug paths only (gcc's: __FILE__ keeps its spelling), -fmacro-prefix-map __FILE__ only; the last matching wins.
MCC=$1
case "$MCC" in /*) ;; *) MCC=$PWD/$MCC ;; esac
T=${TMPDIR:-/tmp}/mccpfx.$$
pass=0; fail=0
is() { if [ "$2" = "$3" ]; then pass=$((pass + 1)); else fail=$((fail + 1)); echo "FAIL: prefixmap: $1: got '$2', want '$3'"; fi; }
for d in a b; do
    mkdir -p $T/$d/src
    printf 'const char *f(void) { return __FILE__; }\nint g(int x) { return x * 3 + 1; }\n' > $T/$d/src/t.c
    (cd $T/$d && "$MCC" --target=x86_64-linux-gnu -g -c -ffile-prefix-map=$T/$d=. src/t.c -o f.o &&
        "$MCC" --target=x86_64-linux-gnu -g -c -fdebug-prefix-map=$T/$d=/x $T/$d/src/t.c -o d.o &&
        "$MCC" --target=x86_64-linux-gnu -g -c -fmacro-prefix-map=$T/$d=/m $T/$d/src/t.c -o m.o &&
        "$MCC" --target=x86_64-linux-gnu -g -c -ffile-prefix-map=$T=/no -ffile-prefix-map=$T/$d=/y $T/$d/src/t.c -o l.o) ||
        { fail=$((fail + 1)); echo "FAIL: prefixmap: compile in $d"; }
done
is "file map: objects from two directories" "$(cmp -s $T/a/f.o $T/b/f.o && echo same)" same
is "file map: no directory left" "$(grep -c "$T" $T/a/f.o)" 0
is "debug map: the debug paths" "$(grep -c "$T/a" $T/a/d.o)" 1
is "debug map: __FILE__ kept" "$(strings $T/a/d.o | grep -c "^$T/a/src/t.c$")" 1
is "macro map: __FILE__" "$(strings $T/a/m.o | grep -c '^/m/src/t.c$')" 1
is "the last matching wins" "$(strings $T/a/l.o | grep -q '^/y/src/t.c$' && echo yes)" yes
is "the last matching wins: none of the first" "$(strings $T/a/l.o | grep -c '^/no')" 0
rm -rf $T
echo "prefixmap: $pass passed, $fail failed"
[ $fail = 0 ]
