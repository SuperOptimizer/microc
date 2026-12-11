#!/usr/bin/env python3
"""tab89cap.py SCHEDTAB SCHEDTAB120: sm_8x's fixed-latency arithmetic no slower than sm_120's.

tabmax.py merged the tables of sm_80, sm_86 and sm_89 by the largest: a full latency (the largest of a key's smallest
gaps to its readers) is then the largest of three distances ptxas happened to leave, not what the pipe needs. 49 of the
232 keys counted on both machines came out above sm_120's (LEA R, R, R, # 12 against 5, FSEL 13 against 6, IMAD.HI 14
against 5, LOP3.LUT and SHF 10 against 5), the same 4-cycle ALU and FMA pipes (Turing on). Each such key gets sm_120's
full latency, and its read pairs no more than that; and the read pairs sm_120's table has between two keys both count
and this one lacks are added with sm_120's gap. Everything else is unchanged. Run after tab89pure.py:
    python3 sass/gen/tab89cap.py sass/schedtab89.c sass/schedtab.c
"""
import re, sys

R = re.compile(r'(\{")((?:[^"\\]|\\.)*)(", )(\d+), (\d+), (\d+), (\d+)(\},)')


def text(name):
    return name.split(' ', 1)[1] if ' ' in name else name


def main():
    f89, f120 = sys.argv[1], sys.argv[2]
    s120 = open(f120).read()
    t120 = {}
    for m in R.finditer(s120[s120.index('_tab_keys[] = {'):s120.index('_tab_pairs[] = {')]):
        if int(m.group(4)):
            t120[text(m.group(2))] = int(m.group(5))
    s = open(f89).read()
    i, j = s.index('_tab_keys[] = {'), s.index('_tab_pairs[] = {')
    keys = list(R.finditer(s[i:j]))
    cap = {}
    for n, m in enumerate(keys):
        t = text(m.group(2))
        if int(m.group(4)) and t in t120 and int(m.group(5)) > t120[t] and 'MMA' not in t:
            cap[n] = t120[t]

    def fix(m):
        t = text(m.group(2))
        if not int(m.group(4)) or t not in t120 or int(m.group(5)) <= t120[t] or 'MMA' in t:
            return m.group(0)
        return '%s%s%s%s, %d, %s, %s%s' % (m.group(1), m.group(2), m.group(3), m.group(4), t120[t], m.group(6), m.group(7), m.group(8))

    s = s[:i] + R.sub(fix, s[i:j]) + s[j:]
    pi = s.index('_tab_pairs[] = {')
    pj = s.index('};', pi)
    np = 0

    def pfix(m):
        nonlocal np
        a, b, t, g = map(int, m.groups())
        if (t & 3) == 0 and a in cap and g > cap[a]:
            np += 1
            return '{%d,%d,%d,%d}' % (a, b, t, cap[a])
        return m.group(0)

    body = re.sub(r'\{(\d+),(\d+),(\d+),(\d+)\}', pfix, s[pi:pj])
    # read pairs sm_120's table has and this one lacks, of two keys both tables count: the same pipes, and a pair
    # never seen here otherwise falls back to the producer's full latency or 15 (ISETP.EQ.AND to FSEL's predicate 15)
    n120 = [text(m.group(2)) for m in R.finditer(s120[s120.index('_tab_keys[] = {'):s120.index('_tab_pairs[] = {')])]
    p120 = s120[s120.index('_tab_pairs[] = {'):]
    p120 = p120[:p120.index('};')]
    idx = {text(m.group(2)): n for n, m in enumerate(keys) if int(m.group(4))}
    have = set()
    pairs = []
    for m in re.finditer(r'\{(\d+),(\d+),(\d+),(\d+)\}', body):
        q = tuple(map(int, m.groups()))
        pairs.append(q)
        have.add(q[:3])
    na = 0
    for m in re.finditer(r'\{(\d+),(\d+),(\d+),(\d+)\}', p120):
        a, b, t, g = map(int, m.groups())
        if (t & 3) or n120[a] not in idx or n120[b] not in idx or n120[a] not in t120 or n120[b] not in t120:
            continue
        q = (idx[n120[a]], idx[n120[b]], t)
        if q in have:
            continue
        have.add(q)
        pairs.append(q + (min(g, 15),))
        na += 1
    pairs.sort()
    tx = [('{%d,%d,%d,%d}' % q) for q in pairs]
    head = body[:body.index('= {') + 3] + '\n'
    s = s[:pi] + head + ''.join(','.join(tx[q:q + 8]) + ',\n' for q in range(0, len(tx), 8)) + s[pj:]
    s = re.sub(r'(_tab_npairs = )\d+;', lambda m: '%s%d;' % (m.group(1), len(pairs)), s)
    if '(tab89cap.py' not in s:
        s = s.replace(' */\n', ' */\n/* (tab89cap.py: %d keys and %d read pairs at sm_120\'s latency, %d read pairs of sm_120\'s added) */\n' % (len(cap), np, na), 1)
    open(f89, 'w').write(s)
    print('tab89cap: %d keys, %d read pairs capped, %d read pairs of sm_120 added' % (len(cap), np, na))


main()
