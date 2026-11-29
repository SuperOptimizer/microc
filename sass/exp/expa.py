import struct, subprocess, elf
b0 = open('ka.o', 'rb').read()
def run(name, b):
    open(name, 'wb').write(b)
    r = subprocess.run(['./run', name, 'ka', '4096', '3'], capture_output=True, text=True)
    print('%-28s %s' % (name, ' | '.join(r.stdout.strip().split('\n'))))
def patch_text(b):
    b = bytearray(b); t = elf.text(b); o = t['off'] + 0xd0 + 4
    assert b[o:o + 4] == struct.pack('<f', 3.0); b[o:o + 4] = struct.pack('<f', 5.0); return b
def strip(b):          # drop the trailing merc sections from the header table
    b = bytearray(b); s = elf.sections(b)
    first = min(x['i'] for x in s if 'merc' in x['name'])
    assert all('merc' in x['name'] for x in s[first:])
    struct.pack_into('<H', b, 60, first); return b
def zero(b, pred):
    b = bytearray(b)
    for x in elf.sections(b):
        if pred(x['name']) and x['size']: b[x['off']:x['off'] + x['size']] = bytes(x['size'])
    return b
def flip(b, pred):
    b = bytearray(b)
    for x in elf.sections(b):
        if pred(x['name']):
            for i in range(x['off'] + 16, x['off'] + x['size']): b[i] ^= 0x5a
    return b
run('a0_orig.o', b0)
run('a1_text5.o', patch_text(b0))
run('a2_strip.o', strip(b0))
run('a3_strip_text5.o', strip(patch_text(b0)))
run('a4_capmerc_zero.o', zero(b0, lambda n: n.startswith('.nv.capmerc')))
run('a5_capmerc_garbage.o', flip(b0, lambda n: n.startswith('.nv.capmerc')))
run('a6_allmerc_zero.o', zero(b0, lambda n: 'merc' in n))
run('a7_allmerc_zero_text5.o', zero(patch_text(b0), lambda n: 'merc' in n))
