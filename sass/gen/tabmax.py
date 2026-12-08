#!/usr/bin/env python3
"""tabmax.py OUT.c A.c B.c ...: one scheduler table (sched.h) for machines that are to share it.

`sasstool lat` gives per pair of instruction keys the smallest gap ptxas left between them on one machine: a gap
that suffices there. For one table on sm_80, sm_86 and sm_89 (schedtab89.c) the tables of the three are put
together keeping what suffices on each: per pair the largest of the machines' gaps (a pair one machine has not
seen: the others'), per key the largest full latency and smallest stall count, a key pure only where it is pure
on each machine that saw it, the barrier marks of all. The arrays keep the first table's names.

    for a in 80 86 89; do SASS_SM=$a sasstool lat o$a/*.cubin > st$a.c; done
    python3 sass/gen/tabmax.py sass/schedtab89.c st80.c st86.c st89.c
"""
import re, sys


def load(f):
    s = open(f).read()
    keys = [(n, int(a), int(b), int(c), int(d)) for n, a, b, c, d in re.findall(r'\{"((?:[^"\\]|\\.)*)", (\d+), (\d+), (\d+), (\d+)\},', s)]
    ps = s[s.index('_tab_pairs[] = {'):]
    pairs = [tuple(map(int, m)) for m in re.findall(r'\{(\d+),(\d+),(\d+),(\d+)\}', ps)]
    pre = re.search(r'(ss\w*)_tab_anti = (\d+)', s)
    return s, keys, pairs, pre.group(1), int(pre.group(2))


def main():
    out, ins = sys.argv[1], sys.argv[2:]
    tabs = [load(f) for f in ins]
    head = tabs[0][0][:tabs[0][0].index('const struct ss_tkey')]
    pre = tabs[0][3]
    order, km = [], {}
    pm = {}
    anti = 0
    for s, keys, pairs, _, a in tabs:
        anti = max(anti, a)
        for n, pure, full, bar, smin in keys:
            if n not in km:
                order.append(n)
                km[n] = [pure, full, bar, smin]
            else:
                k = km[n]
                k[0] &= pure
                k[1] = max(k[1], full)
                k[2] |= bar
                k[3] = min(k[3], smin)
        for p, c, t, g in pairs:
            kk = (keys[p][0], keys[c][0], t)
            pm[kk] = max(pm.get(kk, 0), g)
    # The conversion unit (opcodes 0x300..0x31f: FLO BREV F2F F2I I2F FRND MUFU POPC and their 64-bit
    # kinds) is not counted on sm_8x: its result comes behind a write barrier. ptxas's code is short of
    # shapes that show it (F2F.F16.F32 was seen with a barrier less than once in 50 - its readers came
    # late), and counted with a stall it gave h16rt's results of the instruction before (sm_86).
    for n in order:
        m = re.match(r'[A-Z0-9]+_(3[01][0-9a-f])', n)
        if m:
            km[n][0] = 0
            km[n][2] |= 1 | 4 | 32
    idx = {n: i for i, n in enumerate(order)}
    pl = sorted((idx[p], idx[c], t, g) for (p, c, t), g in pm.items())
    o = [head.rstrip('\n') + '\n/* (tabmax.py: %s) */\n\n' % ' '.join(f.split('/')[-1] for f in ins)]
    o.append('const struct ss_tkey %s_tab_keys[] = {\n' % pre)
    o += ['    {"%s", %d, %d, %d, %d},\n' % ((n,) + tuple(km[n])) for n in order]
    o.append('};\nconst int %s_tab_nkeys = %d;\nconst struct ss_pair %s_tab_pairs[] = {\n' % (pre, len(order), pre))
    for i in range(0, len(pl), 8):
        o.append(''.join('{%d,%d,%d,%d},' % x for x in pl[i:i + 8]) + '\n')
    o.append('};\nconst long %s_tab_npairs = %d;\nconst int %s_tab_anti = %d;\n' % (pre, len(pl), pre, anti))
    open(out, 'w').write(''.join(o))


if __name__ == '__main__':
    main()
