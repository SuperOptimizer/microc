# rncmp.py REF.cubin OURS.cubin [SEEDS]: on the pod; probe rn1 (k_rn) run with both, and how far our quotients,
# roots and reciprocals are from ptxas's, which are the nearest: in units of the last place, by kind
import subprocess, sys
def run(c, n):
    o = subprocess.run(['./kdump', c, 'k_rn', str(n), '4096'], capture_output=True, text=True).stdout.split('\n')
    return [int(l.split()[1], 16) for l in o if len(l.split()) == 2]
def key(x, bits):   # the numbers in their order as integers; None for a NaN
    sign = x >> (bits - 1); mag = x & ((1 << (bits - 1)) - 1)
    inf = (0xff << 23) if bits == 32 else (0x7ff << 52)
    if mag > inf: return None
    return -mag if sign else mag
K = [('div32', 0, 32), ('sqrt32', 1, 32), ('rcp32', 2, 32), ('div32/3', 3, 32), ('div64', 4, 64), ('sqrt64', 6, 64), ('rcp64', 8, 64),
     ('div64/3', 10, 64), ('sqrt32 |a|', 12, 32), ('sqrt64 |a|', 14, 64)]
st = {k[0]: [0, 0, 0, 0, None] for k in K}   # sets, differing, worst, a NaN or an infinity or a zero on one side only, an example
for n in range(1, int(sys.argv[3]) + 1 if len(sys.argv) > 3 else 41):
    a, b = run(sys.argv[1], n), run(sys.argv[2], n)
    if len(a) != 4096 or len(b) != 4096: print('no output for seed', n); sys.exit(1)
    for t in range(256):
        for nm, w, bits in K:
            x = a[t * 16 + w] | (a[t * 16 + w + 1] << 32 if bits == 64 else 0)
            y = b[t * 16 + w] | (b[t * 16 + w + 1] << 32 if bits == 64 else 0)
            s = st[nm]; s[0] += 1
            kx, ky = key(x, bits), key(y, bits)
            if kx is None and ky is None: continue
            inf = (0xff << 23) if bits == 32 else (0x7ff << 52)
            if kx is None or ky is None or (abs(kx) == inf) != (abs(ky) == inf) or ((kx == 0) != (ky == 0) and abs(kx - ky) > 4):
                s[3] += 1; s[4] = s[4] or (n, t, '%x' % x, '%x' % y); continue
            d = abs(kx - ky)
            if d: s[1] += 1
            if d > s[2]: s[2] = d; s[4] = (n, t, '%x' % x, '%x' % y)
for nm, w, bits in K:
    s = st[nm]; print('%-11s %7d sets: %6d differ, the worst by %d, %d of another kind %s' % (nm, s[0], s[1], s[2], s[3], s[4] or ''))
