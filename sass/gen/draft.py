#!/usr/bin/env python3
"""draft.py - derive instruction classes for sm120.def by probing nvdisasm.

For every opcode found in a corpus of ptxas output (a pickle {word: [text,
pc, count]} of nvdisasm raw-mode text, see corpus.py) this takes a base word,
flips each of its bits, asks `nvdisasm -b SM120a` what the result means, and
from the differences in the printed text works out which bits form which
operand or modifier and how each is written.  Nothing here reads any
description of the instruction set; the only oracle is nvdisasm's behaviour.

    draft.py RAWDB HINTS OUT.def

HINTS lines (all optional):
    split OPCODE BIT[,BIT...]   make one class per value of these bits
    base  OPCODE[/k=v,...] WORD use this word (hex, 32 digits) as the base
    skip  OPCODE                leave the opcode out (hand-written elsewhere)
    nosplit OPCODE              never split this opcode on its own
    sub   CLASS /old/new/       textual replacement in the class's T line; CLASS
                                may end in * (prefix match); @N in old or new
                                stands for the field whose lowest bit is N, and
                                the hint is skipped where such a field is missing
"""
import sys, os, re, pickle, struct, collections, itertools

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nvdoracle as nvd

OPBITS = list(range(0, 12)) + [91]
GUARD = [12, 13, 14, 15]
SCHED = list(range(105, 125))
PM = [102, 103]
SWEEP = [b for b in range(16, 105) if b != 91 and b not in PM]
NOYIELD_STALL1 = (1 << 109) | (1 << 105)  # usched = 17: stall 1, no yield

REGTYPES = [('U', r'UR(\d+)|URZ', 63, 'UR'), ('R', r'R(\d+)|RZ', 255, 'R'),
            ('UP', r'UP(\d)|UPT', 7, 'UP'), ('P', r'P(\d)|PT', 7, 'P'), ('B', r'B(\d+)', None, 'B')]
ATOM = re.compile(
    r'(?:UR\d+|URZ|R\d+|RZ|UP\d|UPT|P\d|PT|B\d+)(?![A-Za-z0-9_])'
    r'|\+-0x[0-9a-f]+|[-+]?0x[0-9a-f]+'
    r'|[-+](?:INF|QNAN|SNAN) ?|-0\.0(?![0-9e]) ?'
    r'|[-+]?\d+\.?\d*(?:e[-+]?\d+)?(?![A-Za-z0-9_.])'
    r'|\.[A-Za-z0-9_]+'
    r'|[A-Za-z_$][A-Za-z0-9_$]*'
    r'|.', re.S)


def op13(w):
    return (w & 0xfff) | (((w >> 91) & 1) << 12)


def split_guard(t):
    m = re.match(r'@(!?)(U?)P([0-7T]) ', t)
    if m:
        return m.group(0), t[m.end():]
    return '', t


def atoms(t):
    """text (without guard) -> list of atoms"""
    mn, sp, rest = t.partition(' ')
    out = re.findall(r'\.?[^.]+', mn)
    if sp:
        out.append(' ')
        out += ATOM.findall(rest)
    return out


def atype(a):
    """-> (type, value) for numeric atoms, else None"""
    for ty, rx, zero, _ in REGTYPES:
        m = re.fullmatch(rx, a)
        if m:
            return (ty, int(m.group(1)) if m.group(1) is not None else 'Z')
    m = re.fullmatch(r'\+-0x([0-9a-f]+)', a)
    if m:
        return ('X+', -int(m.group(1), 16))
    m = re.fullmatch(r'([-+]?)0x([0-9a-f]+)', a)
    if m:
        v = int(m.group(2), 16)
        return ('X' + m.group(1), -v if m.group(1) == '-' else v)
    if re.fullmatch(r'[-+]?\d+\.?\d*(?:e[-+]?\d+)? ?', a) or re.fullmatch(r'[-+](?:INF|QNAN|SNAN) ?', a):
        return ('F', a)
    return None


def base_name(t):
    return split_guard(t)[1].split(' ')[0].split('.')[0]


class Probe:
    """oracle wrapper; at0=True puts every word at address 0 (pc-relative classes)"""

    def __init__(self, at0=False):
        self.at0 = at0

    def many(self, words):
        if self.at0:
            return nvd.dis(words, batch=1, arch='SM120a', key='@0')
        return nvd.dis(words)


def diff_region(A, V):
    """single replace region: (i1, i2, j1, j2) with A[i1:i2] -> V[j1:j2]"""
    p = 0
    while p < len(A) and p < len(V) and A[p] == V[p]:
        p += 1
    s = 0
    while s < len(A) - p and s < len(V) - p and A[len(A) - 1 - s] == V[len(V) - 1 - s]:
        s += 1
    return p, len(A) - s, p, len(V) - s


def find_sub(big, small):
    if not small:
        return -1
    for i in range(len(big) - len(small) + 1):
        if big[i:i + len(small)] == small:
            return i
    return -1


