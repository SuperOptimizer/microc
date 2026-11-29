#!/usr/bin/env python3
"""fuzz.py - test the tables on words the corpus does not contain.

    fuzz.py SM120.def N OUT.txt [seed]

For every class, N words are made by giving each field a random value (the
pinned bits and the opcode stay), nvdisasm is asked what they mean, and the
ones it accepts are written as "hi lo pc 1 text" lines for `sasstool check`.
Fields of the kinds R/U/P take the zero register one time in four, so the
forms nvdisasm prints differently for RZ / PT get exercised.
"""
import os, random, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mktab
import nvdoracle as nvd


def main():
    src, n, out = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    rnd = random.Random(int(sys.argv[4]) if len(sys.argv) > 4 else 1)
    enums, classes = mktab.load(src)
    lines, stats = [], []
    for c in classes:
        val = (c['op'] & 0xfff) | ((c['op'] >> 12) << 91)
        for lo, ln, v in c['pins']:
            val |= v << lo
        pcrel = any(f['kind'] == 'REL' for f in c['fields'])
        reuse = [int(x) for x in re.findall(r'\{r([0-2])\?', c['fmt'])]
        words = []
        for _ in range(n if not pcrel else max(4, n // 8)):
            w = val
            for f in c['fields']:
                width = sum(b[1] for b in f['bits'])
                k = f['kind']
                if k == 'E':
                    legal = [i for i, s in enumerate(enums[f['arg']]) if s is not None]
                    v = rnd.choice(legal)
                elif k in ('R', 'U', 'P', 'UP') and rnd.random() < 0.25:
                    v = (1 << width) - 1
                elif k == 'R':
                    v = rnd.randrange(0, 254)
                elif k in ('X', 'S', 'MO', 'UMO', 'SC') and rnd.random() < 0.4:
                    v = rnd.choice([0, 1, 2, 4, 0x10, 0x100, 0x10000, (1 << width) - 1, 1 << (width - 1)]) & ((1 << width) - 1)
                else:
                    v = rnd.getrandbits(width)
                sh = 0
                for lo, ln in f['bits']:
                    w |= ((v >> sh) & ((1 << ln) - 1)) << lo
                    sh += ln
            # guard, scheduling: any stall, barriers, wait mask; reuse only
            # where the class prints it and only without yield
            w |= rnd.choice([7, 7, rnd.randrange(8)]) << 12
            w |= rnd.getrandbits(1) << 15 if (w >> 12) & 7 != 7 else 0
            ny = rnd.getrandbits(1)
            stall = rnd.randrange(1, 12) if ny else rnd.randrange(0, 16)
            w |= (stall | (ny << 4)) << 105
            w |= rnd.choice([7, rnd.randrange(6)]) << 110
            w |= rnd.choice([7, rnd.randrange(6)]) << 113
            w |= rnd.getrandbits(6) << 116
            if ny:
                for r in reuse:
                    w |= rnd.getrandbits(1) << (122 + r)
            words.append(w)
        if pcrel:
            texts = nvd.dis(words, batch=1, key='@0')
        else:
            texts = nvd.dis(words)
        ok = 0
        for w, t in zip(words, texts):
            if t is None:
                continue
            if re.search(r'INVALID|\?\?\?', t):
                continue  # nvdisasm itself calls the value invalid
            ok += 1
            lines.append('%016x %016x 0 1 %s' % (w >> 64, w & (2**64 - 1), t))
        stats.append((c['name'], len(words), ok))
    nvd.save()
    open(out, 'w').write('\n'.join(lines) + '\n')
    tot = sum(s[1] for s in stats)
    acc = sum(s[2] for s in stats)
    print('%d classes, %d words made, %d accepted by nvdisasm' % (len(stats), tot, acc))
    low = [s for s in stats if s[2] * 2 < s[1]]
    if low:
        print('classes with under half accepted: ' + ' '.join('%s:%d/%d' % (a, c_, b) for a, b, c_ in low))


if __name__ == '__main__':
    main()
