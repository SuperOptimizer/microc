#!/bin/sh
# check-public.sh [FILE...]: this repository is public. A tracked file (or each FILE: the pre-commit hook passes the
# staged ones) must not hold an IPv4 address, a home directory (/home/<name>, /Users/<name>), an e-mail address other
# than a no-reply one, or any pattern of .private-patterns (gitignored, one extended regex a line: the machines' and
# people's names, kept out of the repository itself). .public-ok (tracked, one extended regex a line): what looks
# like one of these and is not (a version number, a section of the C standard, QEMU's address for its DNS server). Site details belong in the environment.
cd "$(dirname "$0")/.." || exit 2
if [ $# -gt 0 ]; then files="$*"; else files=$(git ls-files 2>/dev/null || find . -type f ! -path './.git/*'); fi
pat='(^|[^0-9.])([0-9]{1,3}\.){3}[0-9]{1,3}([^0-9.]|$)|/home/[a-z_][a-z0-9_-]*|/Users/[A-Za-z]|[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[a-z]{2,}'
ok='noreply|no-reply|example\.(com|org)|[^0-9]0\.0\.0\.0|127\.0\.0\.1|255\.255\.255\.255'
[ -f .public-ok ] && ok="$ok|$(grep -v '^#' .public-ok | grep -v '^$' | paste -sd'|' -)"
bad=0
for f in $files; do
    [ -f "$f" ] || continue
    case "$f" in *.cubin|*.o|*.a|*.so|*.png|*.gz|*.zst) continue ;; esac
    hits=$(grep -nIE "$pat" "$f" 2>/dev/null | grep -vE "$ok" | grep -vE '^[0-9]+:.*(version|\bv[0-9])')
    if [ -f .private-patterns ]; then
        priv=$(grep -v '^#' .private-patterns | grep -v '^$' | paste -sd'|' -)
        [ -n "$priv" ] && hits="$hits$(grep -nIiE "$priv" "$f" 2>/dev/null)"
    fi
    if [ -n "$hits" ]; then echo "check-public: $f:"; echo "$hits" | head -5; bad=1; fi
done
[ $bad = 0 ] && echo "check-public: ok"
exit $bad
