#!/usr/bin/env python3
"""isel_probe.py SHAPES OUTDIR: what ptxas -O0 makes of each kind of PTX statement.

SHAPES is the output of `pxtool shapes`: a count, the shape and one example statement. For every shape whose
operands are registers and constants, a kernel is written that loads the statement's sources from memory,
runs the statement between two bar.sync, and stores its results; ptxas -O0 lowers statement by statement, so
what stands between the two BAR.SYNC of its output is the lowering. Written to OUTDIR/isel.txt:
    == count shape
    example
    SASS lines
The reference that sass/px_isel.c is written from (and checked against)."""
import os, re, subprocess, sys, concurrent.futures

PTXAS = os.environ.get('PTXAS', '/usr/local/cuda-13/bin/ptxas')
NVDIS = os.environ.get('NVDISASM', '/usr/local/cuda-13/bin/nvdisasm')
KIND = {'r': ('.b32', 'u32', 4), 'rd': ('.b64', 'u64', 8), 'f': ('.f32', 'f32', 4), 'fd': ('.f64', 'f64', 8),
        'h': ('.b16', 'u16', 2), 'p': ('.pred', None, 0)}

def regs_of(stmt):
    return re.findall(r'%(rd|fd|r|f|h|p)(\d+)\b', stmt)

def build(example, shape):
    """the module for one example statement, or None if this cannot wrap it"""
    op = shape.split()[1] if shape.startswith('@ ') else shape.split()[0]
    base = op.split('.')[0]
    if base in ('bra', 'ret', 'call', 'trap', 'exit', 'bar', 'brx') or 'sym' in shape or '.param' in op or 'local' in op:
        return None
    st = example.rstrip(';')
    guard = None
    m = re.match(r'@(!?)%p(\d+)\s+(.*)', st)
    if m:
        guard = m.group(2)
        st = m.group(3)
    body = st.split(None, 1)
    args = body[1] if len(body) > 1 else ''
    # destinations: the registers of the first operand (a vector's members, a pair's two), except for stores
    first = re.match(r'\s*(\{[^}]*\}|[^,]*)', args).group(1)
    nodst = base in ('st', 'red', 'prefetch', 'stmatrix', 'cp', 'membar', 'nop')
    dst = [] if nodst else regs_of(first)
    allr = regs_of(st) + ([('p', guard)] if guard else [])
    src = []
    for r in allr:
        if r not in src and (r not in dst or allr.count(r) > first.count('%' + r[0] + r[1]) or False):
            src.append(r)
    src = [r for r in dict.fromkeys(allr) if r not in dst or len(re.findall(r'%' + r[0] + r[1] + r'\b', st)) > len(re.findall(r'%' + r[0] + r[1] + r'\b', first))]
    if guard:
        dst_in = [r for r in dst if r not in src]
        src += dst_in  # (the old value shows under a guard)
    decl = {}
    for k, n in dict.fromkeys(allr):
        decl[k] = max(decl.get(k, 0), int(n) + 1)
    L = ['.version 9.2', '.target sm_120a', '.address_size 64', '',
         '.visible .entry probe(.param .u64 probe_param_0, .param .u64 probe_param_1)', '{']
    for k, n in decl.items():
        L.append('\t.reg %s %%%s<%d>;' % (KIND[k][0], k, n + 2 if k in ('r', 'rd') else n))
    if 'r' not in decl:
        L.append('\t.reg .b32 %r<2>;')
        decl['r'] = 0
    if 'rd' not in decl:
        L.append('\t.reg .b64 %rd<2>;')
        decl['rd'] = 0
    if 'p' not in decl:
        L.append('\t.reg .pred %p<1>;')
    ti, tp = '%%r%d' % decl['r'], '%%r%d' % (decl['r'] + 1)
    pin, pout = '%%rd%d' % decl['rd'], '%%rd%d' % (decl['rd'] + 1)
    L.append('\tld.param.u64 %s, [probe_param_0];' % pin)
    L.append('\tld.param.u64 %s, [probe_param_1];' % pout)
    off = 0
    for k, n in src:
        if k == 'p':
            L.append('\tld.global.u32 %s, [%s+%d];' % (ti, pin, off))
            L.append('\tsetp.ne.b32 %%p%s, %s, 0;' % (n, ti))
        else:
            L.append('\tld.global.%s %%%s%s, [%s+%d];' % (KIND[k][1], k, n, pin, off))
        off += 8
    L.append('\tbar.sync 0;')
    L.append('\t' + example.rstrip(';') + ';')
    L.append('\tbar.sync 0;')
    off = 0
    for k, n in dst:
        if k == 'p':
            L.append('\tselp.b32 %s, 1, 0, %%p%s;' % (tp, n))
            L.append('\tst.global.u32 [%s+%d], %s;' % (pout, off, tp))
        else:
            L.append('\tst.global.%s [%s+%d], %%%s%s;' % (KIND[k][1], pout, off, k, n))
        off += 8
    L += ['\tret;', '}', '']
    return '\n'.join(L)

def run(job):
    i, cnt, shape, ex, out = job
    mod = build(ex, shape)
    if mod is None:
        return (i, cnt, shape, ex, None, 'not wrapped')
    p = os.path.join(out, 'p%04d.ptx' % i)
    open(p, 'w').write(mod)
    r = subprocess.run([PTXAS, '-arch=sm_120a', '-O0', p, '-o', p[:-4] + '.o'], capture_output=True, text=True)
    if r.returncode:
        return (i, cnt, shape, ex, None, 'ptxas: ' + (r.stderr.strip().split('\n')[0])[:150])
    d = subprocess.run([NVDIS, '-c', p[:-4] + '.o'], capture_output=True, text=True).stdout
    ins = [re.sub(r'/\*[0-9a-f]+\*/', '', l).strip().rstrip(';').strip() for l in d.split('\n') if re.match(r'\s*/\*[0-9a-f]{4}\*/', l)]
    bars = [k for k, l in enumerate(ins) if l.startswith('BAR.SYNC')]
    if len(bars) != 2:
        return (i, cnt, shape, ex, None, '%d BAR.SYNC' % len(bars))
    # (each bar.sync is itself several instructions at -O0: what sets it up before the second one is cut off below)
    return (i, cnt, shape, ex, ins[bars[0] + 1:bars[1]], None)

def main():
    shapes, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    jobs = []
    for i, l in enumerate(open(shapes)):
        m = re.match(r'\s*(\d+) ([^\t]*)\t(.*)', l.rstrip('\n'))
        if m:
            jobs.append((i, int(m.group(1)), m.group(2).strip(), m.group(3), out))
    with concurrent.futures.ThreadPoolExecutor(16) as ex:
        res = list(ex.map(run, jobs))
    ok = 0
    with open(os.path.join(out, 'isel.txt'), 'w') as f:
        for i, cnt, shape, exs, ins, err in res:
            f.write('== %d %s\n%s\n' % (cnt, shape, exs))
            if ins is None:
                f.write('  !! %s\n' % err)
            else:
                ok += 1
                for l in ins:
                    f.write('  ' + l + '\n')
    print('%d shapes, %d lowered' % (len(res), ok))

main()
