#!/usr/bin/env python3
"""evalorder.py FILE.c...: calls whose arguments run, between them, more than one call with an effect (a register made,
an instruction emitted). C leaves the order of a call's arguments unspecified (gcc on x86-64 evaluates them right to
left, mcc left to right), so such a call numbers registers or orders instructions by the host compiler: the own SASS
assembler built by gcc and by mcc made different cubins. Effects: the seed functions below and, transitively, every
function of the files given that calls one. Prints FILE:LINE: CALL for each such call; exit 1 if any."""
import re, sys

SEEDS = {"newv", "newi", "E", "malloc", "calloc", "realloc", "free"}
IDENT = re.compile(r"[A-Za-z_]\w*")
KEYWORDS = {"if", "while", "for", "switch", "return", "sizeof", "defined", "do", "else", "case", "_Alignof", "__typeof__"}


def strip(src):
    """comments, strings and character constants blanked (lengths and newlines kept)"""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j])); i = j
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        elif c in "\"'":
            j = i + 1
            while j < n and src[j] != c:
                j += 2 if src[j] == "\\" else 1
            out.append(c + " " * (j - i - 1) + c); i = j + 1
        elif c == "#" and (i == 0 or src[i - 1] == "\n"):   # preprocessor lines (and their continuations)
            j = i
            while True:
                k = src.find("\n", j)
                if k < 0: k = n; break
                if src[k - 1] != "\\": break
                j = k + 1
            out.append(re.sub(r"[^\n]", " ", src[i:k])); i = k
        else:
            out.append(c); i += 1
    return "".join(out)


def close(s, i):
    """the index of the bracket closing the one at i"""
    d = 0
    for j in range(i, len(s)):
        if s[j] in "([{": d += 1
        elif s[j] in ")]}":
            d -= 1
            if not d: return j
    return len(s)


def calls(s):
    """(name, index of its '(') of every call in s"""
    for m in IDENT.finditer(s):
        j = m.end()
        while j < len(s) and s[j] in " \t\n": j += 1
        if j < len(s) and s[j] == "(" and m.group() not in KEYWORDS: yield m.group(), j


def split_args(s, i):
    """the top-level arguments of the call whose '(' is at i, as (start, end)"""
    e, out, d, a = close(s, i), [], 0, i + 1
    for j in range(i + 1, e):
        if s[j] in "([{": d += 1
        elif s[j] in ")]}": d -= 1
        elif s[j] == "," and not d: out.append((a, j)); a = j + 1
    out.append((a, e))
    return out


def functions(s):
    """name -> body of each function definition at file level"""
    fns, d, i = {}, 0, 0
    while i < len(s):
        c = s[i]
        if c == "{":
            if d == 0:
                head = s[max(0, i - 400):i]
                m = re.search(r"([A-Za-z_]\w*)\s*\([^;{}]*\)\s*$", head)
                e = close(s, i)
                if m: fns[m.group(1)] = s[i:e + 1]
                i = e + 1
                continue
            d += 1
        i += 1
    return fns


def main(paths):
    srcs = {p: strip(open(p, encoding="latin-1").read()) for p in paths}
    fns = {}
    for s in srcs.values(): fns.update(functions(s))
    eff = set(SEEDS)
    while True:   # the closure: a function calling one with an effect has one
        more = {f for f, b in fns.items() if f not in eff and any(n in eff for n, _ in calls(b))}
        if not more: break
        eff |= more
    bad = 0
    for p, s in srcs.items():
        for name, i in calls(s):
            args = split_args(s, i)
            hit = [a for a in args if any(n in eff for n, _ in calls(s[a[0]:a[1]]))]
            if len(hit) > 1:
                line = s.count("\n", 0, i) + 1
                print("%s:%d: %s(...): %d arguments with effects" % (p, line, name, len(hit)))
                bad += 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
