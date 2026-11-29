"""expc.py: which registers may a kernel name?  ka.o: R9 (written at 0xd0,
read at 0xf0) renamed to Rn; then the same with EIATTR_REGCOUNT raised."""
import struct, subprocess, elf
b0 = open('ka.o', 'rb').read()
def info(b):
    for s in elf.sections(b):
        if s['name'] == '.nv.info':
            d = b[s['off']:s['off'] + s['size']]; o = 0
            while o < len(d):
                f, a, v = struct.unpack_from('<BBH', d, o)
                if f == 4 and a == 0x2f: return s['off'] + o + 8, struct.unpack_from('<I', d, o + 8)[0]
                o += 4 + (v if f == 4 else 0)
def run(tag, n, regcount=None):
    b = bytearray(b0); t = elf.text(b); ws = elf.words(b, t)
    w = ws[0xd]; assert (w >> 16) & 255 == 9; w = (w & ~(255 << 16)) | (n << 16); elf.setword(b, t, 0xd, w)
    w = ws[0xf]; assert (w >> 64) & 255 == 9; w = (w & ~(255 << 64)) | (n << 64); elf.setword(b, t, 0xf, w)
    if regcount is not None:
        o, _ = info(b); struct.pack_into('<I', b, o, regcount)
    open('c.o', 'wb').write(b)
    r = subprocess.run(['./run', 'c.o', 'ka', '4096', '3'], capture_output=True, text=True).stdout
    print('%-28s %s' % (tag, ' | '.join(l for l in r.strip().split('\n') if not l.startswith('  out'))[:90]))
o, rc = info(b0); print('REGCOUNT', rc, '(the kernel names R0..R9)')
for n in range(9, 16): run('R%d' % n, n)
for n in (12, 13, 14, 20, 40, 100, 200, 253): run('R%d, REGCOUNT %d' % (n, n + 3), n, n + 3)
for n in (20,): 
    for rc2 in (n + 1, n + 2): run('R%d, REGCOUNT %d' % (n, rc2), n, rc2)
