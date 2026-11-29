import sys, os, subprocess, elf
src, kern = 'kb.o', 'kb'
b0 = open(src, 'rb').read(); t = elf.text(b0, kern); ws = elf.words(b0, t)
last = max(i for i, w in enumerate(ws) if (w & 0xfff) == 0x94d)
def fld(w, lo, n): return (w >> lo) & ((1 << n) - 1)
def setf(w, lo, n, v): return (w & ~(((1 << n) - 1) << lo)) | (v << lo)
def setstall(w, s, ny=None):
    if ny is None: ny = fld(w, 109, 1)
    if s > 11 or s == 0: ny = 0
    w = setf(setf(w, 105, 4, s), 109, 1, ny)
    if not ny: w = setf(w, 122, 3, 0)
    return w
def run(tag, f, n='16777216', reps='12'):
    b = bytearray(b0)
    for k in range(last + 1):
        elf.setword(b, t, k, f(k, ws[k]))
    p = 'g_%s.o' % tag; open(p, 'wb').write(b)
    try: r = subprocess.run(['./run', p, kern, n, reps], capture_output=True, text=True, timeout=300).stdout
    except subprocess.TimeoutExpired: r = 'HANG'
    print('%-26s %s' % (tag, ' | '.join(l for l in r.strip().split('\n') if not l.startswith('  out'))[:150])); sys.stdout.flush()
def at(d):   # stalls by address
    return lambda k, w: setstall(w, d[k * 16]) if k * 16 in d else w
run('orig', lambda k, w: w)
run('stall15_all', lambda k, w: setstall(w, 15))
run('stall0_all', lambda k, w: setstall(w, 0))
run('stall11_noyield_all', lambda k, w: setf(setstall(w, 11, 1), 122, 3, 0))
run('noreuse', lambda k, w: setf(w, 122, 3, 0) if fld(w, 109, 1) else w)
run('yield_all', lambda k, w: setf(setf(w, 109, 1, 0), 122, 3, 0) if fld(w, 105, 4) else w)
run('noyield_all', lambda k, w: setf(w, 109, 1, 1) if 0 < fld(w, 105, 4) <= 11 else w)
run('wait3f_all', lambda k, w: setf(w, 116, 6, 0x3f))
run('stall+1', lambda k, w: setstall(w, min(15, fld(w, 105, 4) + 1)) if fld(w, 105, 4) else w)
run('stall-1', lambda k, w: setstall(w, max(1, fld(w, 105, 4) - 1)) if fld(w, 105, 4) else w)
# the sum model on the path FSETP(1f0) -> guard of FFMA(230): ptxas has 1+1+4+7 = 13
run('pred 13,1,1,1 (16)', at({0x1f0: 13, 0x200: 1, 0x210: 1, 0x220: 1}))
run('pred 10,1,1,1 (13)', at({0x1f0: 10, 0x200: 1, 0x210: 1, 0x220: 1}))
run('pred 9,1,1,1 (12)', at({0x1f0: 9, 0x200: 1, 0x210: 1, 0x220: 1}))
run('pred 1,10,1,1 (13)', at({0x1f0: 1, 0x200: 10, 0x210: 1, 0x220: 1}))
run('pred 1,1,1,10 (13)', at({0x1f0: 1, 0x200: 1, 0x210: 1, 0x220: 10}))
run('pred 1,1,1,9 (12)', at({0x1f0: 1, 0x200: 1, 0x210: 1, 0x220: 9}))
# read barrier against a large stall: STL at 180/190 without read barrier, stall 15
run('stl rbar=7', lambda k, w: setf(w, 113, 3, 7) if k * 16 in (0x180, 0x190) else w)
run('stl rbar=7 stall15', lambda k, w: setstall(setf(w, 113, 3, 7), 15) if k * 16 in (0x180, 0x190) else w)
run('stl rbar=7 stall0', lambda k, w: setstall(setf(w, 113, 3, 7), 0) if k * 16 in (0x180, 0x190) else w)
# write barrier against stall 0
run('ldl wbar=7 stall0', lambda k, w: setstall(setf(w, 110, 3, 7), 0) if k * 16 == 0x280 else w)
run('mufu wbar=7 stall0', lambda k, w: setstall(setf(w, 110, 3, 7), 0) if k * 16 == 0x250 else w)
