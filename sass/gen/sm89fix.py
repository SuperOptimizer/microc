#!/usr/bin/env python3
"""sm89fix.py DEF: the memory instructions of sm89.def made one class each, with their descriptor register.

On sm_80 .. sm_89 the global and generic memory instructions (LD, LDG, ST, STG, ATOM, ATOMG, RED, LDGSTS) name a
uniform register that holds the memory descriptor (ptxas loads it with ULDC.64 URn, c[0x0][0x118]): six bits at
32 (LD, LDG) or 64 (the others). nvdisasm -b SM86 / SM89 does not print it in the plain form, so draft.py cannot
see it as a field: it splits the opcode on those bits, one class per value the corpus has, the register written
into the text as a constant where a mode prints it. Here the classes of such an opcode become one: the bits are
a uniform-register field, the text always names it as sm_120 does (desc[URn][...]: our spelling, nvdisasm writes
it only under the mode bit), and the mode bit, if set, prints "desc" once more in front. Run after draft.py:

    python3 gen/draft.py RAWDB sm89.hints sm89.def && python3 gen/sm89fix.py sm89.def
"""
import re, sys


def blocks(lines):
    head, out, cur = [], [], None
    for l in lines:
        if l.startswith('C '):
            cur = [l]
            out.append(cur)
        elif cur is None:
            head.append(l)
        else:
            cur.append(l)
    return head, out


def main():
    path = sys.argv[1]
    head, cls = blocks(open(path).read().splitlines(True))
    byop = {}
    for b in cls:
        byop.setdefault(b[0].split()[2], []).append(b)
    keep, done = [], set()
    for b in cls:
        op = b[0].split()[2]
        t = next((l for l in b if l.startswith('T ')), '')
        m = re.search(r'\{(f\d+)\?desc\[UR(\d+)\]\}', t)
        if not m:
            keep.append(b)
            continue
        if op in done:
            continue
        done.add(op)
        grp = [g for g in byop[op] if re.search(r'\?desc\[UR\d+\]\}', next(l for l in g if l.startswith('T ')))]
        # the register's bits: where the group's pins differ
        pins = [dict(x.split('=') for x in g[0].split()[3:] if '=' in x) for g in grp]
        var = sorted({int(k) for p in pins for k in p if len({q.get(k) for q in pins}) > 1})
        lo = 32 if var and var[0] < 64 else 64
        if any(v < lo or v >= lo + 6 for v in var):
            sys.exit('%s: the classes differ outside bits %d..%d: %s' % (op, lo, lo + 5, var))
        rep = next((g for g in grp if re.search(r'\?desc\[UR4\]\}', next(l for l in g if l.startswith('T ')))), grp[0])
        c = rep[0].split()
        c[1] = re.sub(r'_[01]+$', '', c[1]) + '_D'
        c = c[:3] + [x for x in c[3:] if '=' not in x or not lo <= int(x.split('=')[0]) < lo + 6]
        nb = [' '.join(c) + '\n', '# sm89fix.py: %d classes of draft.py, split on the descriptor register (bits %d..%d)\n' % (len(grp), lo, lo + 5)]
        for l in rep[1:]:
            if l.startswith('T '):
                nb.append('F fd U %d+6\n' % lo)
                l = re.sub(r'\{(f\d+)\?desc\[UR\d+\]\}', r'{\1?desc}desc[{fd}]', l)
                l = re.sub(r'\+UR\d+\}', '+{fd}}', l)
            nb.append(l)
        keep.append(nb)
        print('%s: %d classes into %s, bits %d..%d' % (op, len(grp), c[1], lo, lo + 5))
    open(path, 'w').write(''.join(head) + ''.join(''.join(b) for b in keep))


if __name__ == '__main__':
    main()
