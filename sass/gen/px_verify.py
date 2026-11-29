#!/usr/bin/env python3
"""px_verify.py SHAPES OUT.ptx OUT.names: kernels that check our code for each kind of PTX statement against ptxas's.

SHAPES is the output of `pxtool shapes`. For every shape whose operands are registers and constants, two
kernels are written (v<n>a, v<n>b): every register of the example statement is given a value made from the
thread's number (a: floats that are numbers of ordinary size, shift counts below 64; b: any bits), the
statement runs, and its results are folded into one word stored at out[thread]. The module goes through ptxas
-O3, our code replaces ptxas's (pxtool cc), and both are run (sass/exp/px/vrun.c): the 256 words must be the
same. OUT.names: kernel, shape."""
import re, sys

KIND = {'r': '.b32', 'rd': '.b64', 'f': '.f32', 'fd': '.f64', 'h': '.b16', 'p': '.pred', 'b': '.b8'}
SKIP = ('bra', 'ret', 'call', 'trap', 'exit', 'bar', 'brx', 'ld', 'st', 'red', 'atom', 'cp', 'membar', 'prefetch',
        'shfl', 'redux', 'vote', 'match', 'ldmatrix', 'cvta', 'nop', 'pmevent')

def regs_of(s):
    return re.findall(r'%(rd|fd|r|f|h|p|b)(\d+)\b', s)

