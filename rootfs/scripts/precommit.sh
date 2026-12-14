#!/bin/sh
# scripts/precommit.sh [--all]: refuse site details in a public repo - host names, IP addresses, user names and home
# paths, e-mail addresses other than GitHub's noreply ones, API keys and tokens. Checks the staged changes (the
# pre-commit hook) or, with --all, every tracked file (make test). Words to refuse beyond the patterns (a machine's
# name, a user name) go in .precommit.local, one extended regex a line; git ignores it.
cd "$(git rev-parse --show-toplevel)" || exit 2
pat='(^|[^0-9.])([0-9]{1,3}\.){3}[0-9]{1,3}([^0-9.]|$)'                       # IPv4 addresses
pat="$pat|[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+\.[A-Za-z.]+"                         # e-mail addresses (noreply ones pass below)
pat="$pat|/home/[a-z_][a-z0-9_-]*|/Users/[A-Za-z]|~[a-z_][a-z0-9_-]*/"         # home directories
pat="$pat|(ghp|gho|ghs|hf|sk|xox[bp])_[A-Za-z0-9]{16,}|AKIA[0-9A-Z]{16}|BEGIN [A-Z ]*PRIVATE KEY"   # keys and tokens
pat="$pat|(api[_-]?key|token|secret|password)[\"' ]*[:=][\"' ]*[A-Za-z0-9/+]{12,}"
pat="$pat|ssh [a-z0-9_-]+@[a-z0-9.-]+"                                   # ssh user@host
[ -f .precommit.local ] && while IFS= read -r w; do [ -n "$w" ] && pat="$pat|$w"; done < .precommit.local
ok='noreply@(anthropic\.com|github\.com)|users\.noreply\.github\.com|[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+[ ]*(\(|Release)'
ok="$ok|127\.0\.0\.1|user@host|[a-z]-[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+|echo [0-9]+\.[0-9]+\.[0-9]+\.[0-9]+;;"   # (localhost, placeholders, versions)
if [ "$1" = --all ]; then
    hits=$(git ls-files -z | xargs -0 grep -nIE "$pat" -- 2>/dev/null | grep -vE "$ok" | grep -v '^scripts/precommit.sh:')
else
    hits=$(git diff --cached -U0 --diff-filter=ACM -- . ':!scripts/precommit.sh' | grep '^+' | grep -v '^+++' | grep -nE "$pat" | grep -vE "$ok")
fi
[ -z "$hits" ] && exit 0
echo "precommit: site details in a public repo (move them to config.mk / env, or name them generically):" >&2
echo "$hits" | head -20 >&2
exit 1
