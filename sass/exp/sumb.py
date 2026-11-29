import sys, collections
d = collections.OrderedDict()
for l in open(sys.argv[1]):
    if l.startswith('reference'): continue
    a, txt, st, name, res = l[:4], l[5:39].strip(), int(l[41:43]), l[44:60].strip(), l[61:].strip()
    d.setdefault((a, txt, st), []).append((name, res))
def short(r): return 'ok' if r == 'same' else r.split()[0] if not r.startswith('ERR') else 'FAULT'
for (a, txt, st), ms in d.items():
    stalls = sorted((int(n[6:]), r) for n, r in ms if n.startswith('stall=') and ',' not in n)
    okmin = st
    for s, r in sorted(stalls, reverse=True):
        if s < st:
            if r == 'same': okmin = s
            else: break
    oks = [s for s, r in stalls if r == 'same' and s < okmin]
    rest = ' '.join('%s:%s' % (n, short(r)) for n, r in ms if not n.startswith('stall=') or n == 'stall=15' and r != 'same')
    print('%s %-34s S%02d min-ok %2d%s  %s' % (a, txt, st, okmin, ('(+%s)' % oks if oks else ''), rest))
