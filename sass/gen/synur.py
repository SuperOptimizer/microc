"""synur.py GENDIR RAWDB OUT.pkl [MORE.pkl...] - uniform-register operand forms for sm_8x, made from the
register forms of the corpus (b: opcode 0xcxx, c: 0xexx, bit 91) and kept where nvdisasm -b SM89 reads them
(docs/sass-ampere-ada.md)."""
import pickle, sys, random, collections
sys.path.insert(0, sys.argv[1])
import nvdoracle
db = pickle.load(open(sys.argv[2], 'rb'))
for extra in sys.argv[4:]:
    db.update(pickle.load(open(extra, 'rb')))
by = collections.defaultdict(list)
for w, v in db.items():
    op = w & 0xfff
    if (op >> 9) == 1 and not v[0].split()[0].startswith(('U', '@U')):
        by[op].append(w)
random.seed(1)
cand = []
for op, ws in by.items():
    # (diverse modifiers: one per distinct bits 72..90)
    seen = {}
    for w in ws:
        seen.setdefault((w >> 72) & 0x7ffff, w)
    pick = list(seen.values())[:300]
    for w in pick:
        b = (w >> 32) & 0xff
        c = (w >> 64) & 0xff
        u = lambda r: 63 if r == 255 else r & 0x3f
        n = (w & ~0xfff) | (0xc00 | (op & 0x1ff)) | (1 << 91)
        n = (n & ~(0xff << 32)) | (u(b) << 32)
        cand.append(n)
        n2 = (w & ~0xfff) | (0xe00 | (op & 0x1ff)) | (1 << 91)
        n2 = (n2 & ~(0xff << 32) & ~(0xff << 64)) | (u(c) << 32) | (b << 64)
        cand.append(n2)
cand = [c for c in set(cand) if c not in db]
print(len(cand), 'candidates', file=sys.stderr)
res = nvdoracle.dis(cand, arch='SM89')
nvdoracle.save()
out = {}
for w, t in zip(cand, res):
    if t and 'UR' in t and '?' not in t and 'INVALID' not in t:
        out[w] = [t, 0, 1]
print(len(out), 'decoded', file=sys.stderr)
pickle.dump(out, open(sys.argv[3], 'wb'))
ops = collections.Counter(t[0].split()[0].lstrip('@!P0123456T ') for t in out.values())
print(sorted(ops.items())[:200], file=sys.stderr)
