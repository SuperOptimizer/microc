#!/usr/bin/env python3
"""tab89pure.py SCHEDTAB [SCHEDTAB120]: counts the fixed-latency arithmetic of sm_80 / sm_86 / sm_89 that the merged
table left uncounted.

`sasstool lat` counts a key (pure) only where its full latency, the largest of its smallest gaps to readers seen often,
is 15 or less; tabmax.py then keeps the largest full latency of the three machines and counts a key only where each
machine counted it. ptxas spreads independent work between a producer and its readers on these machines far more than
on sm_120, so for FFMA R, R, R, R, IMAD R, R, R, R, ISETP and the like the smallest gap seen was 18 to 250 cycles: not
counted, they drained - a stall of 15 behind every one (own SASS's code on the RTX 4070 Ti and A4000: S15 after
nearly every IMAD) and, for a reader the scheduler does not order by registers alone, too little (an IMAD's result
read by a RED.E.MAX.64 one cycle later). The hardware is sm_120's here: the same 4-cycle ALU pipes (Turing on).

A key of the sm_8x table that is not counted, has no barrier marks (bar & 1, 2, 8, 32 clear: ptxas never gives it a
barrier) and whose text sm_120's table counts, is counted with sm_120's full latency and smallest stall. 
Also drops the pairs that are no reading at all (a register the reader does not read, which roles.c takes as part of a
wider operand, so ptxas's "gap" to it is anything, as small as 1): IMAD.WIDE R, R, R, c[#][#]'s register at bit 64 is
its 32-bit b, not a 64-bit addend (k 1 is not read); HMMA's b is two registers, not four (k 2, 3). The scheduler's
fallback takes the smallest gap over a producer's readers of a class or mnemonic, so these 1s and 2s stood for every
IMAD.WIDE: MOV R29, UR19 one cycle before IMAD.WIDE R30, R33, 0x2, R28 read the old R29, and nwc's act_quant
(and 14 other tests) faulted on the A4000 and 4070 Ti. The rest is unchanged. Run after tabmax.py:

    python3 sass/gen/tab89pure.py sass/schedtab89.c sass/schedtab.c
    python3 sass/gen/tab89pure.py sass/schedtab.c      (sm_120's: only the pairs that read nothing dropped)
"""
import re, sys

R = re.compile(r'(\{")((?:[^"\\]|\\.)*)(", )(\d+), (\d+), (\d+), (\d+)(\},)')


def text(name):
    return name.split(' ', 1)[1] if ' ' in name else name


def main():
    f89, f120 = sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else None
    t120 = {}
    for m in R.finditer(open(f120).read() if f120 else ''):
        if int(m.group(4)):
            t120[text(m.group(2))] = (int(m.group(5)), int(m.group(7)))
    s = open(f89).read()
    n = 0

    def fix(m):
        nonlocal n
        name, pure, full, bar, smin = m.group(2), int(m.group(4)), int(m.group(5)), int(m.group(6)), int(m.group(7))
        t = text(name)
        if pure or bar & (1 | 2 | 8 | 32) or t not in t120 or 'MMA' in t:
            return m.group(0)
        n += 1
        f, sm = t120[t]
        return '%s%s%s1, %d, %d, %d%s' % (m.group(1), name, m.group(3), f, bar, min(smin, sm) if smin else sm, m.group(8))

    names = [m.group(2) for m in R.finditer(s[s.index('_tab_keys[] = {'):s.index('_tab_pairs[] = {')])]
    pi = s.index('_tab_pairs[] = {')
    pj = s.index('};', pi)
    P = re.compile(r'\{(\d+),(\d+),(\d+),(\d+)\},?')
    kept, dropped = [], 0
    for m in P.finditer(s[pi:pj]):
        a, b, t, g = map(int, m.groups())
        rt, pos, k = text(names[b]), t >> 6, t >> 2 & 3
        if (t & 3) == 0 and ((rt.startswith('IMAD.WIDE') and rt.endswith('R, R, R, c[#][#]') and pos == 64 and k >= 1) or
                             (rt.startswith('HMMA') and pos == 32 and k >= 2)):
            dropped += 1
            continue
        kept.append(m.group(0).rstrip(','))
    if dropped:
        body = s[pi:pj]
        head = body[:body.index('= {') + 3] + '\n'
        s = s[:pi] + head + ''.join(','.join(kept[q:q + 8]) + ',\n' for q in range(0, len(kept), 8)) + s[pj:]
        s = re.sub(r'(_tab_npairs = )\d+;', lambda m: '%s%d;' % (m.group(1), len(kept)), s)
    print('tab89pure: %d pairs that read nothing dropped' % dropped)
    i = s.index('_tab_keys[] = {')
    j = s.index('};', i)
    s = s[:i] + R.sub(fix, s[i:j]) + s[j:]
    if f120 and '(tab89pure.py' not in s:
        s = s.replace(' */\n', ' */\n/* (tab89pure.py: %d keys counted with sm_120\'s latency) */\n' % n, 1)
    open(f89, 'w').write(s)
    print('tab89pure: %d keys counted' % n)


main()
