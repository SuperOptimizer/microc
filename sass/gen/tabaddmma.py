#!/usr/bin/env python3
"""tabaddmma.py SCHEDTAB NEW.c: the tensor products a table lacks, from `sasstool lat` on more of ptxas's code.

schedtab89.c had no QMMA (sm_89's fp8 mma.sync, all nwc's fp8 convolutions on Ada): the scheduler drains what it
does not know, a full wait behind every product. NEW.c (sasstool lat over ptxas -arch sm_89 cubins of nwc's fp8 and
bf16 kernels) has it. Every key of NEW.c that is a product (MMA) and not in SCHEDTAB is added with its pairs
(either side), and every other key of NEW.c those pairs name and SCHEDTAB lacks; nothing of SCHEDTAB changes.

    for f in q89/*.ptx; do ptxas -arch sm_89 -O3 -o $f.cubin $f; done
    SASS_SM=89 sasstool lat q89/*.cubin > st89q.c
    python3 sass/gen/tabaddmma.py sass/schedtab89.c st89q.c
"""
import re, sys

K = re.compile(r'\{"((?:[^"\\]|\\.)*)", (\d+), (\d+), (\d+), (\d+)\},')
P = re.compile(r'\{(\d+),(\d+),(\d+),(\d+)\}')


def load(f):
    s = open(f).read()
    i, j = s.index('_tab_keys[] = {'), s.index('_tab_pairs[] = {')
    keys = [m.groups() for m in K.finditer(s[i:j])]
    pairs = [tuple(map(int, m.groups())) for m in P.finditer(s[j:s.index('};', j)])]
    return s, keys, pairs


def main():
    ft, fn = sys.argv[1], sys.argv[2]
    s, keys, pairs = load(ft)
    _, nk, np_ = load(fn)
    idx = {k[0]: i for i, k in enumerate(keys)}
    mma = {i for i, k in enumerate(nk) if 'MMA' in k[0] and k[0] not in idx}
    want = set(mma)
    for a, b, t, g in np_:
        if a in mma or b in mma:
            want.add(a)
            want.add(b)
    add = sorted(i for i in want if nk[i][0] not in idx)
    for i in add:
        idx[nk[i][0]] = len(keys)
        keys.append(nk[i])
    have = {(a, b, t) for a, b, t, g in pairs}
    n0 = len(pairs)
    for a, b, t, g in np_:
        if a in mma or b in mma:
            q = (idx[nk[a][0]], idx[nk[b][0]], t)
            if q not in have:
                have.add(q)
                pairs.append(q + (g,))
    pairs.sort()
    i, j = s.index('_tab_keys[] = {'), s.index('};', s.index('_tab_keys[] = {'))
    s = s[:i] + '_tab_keys[] = {\n' + ''.join('    {"%s", %s, %s, %s, %s},\n' % k for k in keys) + s[j:]
    s = re.sub(r'(_tab_nkeys = )\d+;', lambda m: '%s%d;' % (m.group(1), len(keys)), s)
    i = s.index('_tab_pairs[] = {')
    j = s.index('};', i)
    body = [('{%d,%d,%d,%d}' % p) for p in pairs]
    s = s[:i] + '_tab_pairs[] = {\n' + ''.join(','.join(body[q:q + 8]) + ',\n' for q in range(0, len(body), 8)) + s[j:]
    s = re.sub(r'(_tab_npairs = )\d+;', lambda m: '%s%d;' % (m.group(1), len(pairs)), s)
    if '(tabaddmma.py' not in s:
        s = s.replace('#include "sched.h"', '/* (tabaddmma.py: %d keys, %d pairs of tensor products added) */\n#include "sched.h"' % (len(add), len(pairs) - n0), 1)
    open(ft, 'w').write(s)
    print('tabaddmma: %d keys (%d products), %d pairs added' % (len(add), len(mma), len(pairs) - n0))


main()
