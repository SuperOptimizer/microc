"""minimal cubin helpers for the experiments"""
import struct
def sections(b):
    shoff, = struct.unpack_from('<Q', b, 40); shnum, shstr = struct.unpack_from('<HH', b, 60)
    sh = [list(struct.unpack_from('<IIQQQQIIQQ', b, shoff + i * 64)) for i in range(shnum)]
    so = sh[shstr][4]; out = []
    for i, s in enumerate(sh):
        name = b[so + s[0]:b.index(b'\0', so + s[0])].decode()
        out.append(dict(i=i, name=name, type=s[1], flags=s[2], off=s[4], size=s[5], hdr=shoff + i * 64))
    return out
def text(b, fn=None):
    for s in sections(b):
        if s['name'].startswith('.text.') and (fn is None or s['name'] == '.text.' + fn): return s
def words(b, s):
    return [int.from_bytes(b[s['off'] + i:s['off'] + i + 16], 'little') for i in range(0, s['size'], 16)]
def setword(b, s, k, w):
    b[s['off'] + 16 * k:s['off'] + 16 * k + 16] = w.to_bytes(16, 'little')
