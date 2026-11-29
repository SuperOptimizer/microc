"""expb.py CUBIN KERNEL OUTDIR : mutate one scheduling field of one instruction
at a time and run the result.  Prints one line per mutation."""
import sys, os, struct, subprocess, elf
from concurrent.futures import ThreadPoolExecutor
src, kern, out = sys.argv[1:4]
N, REPS = '1048576', '20'
os.makedirs(out, exist_ok=True)
b0 = open(src, 'rb').read(); t = elf.text(b0, kern); ws = elf.words(b0, t)
NVD = '/usr/local/cuda-13/bin/nvdisasm'
def nvd(w):
    p = os.path.join(out, 'w%d.bin' % os.getpid()); open(p, 'wb').write(w.to_bytes(16, 'little'))
    r = subprocess.run([NVD, '-b', 'SM120a', '-ndf', p], capture_output=True, text=True)
    for l in r.stdout.splitlines():
        if '/*0000*/' in l: return l.split('*/', 1)[1].split(';')[0].strip()
    return None
def run(tag, k, w):
    b = bytearray(b0); elf.setword(b, t, k, w)
    p = os.path.join(out, tag + '.o'); open(p, 'wb').write(b)
    try:
        r = subprocess.run(['./run', p, kern, N, REPS], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return 'HANG'
    os.unlink(p)
    hs = [l.split() for l in r.stdout.splitlines() if l.startswith('hash')]
    if 'ERR' in r.stdout or not hs: return 'ERR ' + r.stdout.strip().replace('\n', ' ')[:60]
    good = sum(int(c[1:]) for h, c in [x[1:] for x in hs] if h == REF)
    tot = sum(int(x[2][1:]) for x in hs)
    return 'same' if good == tot else 'DIFF %d/%d wrong, %d distinct' % (tot - good, tot, len(hs))
def fld(w, lo, n): return (w >> lo) & ((1 << n) - 1)
def setf(w, lo, n, v): return (w & ~(((1 << n) - 1) << lo)) | (v << lo)
def setstall(w, s):
    ny = fld(w, 109, 1)
    if s > 11 or s == 0: ny = 0
    w = setf(setf(w, 105, 4, s), 109, 1, ny)
    if not ny: w = setf(w, 122, 3, 0)
    return w
r0 = subprocess.run(['./run', src, kern, N, REPS], capture_output=True, text=True).stdout
REF = [l.split()[1] for l in r0.splitlines() if l.startswith('hash')]
assert len(REF) == 1, r0
REF = REF[0]
last = max(i for i, w in enumerate(ws) if (w & 0xfff) == 0x94d)   # last EXIT
jobs = []
for k in range(last + 1):
    w = ws[k]; st = fld(w, 105, 4); ny = fld(w, 109, 1); ex = fld(w, 122, 3)
    for s in range(0, st): jobs.append((k, 'stall=%d' % s, setstall(w, s)))
    if st < 15: jobs.append((k, 'stall=15', setstall(w, 15)))
    if fld(w, 116, 6):
        jobs.append((k, 'wait=0', setf(w, 116, 6, 0)))
    else:
        jobs.append((k, 'wait=3f', setf(w, 116, 6, 0x3f)))
    if fld(w, 110, 3) != 7:
        jobs.append((k, 'wbar=7', setf(w, 110, 3, 7)))
        jobs.append((k, 'wbar=7,stall=15', setstall(setf(w, 110, 3, 7), 15)))
    if fld(w, 113, 3) != 7: jobs.append((k, 'rbar=7', setf(w, 113, 3, 7)))
    if st <= 11 and st and not (ny and ex): jobs.append((k, 'yield^', setf(w, 109, 1, 1 - ny)))
    if ny and ex: jobs.append((k, 'reuse=0', setf(w, 122, 3, 0)))
    if st and st <= 11:
        for bit in (1, 2, 4):
            if not (ny and ex & bit):
                w2 = setf(setf(w, 109, 1, 1), 122, 3, (ex if ny else 0) | bit)
                if nvd(w2) and '.reuse' in nvd(w2): jobs.append((k, 'reuse|=%d' % bit, w2))
def one(j):
    k, name, w = j
    return k, name, run('m%d_%s' % (k, name.replace('|', 'o').replace('^', 'x').replace(',', '_')), k, w)
txt = {}
print('reference', REF, 'mutations', len(jobs)); sys.stdout.flush()
with ThreadPoolExecutor(4) as ex_:
    for k, name, res in ex_.map(one, jobs):
        if k not in txt: txt[k] = nvd(ws[k])
        print('%04x %-34.34s S%02d %-16s %s' % (k * 16, txt[k], fld(ws[k], 105, 4), name, res)); sys.stdout.flush()
