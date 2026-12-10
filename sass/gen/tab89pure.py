#!/usr/bin/env python3
"""tab89pure.py SCHEDTAB89 SCHEDTAB120: counts the fixed-latency arithmetic of sm_80 / sm_86 / sm_89 that the merged
table left uncounted.

`sasstool lat` counts a key (pure) only where its full latency, the largest of its smallest gaps to readers seen often,
is 15 or less; tabmax.py then keeps the largest full latency of the three machines and counts a key only where each
machine counted it. ptxas spreads independent work between a producer and its readers on these machines far more than
on sm_120, so for FFMA R, R, R, R, IMAD R, R, R, R, ISETP and the like the smallest gap seen was 18 to 250 cycles: not
counted, they drained - a stall of 15 behind every one (own SASS's code on the RTX 4070 Ti and A4000: S15 after
nearly every IMAD) and, for a reader the scheduler does not order by registers alone, too little (an IMAD's result
read by a RED.E.MAX.64 one cycle later). The hardware is sm_120's here: the same 4-cycle ALU pipes (Turing on).

A key of the sm_8x table that is not counted, has no barrier marks (bar & 1, 2, 8, 32 clear: ptxas never gives it a
barrier) and whose text sm_120's table counts, is counted with sm_120's full latency and smallest stall. The rest is
unchanged. Run after tabmax.py:

    python3 sass/gen/tab89pure.py sass/schedtab89.c sass/schedtab.c
"""
import re, sys

R = re.compile(r'(\{")((?:[^"\\]|\\.)*)(", )(\d+), (\d+), (\d+), (\d+)(\},)')


def text(name):
    return name.split(' ', 1)[1] if ' ' in name else name


def main():
    f89, f120 = sys.argv[1], sys.argv[2]
    t120 = {}
    for m in R.finditer(open(f120).read()):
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

    i = s.index('_tab_keys[] = {')
    j = s.index('};', i)
    s = s[:i] + R.sub(fix, s[i:j]) + s[j:]
    if '(tab89pure.py' not in s:
        s = s.replace(' */\n', ' */\n/* (tab89pure.py: %d keys counted with sm_120\'s latency) */\n' % n, 1)
    open(f89, 'w').write(s)
    print('tab89pure: %d keys counted' % n)


main()
