#!/bin/sh
# std.sh MCC: -std=NAME, every name gcc and clang have for a C standard.
#   tests/std/behave.c       what a program sees (__STDC_VERSION__, __STRICT_ANSI__, // comments, trigraphs, the type
#                            of true), under each of the 30 names: behave.expect, which is what gcc 15 prints (clang 22
#                            differs in c2y's __STDC_VERSION__ alone)
#   tests/std/keywords.expect  per standard, the words that are plain identifiers there ("int WORD = 1;" compiles);
#                            gcc 15 and clang 22 agree on all of it
#   tests/std/NAME.c         a program in something that came or went with a standard; accept.expect says for ten
#                            standards whether it compiles and runs (ok) or is refused (err). As clang 22 has it,
#                            but for u"..." in gnu89 and gnu99 (taken here); gcc 15 differs from clang in four
#                            programs (it refuses #elifdef under -std=c89 to c17 and a declaration in a for under
#                            c89, takes a K&R definition under c23, and takes u"..." under gnu99).
#   and: no -std is gnu23; an unknown name is an error that lists the names; -ansi; -trigraphs; unix and linux.
MCC=$1
D=tests/std
T=${TMPDIR:-/tmp}/mccstd.$$
mkdir -p $T
pass=0; fail=0
ok() { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "FAIL: std: $1"; }
is() { if [ "$2" = "$3" ]; then ok; else bad "$1: got '$2', want '$3'"; fi; }

while read -r line; do
    m=${line%% *}; m=${m%:}
    if "$MCC" -std=$m -w -o $T/behave $D/behave.c 2> $T/err; then is "behave -std=$m" "$m: $($T/behave)" "$line"; else bad "behave -std=$m: $(head -n 1 $T/err)"; fi
done < $D/behave.expect

words="inline restrict asm typeof typeof_unqual bool true false nullptr constexpr alignas alignof static_assert thread_local _Bool _Alignof _Static_assert _Generic _Noreturn _Thread_local _Atomic"
kw() { # kw ID FLAGS...: the words that are identifiers (ID: its files' name, the calls run side by side)
    id=$1; shift
    got=
    for w in $words; do
        printf 'int %s = 1;\nint main(void) { return %s - 1; }\n' $w $w > $T/k$id.c
        if "$MCC" "$@" -w -fsyntax-only $T/k$id.c > /dev/null 2>&1; then got="$got $w"; fi
    done
    echo "$got"
}
# (the standards side by side, J at a time: default the CPUs)
J=${J:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}
n=0
while read -r line; do
    m=${line%% *}; m=${m%:}; n=$((n + 1))
    { echo "$m:$(kw $n -std=$m)" > $T/kw$n; } &
    [ $((n % J)) = 0 ] && wait
done < $D/keywords.expect
{ echo "gnu23:$(kw nostd)" > $T/kwnostd; } &
{ echo "c89:$(kw ansi -ansi)" > $T/kwansi; } &
wait
n=0
while read -r line; do
    m=${line%% *}; m=${m%:}; n=$((n + 1))
    is "keywords -std=$m" "$(cat $T/kw$n)" "$line"
done < $D/keywords.expect
# (no -std: gnu23)
is "keywords with no -std (gnu23)" "$(cat $T/kwnostd)" "$(grep '^gnu23:' $D/keywords.expect)"
printf '#if __STDC_VERSION__ != 202311L || defined __STRICT_ANSI__\n#error not gnu23\n#endif\nint main(void) { bool b = true; return !b; }\n' > $T/d.c
if "$MCC" -fsyntax-only $T/d.c 2> $T/err; then ok; else bad "no -std is not gnu23: $(head -n 1 $T/err)"; fi
is "keywords -ansi (c89)" "$(cat $T/kwansi)" "$(grep '^c89:' $D/keywords.expect)"

i=0
while read -r n m want; do
    i=$((i + 1))
    { if "$MCC" -std=$m -w -o $T/acc$i $D/$n.c > /dev/null 2>&1; then $T/acc$i > /dev/null; got=$?; [ $got = 0 ] && got=ok; else got=err; fi
      echo $got > $T/acc$i.got; } &
    [ $((i % J)) = 0 ] && wait
done < $D/accept.expect
wait
i=0
while read -r n m want; do
    i=$((i + 1))
    is "$n.c -std=$m" "$(cat $T/acc$i.got)" "$want"
done < $D/accept.expect

"$MCC" -std=c24 -fsyntax-only $D/behave.c > $T/out 2>&1
is "an unknown standard: status" "$?" 1
is "an unknown standard: the message names the ones there are" "$(grep -c 'no such standard.* c89 .* gnu23 ' $T/out)" 1
is "the last -std is the one" "$("$MCC" -std=c89 -std=gnu11 -w -o $T/behave $D/behave.c && $T/behave)" "version 201112 stdc 1 slash 4 trigraph 4 true 4"
is "-trigraphs in a GNU mode" "$("$MCC" -std=gnu11 -trigraphs -w -o $T/behave $D/behave.c && $T/behave)" "version 201112 stdc 1 slash 4 trigraph 2 true 4"
is "-fno-trigraphs in a strict mode" "$("$MCC" -std=c99 -fno-trigraphs -w -o $T/behave $D/behave.c && $T/behave)" "version 199901 strict stdc 1 slash 4 trigraph 4 true 4"
printf '#ifdef unix\nu\n#endif\n#ifdef linux\nl\n#endif\n' > $T/ul.c
if [ "$("$MCC" -E -dM -x c /dev/null 2> /dev/null | grep -c '__linux__')" = 1 ] || [ "$(uname -s)" = Linux ]; then
    is "unix and linux are macros in a GNU mode (Linux)" "$("$MCC" -std=gnu17 -E -P $T/ul.c | tr -d '\n ')" "ul"
    is "and are not under -std=c17" "$("$MCC" -std=c17 -E -P $T/ul.c | tr -d '\n ')" ""
fi
rm -rf $T
echo "std: $pass passed, $fail failed"
[ $fail = 0 ]
