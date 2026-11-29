#!/usr/bin/env python3
"""xcheck.py - compare the field layout of sm120.def with an instruction
description in the format redplait/denvdis keeps (data12/sm120_1.txt).

    xcheck.py sm120.def /path/to/sm120_1.txt

That file is NVIDIA's own machine description as extracted from nvdisasm by
denvdis; it is not part of this tree and nothing is copied from it.  The
check is one-way: every register / immediate field we derived by probing
must coincide with a bit range that some class of the same opcode names in
its ENCODING section.  Modifier fields are compared as sets of bits.
"""
import re, sys, os, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mktab


def load_md(path):
    by_op = collections.defaultdict(list)   # opcode13 -> list of sets of ranges
    cur, sect, ops, enc = None, None, [], []
    def flush():
        if cur is None:
            return
        rng = set()
        for line in enc:
            for m in re.finditer(r'BITS_(\d+)_([0-9_]+?)_[A-Za-z]', line):
                nums = [int(x) for x in m.group(2).split('_')]
                segs = [(nums[i + 1], nums[i] - nums[i + 1] + 1) for i in range(0, len(nums) - 1, 2)]
                rng.add(tuple(sorted(segs)))
        for o in ops:
            by_op[o].append(rng)
    for line in open(path, errors='replace'):
        if line.startswith('CLASS ') or line.startswith('ALTERNATE CLASS '):
            flush()
            cur, sect, ops, enc = line, None, [], []
            continue
        s = line.strip()
        if s in ('OPCODES', 'ENCODING', 'PROPERTIES', 'PREDICATES', 'CONDITIONS') or s.startswith('FORMAT'):
            sect = s.split()[0]
            continue
        if sect == 'OPCODES':
            m = re.search(r'=\s*0b([01]+)', s)
            if m:
                ops.append(int(m.group(1), 2))
        elif sect == 'ENCODING':
            enc.append(s)
    flush()
    return by_op


def main():
    enums, classes = mktab.load(sys.argv[1])
    md = load_md(sys.argv[2])
    tot = hit = 0
    miss = []
    noop = 0
    for c in classes:
        if c['op'] not in md:
            noop += 1
            continue
        allr = set()
        for r in md[c['op']]:
            allr |= r
        for f in c['fields']:
            if f['kind'] in ('E', 'FLAG'):
                continue
            tot += 1
            key = tuple(sorted(f['bits']))
            if key in allr or any(set(key) <= set(a) for a in allr):
                hit += 1
            else:
                # a field of ours may be part of one of theirs or the reverse
                bits = set(b for lo, ln in f['bits'] for b in range(lo, lo + ln))
                sub = any(bits <= set(b for lo, ln in a for b in range(lo, lo + ln)) for a in allr)
                if sub:
                    hit += 1
                else:
                    miss.append('%s.%s %s %s' % (c['name'], f['name'], f['kind'], f['bits']))
    print('classes %d (opcode not in the description: %d)' % (len(classes), noop))
    print('register / immediate fields %d, inside a field of the description %d' % (tot, hit))
    for m in miss[:40]:
        print('  no counterpart: ' + m)


if __name__ == '__main__':
    main()