class Draft:
    def __init__(self, name, opcode, pins, words, base, log):
        self.name = name
        self.opcode = opcode
        self.pins = dict(pins)  # bit -> value (beyond the opcode)
        self.words = words      # corpus words of this class
        self.base = base
        self.log = log
        self.fields = []        # dicts: name kind arg bits(list of bit numbers, low first)
        self.pieces = []        # (i1, i2, order, text)   text replaces base atoms [i1,i2)
        self.zbits = []
        self.notes = []
        self.flags = ''
        self.want_split = None
        self.ok = False
        self.rz_offset = {}

    def note(self, s):
        self.notes.append(s)

    # ------------------------------------------------------------------
    def run(self):
        base = self.base
        pr = Probe(False)
        t0 = pr.many([base, base ^ (1 << 12)])
        if t0[0] is None:
            self.note('base word illegal')
            return False
        # pc-relative?  compare with the word placed at address 0
        t_at0 = Probe(True).many([base])[0]
        t_at16 = nvd.dis([0x000fc00000000000 << 64 | 0x7918, base], batch=2, key='@16')[1]
        if t_at0 != t_at16:
            pr = Probe(True)
            self.pcrel = True
        else:
            self.pcrel = False
        self.pr = pr
        T = pr.many([base])[0]
        g, body = split_guard(T)
        # guard kind
        tg = pr.many([(base & ~(0xf << 12)) | (0 << 12)])[0]
        gg = split_guard(tg)[0] if tg else ''
        if gg.startswith('@UP'):
            self.flags = 'UG'
        elif not gg:
            self.note('guard predicate not printed')
            self.flags = 'OG'
        # work on a base with PT guard so the guard prefix is absent
        base = (base | (7 << 12)) & ~(1 << 15)
        # scheduling: stall 1, no yield, no reuse flags (so .reuse is absent)
        base = (base & ~((0x1f << 105) | (7 << 122))) | NOYIELD_STALL1
        self.base = base
        T = pr.many([base])[0]
        if T is None:
            self.note('base with PT guard illegal')
            return False
        self.T = T
        A = atoms(split_guard(T)[1])
        self.A = A
        name0 = base_name(T)

        ones = collections.Counter()
        for w in self.words:
            for b in SWEEP:
                if (w >> b) & 1:
                    ones[b] += 1
        nw = len(self.words)

        res = pr.many([base ^ (1 << b) for b in SWEEP])
        numeric = collections.defaultdict(list)   # (atom index, type) -> [(bit, delta)]
        floats = collections.defaultdict(list)    # atom index -> [bit]
        enumbits = {}                             # bit -> region
        constbits = {}
        hidden = []
        illegal_var = []
        for b, t in zip(SWEEP, res):
            if b in self.pins:
                continue
            const = ones[b] in (0, nw)
            cval = 1 if ones[b] == nw and nw else 0
            if t is None or base_name(t) != name0:
                if const:
                    self.pins[b] = cval
                else:
                    self.note('bit %d: changes the instruction (%s) but varies in the corpus' % (
                        b, 'illegal' if t is None else t))
                    self.zbits.append(b)
                    illegal_var.append(b)
                    if self.want_split is None:
                        self.want_split = b
                continue
            V = atoms(split_guard(t)[1])
            if V == A:
                if ones[b] == 0:
                    continue  # unused: must be zero
                if ones[b] == nw:
                    self.pins[b] = 1
                    self.note('bit %d: always 1, no visible effect' % b)
                else:
                    self.zbits.append(b)
                    hidden.append(b)
                    self.note('bit %d: varies in the corpus, no visible effect on the base' % b)
                continue
            i1, i2, j1, j2 = diff_region(A, V)
            if i2 - i1 == 1 and j2 - j1 == 1:
                ta, tv = atype(A[i1]), atype(V[j1])
                if ta and tv and ta[0][0] == tv[0][0] == 'X':
                    numeric[(i1, 'X')].append((b, tv[1] - ta[1], A[i1], V[j1]))
                    continue
                if ta and tv and ta[0] == tv[0] and ta[0] != 'F':
                    numeric[(i1, ta[0])].append((b, (ta[1], tv[1]), A[i1], V[j1]))
                    continue
                if ta and tv and ta[0] == 'F' and tv[0] in ('F',):
                    floats[i1].append(b)
                    continue
            if i2 - i1 == 1 and j2 == j1:
                ta = atype(A[i1])
                if ta and ta[0] in ('X+', 'X-'):
                    numeric[(i1, 'X')].append((b, -ta[1], A[i1], '+'))
                    continue
            # a memory offset appearing where the base has none: "[R1]" -> "[R1+0x8]"
            if i2 == i1 and j2 - j1 == 1:
                tv = atype(V[j1])
                if tv and tv[0] in ('X+', 'X-'):
                    numeric[(('ins', i1), 'X')].append((b, tv[1], '', V[j1]))
                    continue
            enumbits[b] = (i1, i2, V[j1:j2])
            if const:
                constbits[b] = cval

        ok = True
        # ---- numeric fields
        for (idx, ty), lst in sorted(numeric.items(), key=lambda kv: str(kv[0])):
            if ty != 'X':
                # register-like: the "zero" register is the all-ones value of
                # the field, whose width is not known yet: try the usual ones
                best = None
                for z in ((7,) if ty in ('P', 'UP') else (255,) if ty == 'R' else (63, 255) if ty == 'U' else (0,)):
                    l2 = []
                    for (bb, (av, vv), sa, sv) in lst:
                        av2 = z if av == 'Z' else av
                        vv2 = z if vv == 'Z' else vv
                        l2.append((bb, vv2 - av2, sa, sv))
                    d2 = sorted(abs(x[1]) for x in l2)
                    if all(d and d & (d - 1) == 0 for d in d2) and len(set(d2)) == len(d2):
                        best = l2
                        break
                if best is None:
                    self.note('register field at atom %s: weights not powers of two (%s)' % (idx, [x[1] for x in lst][:8]))
                    ok = False
                    continue
                lst = best
            lst.sort(key=lambda x: abs(x[1]))
            bits = [x[0] for x in lst]
            deltas = [abs(x[1]) for x in lst]
            shift = 0
            if deltas[0] == 0 or any(d & (d - 1) for d in deltas):
                self.note('numeric field at atom %s: weights %s for bits %s' % (idx, deltas[:6], bits[:6]))
                ok = False
                continue
            lg = [d.bit_length() - 1 for d in deltas]
            if ty == 'X' and not isinstance(idx, tuple):
                # a bit whose flip changed more than the number (an alias
                # nvdisasm prints for some values): take it if it lies inside
                off0 = bits[0] - lg[0]
                if all(bb - l == off0 for bb, l in zip(bits, lg)):
                    below = []
                    bb = min(bits) - 1
                    while bb >= off0 and bb in enumbits and enumbits[bb][0] <= idx < max(enumbits[bb][1], enumbits[bb][0] + 1):
                        below.append(bb)
                        bb -= 1
                    for bb in below + list(range(min(bits), max(bits) + 1)):
                        if bb not in bits and (bb in enumbits or bb in self.zbits or bb in self.pins):
                            enumbits.pop(bb, None)
                            constbits.pop(bb, None)
                            self.pins.pop(bb, None)
                            if bb in self.zbits:
                                self.zbits.remove(bb)
                            if bb in hidden:
                                hidden.remove(bb)
                            if self.want_split == bb:
                                self.want_split = None
                            lst.append((bb, 1 << (bb - off0), '', ''))
                    lst.sort(key=lambda x: abs(x[1]))
                    bits = [x[0] for x in lst]
                    deltas = [abs(x[1]) for x in lst]
                    lg = [d.bit_length() - 1 for d in deltas]
            if ty != 'X':
                # absorb the bits of the field whose flip did something else
                # (made the operand disappear, or an illegal value)
                width = 3 if ty in ('P', 'UP') else 8 if ty == 'R' else None
                lo0 = bits[0] - lg[0]
                if all(bb - l == lo0 for bb, l in zip(bits, lg)):
                    if width is None:
                        width = max(lg) + 1
                        if width < 6:
                            width = 6
                        elif width == 7:
                            width = 8
                    full = list(range(lo0, lo0 + width))
                    for bb in full:
                        if bb not in bits:
                            if bb in enumbits or bb in self.zbits or bb in self.pins:
                                enumbits.pop(bb, None)
                                constbits.pop(bb, None)
                                self.pins.pop(bb, None)
                                if bb in self.zbits:
                                    self.zbits.remove(bb)
                                if bb in hidden:
                                    hidden.remove(bb)
                                if self.want_split == bb:
                                    self.want_split = None
                            elif ty == 'U' and bb >= lo0 + 6:
                                full = [x for x in full if x < lo0 + 6]
                                break
                    bits = full
                    lg = list(range(len(full)))
                    deltas = [1 << k for k in lg]
            while deltas[0] > (1 << shift):
                shift += 1
            good = all(d == (1 << (shift + k)) for k, d in enumerate(deltas))
            if not good:
                self.note('numeric field at atom %s: weights %s for bits %s' % (idx, deltas[:6], bits[:6]))
                ok = False
                continue
            strs = [x[3] for x in lst] + [x[2] for x in lst]
            if ty == 'X' and self.pcrel and not isinstance(idx, tuple) and len(bits) > 16:
                kind = 'REL:%d' % shift
            elif ty == 'X':
                signed = any(s.startswith('-') or s.startswith('+-') for s in strs)
                plus = any(s.startswith('+') for s in strs)
                if plus or (isinstance(idx, tuple)):
                    kind = ('MO:%d' % shift if shift else 'MO') if signed or not shift else 'UMO:%d' % shift
                    if not signed:
                        # can it go negative?  set the top bit
                        top = pr.many([self.base | (1 << bits[-1])])[0]
                        if top and re.search(r'-0x', top) and not re.search(r'-0x', T) and not shift:
                            kind = 'MO'
                        elif not shift:
                            kind = 'UMO:0'
                elif signed:
                    kind = 'S' if not shift else 'S:%d' % shift
                else:
                    top = pr.many([self.base | (1 << bits[-1])])[0]
                    kind = 'X' if not shift else 'SC:%d' % shift
                    if top and re.search(r'-0x', top) and not re.search(r'-0x', T):
                        kind = 'S' if not shift else 'S:%d' % shift
            else:
                kind = ty
                if shift:
                    self.note('scaled register field at atom %s' % (idx,))
                    ok = False
            fn = self.add_field(kind, bits)
            if isinstance(idx, tuple):
                self.pieces.append((idx[1], idx[1], 5, '{%s}' % fn))
            else:
                self.pieces.append((idx, idx + 1, 0, '{%s}' % fn))
        # ---- operands that are not printed when they hold the zero register
        forced = []
        for f in list(self.fields):
            if f['kind'] in ('P', 'UP'):
                # a predicate with its "!" flag in the next bit: one 4-bit
                # enumeration ("PT" may be left out only when not negated)
                nb = f['bits'][-1] + 1
                pidx = next((p for p in self.pieces if p[3] == '{%s}' % f['name']), None)
                if nb in enumbits and pidx and enumbits[nb][0] <= pidx[0] and (
                        enumbits[nb][2] == ['!'] or A[enumbits[nb][0]:enumbits[nb][1]] == ['!']):
                    grp = f['bits'] + [nb]
                    del enumbits[nb]
                    constbits.pop(nb, None)
                    for ob in sorted(enumbits):
                        r_ = enumbits[ob]
                        if (r_[0], r_[1]) == (pidx[0], pidx[1]) and len(r_[2]) == 1:
                            grp.append(ob)
                            del enumbits[ob]
                            constbits.pop(ob, None)
                    forced.append(sorted(grp))
                    self.pieces.remove(pidx)
                    self.fields.remove(f)
                    continue
            if f['kind'] not in ('R', 'U', 'P', 'UP', 'X'):
                continue
            w = self.base
            for bb in f['bits']:
                if f['kind'] == 'X':
                    w &= ~(1 << bb)
                else:
                    w |= 1 << bb
            if w == self.base:
                continue
            t = pr.many([w])[0]
            if t is None:
                continue
            V = atoms(split_guard(t)[1])
            i1, i2, j1, j2 = diff_region(A, V)
            zero = (1 << len(f['bits'])) - 1 if f['kind'] != 'X' else 0
            if i2 - i1 == 1 and j2 - j1 == 1:
                continue
            alt = V[j1:j2]
            if not alt:
                self.pieces.append((i1, i2, 'block', '{%s!=%d?' % (f['name'], zero), f['bits']))
                continue
            cur = A[i1:i2]
            if len(alt) == 1 and len(cur) == 2 and re.fullmatch(r'0x[0-9a-f]+', alt[0]) and cur[1] == '+' + alt[0]:
                # "c[0x0][R1+0x10]" / "c[0x0][0x10]": the offset loses its sign
                self.pieces.append((i1, i1 + 1, 'block', '{%s!=%d?' % (f['name'], zero), f['bits']))
                self.rz_offset[i1 + 1] = (f['name'], zero)
                offp = [p for p in self.pieces if p[0] == i1 + 1 and p[1] == i1 + 2 and p[2] == 0]
                if offp:
                    self.off_field = offp[0][3][1:-1]
                    self.pieces.remove(offp[0])
                    continue
            self.note('field %s at its zero value: %r becomes %r' % (f['name'], ''.join(cur), ''.join(alt)))
            ok = False
        # ---- floating immediates
        for idx, bits in sorted(floats.items()):
            bits.sort()
            # bits that did not change the text when flipped (tiny mantissa
            # changes) still belong: take the whole contiguous range
            lo, hi = bits[0], bits[-1]
            full = list(range(lo, hi + 1))
            a = A[idx]
            val = sum(((self.base >> b) & 1) << k for k, b in enumerate(full))
            kind = None
            cands = []
            if hi - lo < 16 and lo // 16 == hi // 16:
                cands.append((lo // 16 * 16, 16, 'F16', f16))
            if cands:
                cands.append((lo // 16 * 16, 16, 'BF16', lambda v: f32(v << 16)))
            cands += [(32, 32, 'F32', f32), (32, 32, 'F64', f64hi)]
            for cand_lo, cand_len, k2, fn_ in cands:
                if not (cand_lo <= lo and hi < cand_lo + cand_len):
                    continue
                tests = [self.base] + [self.base ^ (1 << bb) for bb in bits[-3:]]
                good = True
                for wv, tt in zip(tests, pr.many(tests)):
                    if tt is None:
                        continue
                    Vv = atoms(split_guard(tt)[1])
                    if len(Vv) != len(A) or atype(Vv[idx]) is None or atype(Vv[idx])[0] != 'F':
                        continue
                    v = (wv >> cand_lo) & ((1 << cand_len) - 1)
                    try:
                        if not fclose(fn_(v), Vv[idx]):
                            good = False
                    except Exception:
                        good = False
                if good:
                    kind = k2
                    full = list(range(cand_lo, cand_lo + cand_len))
                    break
            if not kind:
                self.note('float immediate at atom %d (%s) not understood, bits %d..%d' % (idx, a, lo, hi))
                ok = False
                kind = 'X'
            for b in full:
                if b in self.zbits:
                    self.zbits.remove(b)
                self.pins.pop(b, None)
                enumbits.pop(b, None)
            fn = self.add_field(kind, full)
            self.pieces.append((idx, idx + 1, 0, '{%s}' % fn))

        # ---- reuse flags: bits 122..124 with the scheduling field at "stall 1, no yield"
        rb = (self.base & ~(0xff << 105 | 7 << 122)) | NOYIELD_STALL1
        rt = pr.many([rb] + [rb | (1 << b) for b in (122, 123, 124)])
        if rt[0] is not None:
            RA = atoms(split_guard(rt[0])[1])
            for k, t in enumerate(rt[1:]):
                if t is None:
                    continue
                V = atoms(split_guard(t)[1])
                if V == RA:
                    continue
                i1, i2, j1, j2 = diff_region(RA, V)
                if i1 == i2 and V[j1:j2] == ['.reuse'] and RA == A:
                    self.pieces.append((i1, i1, 1, '{r%d?.reuse}' % k))
                else:
                    self.note('reuse bit %d: unexpected effect %s' % (k, t))
                    ok = False

        # ---- modifier / flag bits: group dependent ones into fields
        ebits = sorted(enumbits)
        if DEBUG:
            for b in ebits:
                r = enumbits[b]
                self.note('  bit %d: [%d,%d) %r -> %r' % (b, r[0], r[1], ''.join(A[r[0]:r[1]]), ''.join(r[2])))
        parent = {b: b for b in ebits}

        def find(x):
            while parent[x] != x:
                parent[x] = parent[parent[x]]
                x = parent[x]
            return x

        def overlap(r1, r2):
            a1, a2 = r1[0], r1[1]
            b1, b2 = r2[0], r2[1]
            if a1 == a2 and b1 == b2:
                return a1 == b1
            return a1 < b2 and b1 < a2 or (a1 == a2 and b1 <= a1 <= b2) or (b1 == b2 and a1 <= b1 <= a2)

        def strict(r1, r2):
            a1, a2 = r1[0], r1[1]
            b1, b2 = r2[0], r2[1]
            if a1 == a2 and b1 == b2:
                return False
            if a1 == a2:
                return b1 < a1 < b2
            if b1 == b2:
                return a1 < b1 < a2
            return a1 < b2 and b1 < a2

        def compose(edits):
            """apply edits (i1, i2, new atoms), given in left-to-right order, to A"""
            out, pos = [], 0
            for i1, i2, new in edits:
                if i1 < pos:
                    return None
                out += A[pos:i1] + new
                pos = i2
            return out + A[pos:]

        pairs = [(x, y) for x, y in itertools.combinations(ebits, 2)
                 if overlap(enumbits[x], enumbits[y])]
        pres = pr.many([self.base ^ (1 << x) ^ (1 << y) for x, y in pairs])
        order = {}
        for (x, y), t in zip(pairs, pres):
            rx, ry = enumbits[x], enumbits[y]
            indep = False
            if t is not None and base_name(t) == name0 and not strict(rx, ry):
                V = atoms(split_guard(t)[1])
                if V == compose([rx, ry]) and V != compose([ry, rx]):
                    indep = True
                    order[(x, y)] = -1
                elif V == compose([ry, rx]) and V != compose([rx, ry]):
                    indep = True
                    order[(x, y)] = 1
                elif V == compose([rx, ry]):
                    indep = True
            if not indep:
                parent[find(x)] = find(y)
        # a predicate hidden in the base (PT) and its "!" bit belong together
        for x in ebits:
            r = enumbits[x]
            if (r[2] and '!' in r[2] or '!' in A[r[0]:r[1]]) and all(y in parent for y in (x - 1, x - 2, x - 3)):
                txt = ''.join(enumbits[x - 1][2]) + ''.join(A[enumbits[x - 1][0]:enumbits[x - 1][1]])
                if re.search(r'P[0-6T]', txt):
                    for y in (x - 1, x - 2, x - 3):
                        parent[find(x)] = find(y)
        groups = collections.defaultdict(list)
        for b in ebits:
            groups[find(b)].append(b)
        glist = sorted(groups.values()) + forced
        ginfo = []
        for bits in glist:
            bits.sort()
            if len(bits) > 13 or len(ranges(bits).split(',')) > 8:
                # keep only the bits that vary in the corpus; the others are
                # pinned, which makes the class one variant of the instruction
                var = [b for b in bits if b not in constbits]
                if var and len(var) <= 13 and len(ranges(var).split(',')) <= 8:
                    for b in bits:
                        if b in constbits:
                            self.pins[b] = constbits[b]
                    self.note('bits %s pinned: part of a %d-bit modifier group, constant in the corpus' % (
                        [b for b in bits if b in constbits], len(bits)))
                    bits[:] = var
                elif not var:
                    for b in bits:
                        self.pins[b] = constbits[b]
                    self.note('bits %s pinned: a %d-bit modifier group, constant in the corpus' % (bits, len(bits)))
                    continue
            if len(bits) > 13 or len(ranges(bits).split(',')) > 8:
                self.note('modifier field of %d bits (%s): too wide' % (len(bits), bits))
                cand = [b for b in bits if b not in constbits]
                if cand and self.want_split is None:
                    self.want_split = max(cand, key=lambda b: (enumbits[b][1] - enumbits[b][0], len(enumbits[b][2])) if b in enumbits else (0, 0))
                ok = False
                continue
            basev = sum(((self.base >> b) & 1) << k for k, b in enumerate(bits))
            words = []
            for v in range(1 << len(bits)):
                w = self.base
                for k, b in enumerate(bits):
                    w = (w & ~(1 << b)) | (((v >> k) & 1) << b)
                words.append(w)
            ts = pr.many(words)
            vals = []
            for t in ts:
                if t is None or base_name(t) != name0 or 'INVALID' in t or '???' in t:
                    vals.append(None)
                else:
                    vals.append(atoms(split_guard(t)[1]))
            legal = [v for v in vals if v is not None]
            p = 0
            while p < len(A) and all(len(v) > p and v[p] == A[p] for v in legal):
                p += 1
            s = 0
            while s < len(A) - p and all(len(v) - p > s and v[len(v) - 1 - s] == A[len(A) - 1 - s] for v in legal):
                s += 1
            ginfo.append((bits, basev, vals, p, len(A) - s))
        # the pieces of each group
        owned = {}
        for pc_ in self.pieces:
            for i in range(pc_[0], pc_[1]):
                owned[i] = pc_[3]
        for gi, (bits, basev, vals, i1, i2) in enumerate(ginfo):
            strs = [None if v is None else ''.join(v[i1:len(v) - (len(A) - i2)]) for v in vals]
            inner = [i for i in range(i1, i2) if i in owned]
            # does another group's region fall inside?
            for gj, (bits2, _, _, k1, k2) in enumerate(ginfo):
                if gj != gi and ((i1 < k2 and k1 < i2 and (k1, k2) != (i1, i2)) or (k1 == k2 and i1 < k1 < i2)):
                    if (k2 - k1) < (i2 - i1) or (k1 == k2):
                        inner.append(('g', gj))
            if not inner:
                if len(bits) == 1:
                    fn = self.add_field('FLAG', bits)
                    txt = ''
                    if strs[1]:
                        txt += '{%s?%s}' % (fn, esc(strs[1]))
                    if strs[0]:
                        txt += '{%s=0?%s}' % (fn, esc(strs[0]))
                    if strs[0] is None or strs[1] is None:
                        self.pins[bits[0]] = basev
                        self.fields.pop()
                        continue
                    self.pieces.append((i1, i2, 2, txt, bits))
                else:
                    en = self.add_enum(strs)
                    fn = self.add_field('E:' + en, bits)
                    self.pieces.append((i1, i2, 2, '{%s}' % fn, bits))
                continue
            # the region holds other fields: a one-bit flag wrapping an operand
            # ("|R5|"), or a block of operands only present for one value
            if len(bits) == 1 and vals[0] is not None and vals[1] is not None:
                other = vals[1 - basev]
                alt = other[i1:len(other) - (len(A) - i2)]
                cur = A[i1:i2]
                k = find_sub(alt, cur)
                fn = self.add_field('FLAG', bits)
                cond = '{%s?' % fn if basev == 0 else '{%s=0?' % fn
                ncond = '{%s=0?' % fn if basev == 0 else '{%s?' % fn
                if k >= 0:
                    pre, post = ''.join(alt[:k]), ''.join(alt[k + len(cur):])
                    if pre:
                        self.pieces.append((i1, i1, -1, cond + esc(pre) + '}', bits))
                    if post:
                        self.pieces.append((i2, i2, -3, cond + esc(post) + '}', bits))
                    continue
                k = find_sub(cur, alt) if alt else 0
                if k >= 0:
                    # base has extra atoms before/after: conditional text, or
                    # conditional blocks when fields sit inside
                    for a1, a2 in ((i1, i1 + k), (i1 + k + len(alt), i2)):
                        if a1 >= a2:
                            continue
                        if any(i in owned for i in range(a1, a2)):
                            self.pieces.append((a1, a2, 'block', ncond, bits))
                        else:
                            self.pieces.append((a1, a2, 0, ncond + esc(''.join(A[a1:a2])) + '}', bits))
                    continue
                self.fields.pop()
            if all(b in constbits for b in bits):
                for b in bits:
                    self.pins[b] = constbits[b]
                self.note('bits %s pinned: constant in the corpus, flipping gives another operand form (%s)' % (
                    bits, ''.join(A[i1:i2])))
                continue
            self.note('modifier bits %s: region %d..%d (%s) overlaps other fields' % (
                bits, i1, i2, ''.join(A[i1:i2])))
            cand = [b for b in bits if b not in constbits]
            if cand and self.want_split is None:
                self.want_split = max(cand, key=lambda b: (enumbits[b][1] - enumbits[b][0], len(enumbits[b][2])) if b in enumbits else (0, 0))
            ok = False
        self.order = order
        if [b for b in illegal_var if b in self.zbits]:
            ok = False
        if hidden:
            ok = False
            if self.want_split is None:
                self.want_split = hidden[0]
        self.ok = ok
        return ok

    # ------------------------------------------------------------------
    def add_field(self, kind, bits):
        self.nfield = getattr(self, 'nfield', 0)
        n = 'f%d' % self.nfield
        self.nfield += 1
        self.fields.append({'name': n, 'kind': kind, 'bits': sorted(bits) if kind.startswith(('E', 'FLAG')) else list(bits)})
        return n

    def add_enum(self, strs):
        key = tuple(strs)
        if any(x and '|' in x for x in strs):
            self.note('enumeration text contains "|": %r' % (strs,))
            self.ok_enum = False
        if key not in ENUMS:
            first = next((s for s in strs if s), 'E')
            nm = re.sub(r'[^A-Za-z0-9]', '', first)[:10].upper() or 'E'
            cand = nm
            k = 1
            while cand in ENUMNAMES:
                k += 1
                cand = '%s_%d' % (nm, k)
            ENUMS[key] = cand
            ENUMNAMES.add(cand)
        return ENUMS[key]

    def template(self):
        A = self.A
        blocks = [p for p in self.pieces if p[2] == 'block']
        ins = collections.defaultdict(list)
        rep = {}
        for p in self.pieces:
            if p[2] == 'block':
                continue
            if p[0] == p[1]:
                ins[p[0]].append(p)
            else:
                if p[0] in rep:
                    self.note('two fields replace atom %d' % p[0])
                    self.ok = False
                rep[p[0]] = p
        out = []
        i = 0
        opens = collections.defaultdict(list)
        for b in blocks:
            opens[b[0]].append(b)
        closes = collections.Counter(b[1] for b in blocks)

        def suffix_like(p):
            if p[2] in (-3, 1, 5):
                return True
            if p[2] == -1:
                return False
            m = re.search(r'\?(.)', p[3])
            return bool(m and m.group(1) in '.,') or p[3].startswith('{') and '?' not in p[3] and self.enum_suffix(p)
        while i <= len(A):
            lst = self.sort_ins(ins.get(i, []))
            for p in lst:
                if suffix_like(p):
                    out.append(p[3])
            for _ in range(closes.get(i, 0)):
                out.append('}')
            for b in sorted(opens.get(i, []), key=lambda b: -b[1]):
                out.append(b[3])
            for p in lst:
                if not suffix_like(p):
                    out.append(p[3])
            if i == len(A):
                break
            if i in rep:
                out.append(rep[i][3])
                i = rep[i][1]
            elif i in self.rz_offset:
                fn, zero = self.rz_offset[i]
                # the offset after an index register that may be absent
                o_ = self.off_field
                sx = 's' if next(f for f in self.fields if f['name'] == o_)['kind'] == 'MO' else 'x'
                out.append('{%s=%d?{%s=0?RZ}{%s!=0?{%s#%s}}}{%s!=%d?{%s}}' % (fn, zero, o_, o_, o_, sx, fn, zero, o_))
                i += 1
            else:
                out.append(esc(A[i]))
                i += 1
        return ''.join(out)

    def enum_suffix(self, p):
        """does an enumeration piece print text that attaches to the left?"""
        m = re.fullmatch(r'\{(f\d+)\}', p[3])
        if not m:
            return False
        f = next(f for f in self.fields if f['name'] == m.group(1))
        if not f['kind'].startswith('E:'):
            return False
        strs = next(k for k, v in ENUMS.items() if v == f['kind'][2:])
        first = next((x for x in strs if x), '')
        return first[:1] in '.,'

    def sort_ins(self, lst):
        import functools

        def cmp(p, q):
            # closers of wrappers, then .reuse, then modifiers, then offsets, then openers
            rank = {-3: 0, 1: 1, 5: 3, 2: 2, -1: 9}
            if rank.get(p[2], 4) != rank.get(q[2], 4):
                return rank.get(p[2], 4) - rank.get(q[2], 4)
            if p[2] == 2 and len(p) > 4 and len(q) > 4:
                for bx in p[4]:
                    for by in q[4]:
                        if (bx, by) in self.order:
                            return self.order[(bx, by)]
                        if (by, bx) in self.order:
                            return -self.order[(by, bx)]
                return p[4][0] - q[4][0]
            return 0
        return sorted(lst, key=functools.cmp_to_key(cmp))

    def emit(self):
        lines = []
        for n in self.notes:
            lines.append('# ' + n)
        pins = ' '.join('%d=%d' % (b, v) for b, v in sorted(self.pins.items()))
        lines.append(('C %s 0x%x %s %s' % (self.name, self.opcode, pins, self.flags)).rstrip())
        lines.append('# base %032x  %s' % (self.base, self.T))
        for f in self.fields:
            lines.append('F %s %s %s' % (f['name'], f['kind'], ranges(f['bits'])))
        if self.zbits:
            for r in ranges(sorted(self.zbits)).split(','):
                lines.append('Z ' + r)
        lines.append('T ' + self.template())
        return lines


def ranges(bits):
    """bit list (field order, low first) -> lo+len[,lo+len]"""
    out = []
    start = prev = bits[0]
    for b in bits[1:]:
        if b == prev + 1:
            prev = b
            continue
        out.append('%d+%d' % (start, prev - start + 1))
        start = prev = b
    out.append('%d+%d' % (start, prev - start + 1))
    return ','.join(out)


def esc(s):
    return s


def f32(v):
    return struct.unpack('<f', struct.pack('<I', v))[0]


def f64hi(v):
    return struct.unpack('<d', struct.pack('<Q', v << 32))[0]


def f16(v):
    return struct.unpack('<e', struct.pack('<H', v))[0]


def fclose(x, a):
    a = a.strip()
    if 'INF' in a:
        return x in (float('inf'), float('-inf')) and (a[0] == '-') == (x < 0)
    if 'NAN' in a:
        return x != x
    y = float(a)
    return y == x or (x != 0 and abs(y - x) <= abs(x) * 1e-6)


DEBUG = bool(os.environ.get('DRAFT_DEBUG'))
ENUMS = {}
ENUMNAMES = set()


def shape(t):
    t = re.sub(r'\b(U?R)\d+', r'\1#', t)
    t = re.sub(r'\b(U?P)\d\b', r'\1#', t)
    t = re.sub(r'-?0x[0-9a-f]+', '#', t)
    return t


def pick_base(words, db):
    """Among words of different shapes take the one whose bits show the most
    when flipped (operands that print, modifiers that are not hidden)."""
    seen = {}
    for w in words:
        s = shape(split_guard(db[w][0])[1])
        e = seen.get(s)
        if e is None:
            seen[s] = [w, db[w][2]]
        else:
            e[1] += db[w][2]
        if len(seen) > 2000:
            break
    cands = sorted(seen.values(), key=lambda e: -e[1])[:5]
    longest = sorted(seen.values(), key=lambda e: -len(atoms(split_guard(db[e[0]][0])[1])))[:5]
    best, bs = None, None
    for w, cnt in cands + [c for c in longest if c not in cands]:
        t0 = split_guard(db[w][0])[1]
        n0 = base_name(t0)
        base = (w | (7 << 12)) & ~(1 << 15)
        res = nvd.dis([base] + [base ^ (1 << b) for b in SWEEP])
        if res[0] is None:
            continue
        vis = sum(1 for t in res[1:] if t is not None and t != res[0] and base_name(t) == n0)
        # prefer real registers over RZ / PT so their fields have plain weights
        sc = (-len(re.findall(r'U?RZ', t0)), vis, len(atoms(t0)), -t0.count('PT'), cnt)
        if bs is None or sc > bs:
            best, bs = w, sc
    return best if best is not None else words[0]


def main():
    dbpath, hints, outpath = sys.argv[1:4]
    db = pickle.load(open(dbpath, 'rb'))
    splits, bases, skips = {}, {}, set()
    nosplit, subs = set(), {}
    if os.path.exists(hints):
        for line in open(hints):
            w = line.split('#')[0].split()
            if not w:
                continue
            if w[0] == 'split':
                splits[int(w[1], 16)] = [int(x) for x in w[2].split(',')]
            elif w[0] == 'base':
                bases[w[1]] = int(w[2], 16)
            elif w[0] == 'skip':
                skips.add(int(w[1], 16))
            elif w[0] == 'nosplit':
                nosplit.add(int(w[1], 16))
            elif w[0] == 'sub':
                # sub CLASS /old/new/   (any delimiter character)
                rest = line.split(None, 2)[2].rstrip('\n')
                d_ = rest[0]
                parts = rest.split(d_)
                subs.setdefault(w[1], []).append((parts[1], parts[2]))
    only = [int(x, 16) for x in sys.argv[4:]]
    by = collections.defaultdict(list)
    for w in db:
        by[op13(w)].append(w)
    out = []
    nbad = 0
    drafts = []
    for op in sorted(by):
        if op in skips or (only and op not in only):
            continue
        words = by[op]
        groups = {(): words}
        if op in splits:
            groups = collections.defaultdict(list)
            for w in words:
                groups[tuple((b, (w >> b) & 1) for b in splits[op])].append(w)
        work = [(key, ws) for key, ws in sorted(groups.items())]
        while work:
            key, ws = work.pop(0)
            mn = collections.Counter(base_name(db[w][0]) for w in ws).most_common(1)[0][0]
            name = '%s_%x' % (re.sub(r'[^A-Za-z0-9]', '', mn), op)
            ks = ''
            if key:
                ks = ','.join('%d=%d' % kv for kv in key)
                name += '_' + ''.join(str(v) for _, v in key)
            bkey = '%x' % op + ('/' + ks if ks else '')
            base = bases.get(bkey) or pick_base(ws, db)
            d = Draft(name, op, key, ws, base, [])
            try:
                d.run()
            except Exception as e:
                import traceback
                d.note('draft failed: %r' % (e,))
                d.note(traceback.format_exc().replace('\n', ' | '))
                d.ok = False
                d.A = getattr(d, 'A', ['?'])
                d.T = getattr(d, 'T', '?')
                d.order = {}
            if not d.ok and d.want_split is not None and len(key) < 7 and op not in nosplit:
                b = d.want_split
                if DEBUG:
                    print('split %s on bit %d: %s' % (name, b, ' ; '.join(n for n in d.notes if not n.startswith('  bit'))[:400]))
                sub = collections.defaultdict(list)
                for w in ws:
                    sub[tuple(sorted(key + ((b, (w >> b) & 1),)))].append(w)
                work = sorted(sub.items()) + work
                continue
            drafts.append(d)
            if not d.ok:
                nbad += 1
    nvd.save()
    body = []
    for d in drafts:
        try:
            lines = d.emit()
            allsubs = [x for k, v in subs.items() for x in v if k == d.name or (k.endswith('*') and d.name.startswith(k[:-1]))]
            def at(m):
                for f in d.fields:
                    if min(f['bits']) == int(m.group(1)):
                        return f['name']
                return '@' + m.group(1)
            for old, new in allsubs:
                old = re.sub(r'@(\d+)', at, old)
                new = re.sub(r'@(\d+)', at, new)
                if '@' in old or '@' in new:
                    continue
                hit = False
                for i, l in enumerate(lines):
                    if l.startswith('T ') and old in l:
                        lines[i] = l.replace(old, new)
                        hit = True
                if not hit and d.name in subs:
                    lines.insert(0, '# hint "sub" did not apply: %r' % old)
            body += lines
        except Exception as e:
            body.append('# %s: emit failed: %r' % (d.name, e))
        body.append('')
    head = ['# generated by gen/draft.py - classes derived by probing nvdisasm', '']
    for key, nm in sorted(ENUMS.items(), key=lambda kv: kv[1]):
        head.append('E %s %s' % (nm, '|'.join('<bad>' if s is None else s for s in key)))
    head.append('')
    open(outpath, 'w').write('\n'.join(head + body) + '\n')
    print('%d classes drafted, %d with open notes' % (len(drafts), nbad))


if __name__ == '__main__':
    main()