def kernel(name, shape, example, raw):
    st = example.rstrip(';')
    # (a .b8 register the compilers name t or u)
    if 'e2m1x2' in st or '.u8' in st.split()[0] or 'cvt.u8.' in st:
        st = re.sub(r'(?<![%\w.:])t(?![\w:])', '%b1', st)
        st = re.sub(r'(?<![%\w.:])u(?![\w:])', '%b2', st)
    m = re.match(r'@(!?)%p(\d+)\s+(.*)', st)
    body = (m.group(3) if m else st).split(None, 1)
    op, args = body[0], body[1] if len(body) > 1 else ''
    base = op.split('.')[0]
    if base in SKIP or any(c in args for c in '[(|') or 'sp::' in op:
        return None
    first = re.match(r'\s*(\{[^}]*\}|[^,]*)', args).group(1)
    toks = [t.strip() for t in args.replace('{', '').replace('}', '').split(',')]
    for t in toks:
        if not (re.fullmatch(r'!?%(rd|fd|r|f|h|p|b)\d+', t) or re.fullmatch(r'-?\d+|0[fF][0-9a-fA-F]{8}|0[dD][0-9a-fA-F]{16}|0x[0-9a-fA-F]+', t)):
            return None
    toks[0] = first
    allr = []
    for r in regs_of(st):
        if r not in allr:
            allr.append(r)
    dst = [r for r in regs_of(toks[0])]
    L = []
    P = L.append
    P('.visible .entry %s(.param .u64 p_o, .param .u32 p_n)\n{' % name)
    for k, n in allr:
        P('\t.reg %s %%%s%s;' % (KIND[k], k, n))
    P('\t.reg .b32 %x<8>;\n\t.reg .b64 %y<4>;\n\t.reg .pred %q0;')
    P('\tld.param.u64 %y3, [p_o];\n\tmov.u32 %x0, %tid.x;\n\tmov.u32 %x1, %ctaid.x;\n\tshl.b32 %x1, %x1, 6;\n\tadd.u32 %x0, %x0, %x1;')
    def mix(dst_, c):
        P('\tmul.lo.u32 %s, %%x0, 2654435761;\n\tadd.u32 %s, %s, %d;\n\tshr.u32 %%x3, %s, 15;\n\txor.b32 %s, %s, %%x3;' % (dst_, dst_, dst_, c, dst_, dst_, dst_))
        P('\tmul.lo.u32 %s, %s, 739982445;\n\tshr.u32 %%x3, %s, 12;\n\txor.b32 %s, %s, %%x3;' % (dst_, dst_, dst_, dst_, dst_))
    shiftop = base in ('shl', 'shr', 'shf')
    divop = base in ('div', 'rem')
    for i, (k, n) in enumerate(allr):
        reg = '%%%s%s' % (k, n)
        c = 40503 * (i + 1) + 977
        mix('%x2', c)
        last = len(toks) > 1 and toks[-1] == reg and len(toks) >= 3
        if k in ('r', 'rd') and shiftop and not raw and last:
            P('\tand.b32 %x2, %x2, 63;')
        if k in ('r', 'rd') and divop and last:
            P('\tor.b32 %x2, %x2, 1;')
        if k == 'r':
            P('\tmov.u32 %s, %%x2;' % reg)
        elif k == 'h':
            P('\tcvt.u16.u32 %s, %%x2;' % reg)
        elif k == 'b':
            P('\tcvt.u8.u32 %s, %%x2;' % reg)
        elif k == 'p':
            P('\tand.b32 %%x3, %%x2, 1;\n\tsetp.ne.u32 %s, %%x3, 0;' % reg)
        elif k == 'f':
            if raw:
                P('\tmov.b32 %s, %%x2;' % reg)
            else:
                P('\tshr.s32 %%x3, %%x2, 12;\n\tcvt.rn.f32.s32 %s, %%x3;\n\tmul.rn.f32 %s, %s, 0f3A83126F;' % (reg, reg, reg))
        elif k == 'rd':
            if (shiftop and not raw and last) or (divop and last and False):
                P('\tcvt.u64.u32 %s, %%x2;' % reg)
            else:
                mix('%x4', c + 7919)
                P('\tcvt.u64.u32 %%y0, %%x4;\n\tcvt.u64.u32 %%y1, %%x2;\n\tshl.b64 %%y0, %%y0, 32;\n\tor.b64 %s, %%y0, %%y1;' % reg)
        elif k == 'fd':
            if raw:
                mix('%x4', c + 7919)
                P('\tcvt.u64.u32 %%y0, %%x4;\n\tcvt.u64.u32 %%y1, %%x2;\n\tshl.b64 %%y0, %%y0, 32;\n\tor.b64 %%y0, %%y0, %%y1;\n\tmov.b64 %s, %%y0;' % reg)
            else:
                P('\tshr.s32 %%x3, %%x2, 12;\n\tcvt.rn.f64.s32 %s, %%x3;\n\tmul.rn.f64 %s, %s, 0d3F50624DD2F1A9FC;' % (reg, reg, reg))
    P('\t' + st + ';')
    P('\tmov.u32 %x5, 0;')
    for k, n in dst:
        reg = '%%%s%s' % (k, n)
        P('\tmul.lo.u32 %x5, %x5, 31;')
        if k == 'r':
            P('\txor.b32 %%x5, %%x5, %s;' % reg)
        elif k == 'h':
            P('\tcvt.u32.u16 %%x3, %s;\n\txor.b32 %%x5, %%x5, %%x3;' % reg)
        elif k == 'b':
            P('\tcvt.u32.u8 %%x3, %s;\n\txor.b32 %%x5, %%x5, %%x3;' % reg)
        elif k == 'p':
            P('\tselp.b32 %%x3, 1, 0, %s;\n\txor.b32 %%x5, %%x5, %%x3;' % reg)
        elif k == 'f':
            P('\tmov.b32 %%x3, %s;\n\txor.b32 %%x5, %%x5, %%x3;' % reg)
        else:
            if k == 'fd':
                P('\tmov.b64 %%y0, %s;' % reg)
            else:
                P('\tmov.u64 %%y0, %s;' % reg)
            P('\tcvt.u32.u64 %x3, %y0;\n\txor.b32 %x5, %x5, %x3;\n\tshr.u64 %y0, %y0, 32;\n\tcvt.u32.u64 %x3, %y0;\n\tmul.lo.u32 %x5, %x5, 31;\n\txor.b32 %x5, %x5, %x3;')
    P('\tcvt.u64.u32 %y0, %x0;\n\tshl.b64 %y0, %y0, 2;\n\tadd.u64 %y0, %y3, %y0;\n\tst.global.u32 [%y0], %x5;\n\tret;\n}\n')
    return '\n'.join(L)

def main():
    out = ['.version 9.1', '.target sm_120a', '.address_size 64', '']
    names = []
    n = 0
    for line in open(sys.argv[1]):
        line = line.rstrip('\n')
        if '\t' not in line:
            continue
        head, ex = line.split('\t', 1)
        shape = head.strip().split(None, 1)[1]
        n += 1
        for v in 'ab':
            k = kernel('v%d%s' % (n, v), shape, ex, v == 'b')
            if k:
                out.append(k)
                names.append('v%d%s\t%s\t%s' % (n, v, shape, ex))
    open(sys.argv[2], 'w').write('\n'.join(out))
    open(sys.argv[3], 'w').write('\n'.join(names) + '\n')
    print(len(names), 'kernels')

main()
