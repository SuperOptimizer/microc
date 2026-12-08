#!/usr/bin/env python3
"""tabmerge.py OLD.c ADD.c OUT.c: schedtab.c with what a second set of ptxas cubins has seen.

`sasstool lat` writes the scheduler's table (sched.h) from one set of cubins: per pair of instruction keys the
smallest sum of stall counts ptxas left between them. The corpus the table in the tree was collected from
(5043 cubins) is not kept, so pairs of kernels that came later are added to it here instead of collecting all
again: OUT is OLD with ADD's keys that OLD has not (with ADD's marks), ADD's pairs that OLD has not, and the
smaller gap where both have the pair (a gap ptxas left is one that suffices, whoever saw it). The marks of
OLD's keys (counted or not, full latency, barriers) stay OLD's.

To add the pairs of a set of PTX files (ultra's kernels, 2026-12-01: conv, wgrad, elem, smoke, gopt, gpack as
`mcc --cuda-arch=1200a --ptx-out=F.ptx -c F.cu` writes them):

    for f in *.ptx; do ptxas -arch=sm_120a -O3 -c -o ${f%.ptx}.cubin $f; done   # (-c: externs stay open)
    sasstool lat *.cubin > add.c        # (and the cubins the driver made of them: the shim's SASS_DUMP=DIR, DIR/*.in.o -
                                        #  a file with an extern, ultra's elem.cu, gives no cubin to read with -c)
    python3 sass/gen/tabmerge.py sass/schedtab.c add.c new.c && cp new.c sass/schedtab.c
"""
import re, sys


def load(f):
    s = open(f).read()
    keys = re.findall(r'\{"([^"]*)", (\d+), (\d+), (\d+), (\d+)\},', s)
    ps = s[s.index('_tab_pairs[] = {'):]
    pairs = [tuple(map(int, m)) for m in re.findall(r'\{(\d+),(\d+),(\d+),(\d+)\}', ps)]
    anti = re.search(r'(ss\w*)_tab_anti = (\d+)', s)
    return s, keys, pairs, (anti.group(1), anti.group(2))


def main():
    so, ko, po, (pre, anti) = load(sys.argv[1])
    sa, ka, pa, _ = load(sys.argv[2])
    keys = list(ko)
    ix = {k[0]: i for i, k in enumerate(keys)}
    nk = nnew = nless = 0
    for k in ka:
        if k[0] not in ix:
            ix[k[0]] = len(keys)
            keys.append(k)
            nk += 1
    d = {(p, c, t): g for p, c, t, g in po}
    for p, c, t, g in pa:
        k = (ix[ka[p][0]], ix[ka[c][0]], t)
        if k not in d:
            d[k] = g
            nnew += 1
        elif g < d[k]:
            d[k] = g
            nless += 1
    head = so[:so.index('const struct ss_tkey')]
    what = re.search(r'from (\d+ cubins[^;]*)', sa).group(1)
    head = head.replace('#include "sched.h"', ' * tabmerge.py: with the pairs of %s (%d keys and %d pairs more, %d gaps smaller). */\n#include "sched.h"' % (what, nk, nnew, nless), 1)
    head = head.replace('; see sched.h. */\n * tabmerge', '; see sched.h.\n * tabmerge', 1).replace('). */\n * tabmerge', ').\n * tabmerge', 1)
    o = [head, 'const struct ss_tkey %s_tab_keys[] = {\n' % pre]
    for k in keys:
        o.append('    {"%s", %s, %s, %s, %s},\n' % k)
    o.append('};\nconst int %s_tab_nkeys = %d;\nconst struct ss_pair %s_tab_pairs[] = {\n' % (pre, len(keys), pre))
    n = 0
    for (p, c, t), g in sorted(d.items()):
        n += 1
        o.append('{%d,%d,%d,%d},%s' % (p, c, t, g, '' if n % 8 else '\n'))
    o.append('\n};\nconst long %s_tab_npairs = %d;\nconst int %s_tab_anti = %s;\n' % (pre, len(d), pre, anti))
    open(sys.argv[3], 'w').write(''.join(o))
    print('keys +%d = %d, pairs +%d = %d, smaller %d' % (nk, len(keys), nnew, len(d), nless))


main()
