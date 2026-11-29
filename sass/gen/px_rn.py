#!/usr/bin/env python3
"""px_rn.py Q8.dis Q9.dis > px_rn.h: the sequences ptxas -O3 writes for the correctly rounded division, square
root and reciprocal (div.rn, sqrt.rn, rcp.rn of f32 and f64), from sasstool's listing of two probes
(exp/px/rn8.ptx, rn9.ptx assembled by ptxas), as scripts for px_isel.c's script(): the instructions with the
machine's register names, the branches to labels, the subroutine put in line. In the 64-bit ones a register
written with ^ begins a pair by its upper half and one with ~ keeps the other half."""
import re, sys

def load(path):
    fns, cur = {}, None
    for l in open(path):
        m = re.match(r'\.text\.(\w+):', l)
        if m:
            cur = fns.setdefault(m.group(1), {}); continue
        m = re.match(r'\s*/\*([0-9a-f]+)\*/ \[[^]]*\] (.*?)\s*/\*', l)
        if m and cur is not None and not m.group(2).startswith(('NOP', '.word')):
            cur[int(m.group(1), 16)] = m.group(2).replace('.reuse', '').replace('-QNAN', '0xffc00000')  # (the bits of the one there is)
    return fns

def script(fn, parts, lab, ann):
    tg = set()
    for p in parts:
        if isinstance(p, tuple):
            for a, t in fn.items():
                if p[0] <= a < p[1] and 'BRA' in t:
                    tg.add(int(t.rsplit('0x', 1)[1], 16))
    out = []
    for p in parts:
        if not isinstance(p, tuple):
            out.append(p); continue
        for a in sorted(fn):
            if not (p[0] <= a < p[1]): continue
            t = fn[a]
            if a in tg and a not in lab: out.append('L%x:' % a)
            if 'BRA' in t:
                x = int(t.rsplit('0x', 1)[1], 16)
                t = t.rsplit('0x', 1)[0] + lab.get(x, 'L%x' % x)
            if a in ann:
                assert ann[a][0] in t, (hex(a), t)
                t = t.replace(ann[a][0], ann[a][1], 1)
            m = re.match(r'MUFU\.RSQ (R\d+), (0x[0-9a-f]+)$', t)  # (px_asm has no constant there)
            if m: out.append('MOV %s, %s' % (m.group(1), m.group(2))); t = 'MUFU.RSQ %s, %s' % (m.group(1), m.group(1))
            out.append(t)
    return out

q8, q9 = load(sys.argv[1]), load(sys.argv[2])
S = [
 ('div32', script(q8['s2'], [(0x50, 0xc0), '@!P0 BRA Ldone', (0x120, 0x740), 'Ldone:'], {0x740: 'Ldone'}, {})),
 ('sqrt32', script(q8['s1'], [(0x40, 0x70), '@P0 BRA Lslow', (0xb0, 0xf0), 'BRA Ldone', 'Lslow:', (0x120, 0x270), 'Ldone:'], {}, {})),
 ('rcp32', script(q9['r32'], [(0x40, 0x70), '@!P0 BRA Lslow', (0xb0, 0xf0), 'BRA Ldone', 'Lslow:', (0x120, 0x440), 'Ldone:'], {}, {})),
 ('div64', script(q9['d64'], [(0x50, 0x2e0), '@P0 BRA P1, Ldone', (0x360, 0xac0), 'Lres:', 'MOV.64 R2, R12', 'Ldone:'], {0xac0: 'Lres'},
                  {0x930: ('IADD R2', 'IADD ~R2'), 0x950: ('FSEL R12', 'FSEL ~R12')})),
 ('sqrt64', script(q9['s64'], [(0x40, 0x2e0), '@!P0 BRA Ldone', (0x340, 0x7d0), 'Lres:', 'MOV.64 R12, R4', 'Ldone:'], {0x7d0: 'Lres'},
                   {0x50: ('RSQ64H R5', 'RSQ64H ^R5'), 0x60: ('IADD R4', 'IADD ~R4'), 0x1d0: ('IADD R15', 'IADD ^R15'), 0x430: ('FSEL R4', 'FSEL ~R4')})),
 ('rcp64', script(q9['r64'], [(0x40, 0x1c0), '@P0 BRA Ldone', (0x1d0, 0x1f0), (0x240, 0x7f0), 'Lres:', 'MOV.64 R6, R4', 'Ldone:'], {0x7f0: 'Lres'},
                  {0x40: ('RCP64H R5', 'RCP64H ^R5'), 0x50: ('IADD R4', 'IADD ~R4'), 0x1e0: ('IADD R6', 'IADD ~R6')})),
]
print('/* px_rn.h - made by gen/px_rn.py: what ptxas -O3 writes for div.rn, sqrt.rn and rcp.rn, for px_isel.c */')
for n, ls in S:
    print('static const char *const px_rn_%s[] = {' % n)
    for l in ls: print('    "%s",' % l)
    print('    0};')
