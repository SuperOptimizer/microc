#!/bin/sh
# mkdeps.sh: microc's split-out dependencies, vendored at pinned revisions. deps.lock is the one lockfile (its format is
# microbuild's, github.com/SuperOptimizer/microbuild), one row per dep:
#     name  url  sha  path          (# comments and blank lines allowed; rows sorted by name; no path inside another)
# The tree at `path` is exactly `git archive` of url@sha: every file, its bytes and its executable bit, nothing more.
# A fix to a vendored tree goes to the dep's own repo first, then its row here moves (an mcc bump is one gated step).
#     sh mkdeps.sh NAME SHA     the row NAME pinned at SHA (a commit of its url) and its tree re-vendored, both staged
#     sh mkdeps.sh NAME         re-vendor NAME at its pinned sha
#     sh mkdeps.sh --check      every row's tree equals its pin, the rows sorted and apart, no deps.local (make test)
#     sh mkdeps.sh --hash       sha256 of deps.lock without comments and blanks, whitespace normalised: the lock hash
#                               (rootfs/mkinstall.sh writes it to deps.lock beside mcc; caches key on it with mcc's cksum)
# deps.local (git ignores it: `name dir` lines) points microbuild at local checkouts while developing; --check refuses it.
# Fetched revisions are kept in MKDEPS_CACHE (~/.cache/mkdeps): --check runs offline once a pin has been seen.
set -u
cd "$(dirname "$0")" || exit 2
R=$(pwd)
C=${MKDEPS_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/mkdeps}
rows() { sed -e 's/#.*//' -e 's/[[:space:]][[:space:]]*/ /g' -e 's/^ //' -e 's/ $//' deps.lock | grep -v '^$'; }
die() { echo "mkdeps: $*" >&2; exit 1; }
[ -f deps.lock ] || die "no deps.lock in $R"

# the bare cache of NAME holding SHA (fetched from URL when it does not)
have() {
    g="$C/$1.git"
    [ -d "$g" ] || git init -q --bare "$g" || die "$1: cannot make $g"
    if ! git -C "$g" cat-file -e "$3^{commit}" 2>/dev/null; then
        git -C "$g" fetch -q "$2" "$3" 2>/dev/null || git -C "$g" fetch -q "$2" '+refs/heads/*:refs/heads/*' ||
            die "$1: cannot fetch $2"
        git -C "$g" cat-file -e "$3^{commit}" 2>/dev/null || die "$1: $3 is not a commit of $2"
    fi
}
# "mode blob path" of every file of a tree: the pin's (from the cache) or the working tree's (a scratch index)
pinned() { git -C "$C/$1.git" ls-tree -r --full-tree --format='%(objectmode) %(objectname) %(path)' "$2" | sort; }
vendored() {
    idx=$(mktemp) || exit 2
    rm -f "$idx"
    GIT_INDEX_FILE=$idx git add -f -A -- "$1" 2>/dev/null
    (cd "$1" && GIT_INDEX_FILE=$idx git ls-files --format='%(objectmode) %(objectname) %(path)' .) | sort
    rm -f "$idx"
}

case "${1:-}" in
--hash)
    # (microbuild's normalisation, byte for byte: comments off, tabs to spaces, runs of spaces one, ends trimmed, no blanks)
    sed 's/#.*//' deps.lock | tr '\t' ' ' | tr -s ' ' | sed 's/^ //;s/ $//' | grep -v '^$' | sha256sum | cut -d' ' -f1
    ;;
--check)
    bad=0
    [ -e deps.local ] && { echo "mkdeps: deps.local overrides deps.lock: not a pinned tree" >&2; bad=1; }
    rows | awk '{ print $1 }' | sort -c 2>/dev/null || { echo "mkdeps: deps.lock rows are not sorted by name" >&2; bad=1; }
    rows | awk 'NF != 4 || $3 !~ /^[0-9a-f]{40}$/ { print "mkdeps: deps.lock row \"" $0 "\" is not name url sha40 path"; exit 1 }' >&2 || bad=1
    paths=$(rows | awk '{ print $4 }')
    for p in $paths; do for q in $paths; do
        case "$q/" in "$p"/?*) echo "mkdeps: $q is inside $p" >&2; bad=1 ;; esac
    done; done
    rows | while read -r n u s p; do
        have "$n" "$u" "$s"
        T=$(mktemp -d) || exit 2
        pinned "$n" "$s" > "$T/a"
        vendored "$p" > "$T/b"
        if cmp -s "$T/a" "$T/b"; then
            echo "mkdeps: $n ($p) at ${s%"${s#????????????}"}: ok"
        else
            echo "mkdeps: $n: $p is not $u at $s (< the pin, > the tree):" >&2
            diff "$T/a" "$T/b" | grep '^[<>]' | head -20 >&2
            rm -rf "$T"
            exit 1
        fi
        rm -rf "$T"
    done || bad=1
    exit $bad
    ;;
-*|'')
    sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
*)
    n=$1
    row=$(rows | awk -v n="$n" '$1 == n')
    [ -n "$row" ] || die "$n: no row in deps.lock"
    set -- $row "${2:-}"
    u=$2 p=$4 s=${5:-$3}
    have "$n" "$u" "$s"
    s=$(git -C "$C/$n.git" rev-parse "$s^{commit}")
    T=$(mktemp -d) || exit 2
    git -C "$C/$n.git" archive --format=tar "$s" | tar -x -C "$T" || die "$n: archive of $s failed"
    [ -e "$p" ] && git rm -rq --cached -- "$p" > /dev/null 2>&1
    rm -rf -- "$p"
    mkdir -p "$(dirname "$p")"
    mv "$T" "$p" && chmod 755 "$p"
    awk -v n="$n" -v s="$s" '{ split($0, f, /[ \t]+/) } f[1] == n && $0 !~ /^#/ { sub(/[0-9a-f]{40}/, s) } { print }' deps.lock > deps.lock.new &&
        mv deps.lock.new deps.lock
    git add -f -A -- "$p" deps.lock
    echo "mkdeps: $n vendored at $p from $u $s"
    ;;
esac
