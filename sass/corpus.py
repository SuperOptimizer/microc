#!/usr/bin/env python3
"""corpus.py - build a corpus of ptxas output and measure the tables on it.

    corpus.py WORK FILE_OR_DIR...

  1. every distinct *.ptx is compiled:  ptxas -arch=sm_120a -O3  -> WORK/obj/<hash>.o
     (files ptxas rejects are listed and left out); *.o and *.cubin are
     taken as cubins made elsewhere (nvcc -cubin, other ptxas options)
  2. every code section is cut out and given to `nvdisasm -b SM120a`; the
     distinct words with their text go to WORK/rawdb.pkl and WORK/rawdb.txt
     ("hi lo pc count text")
  3. `sasstool rt`    : cubin read -> re-encode every instruction -> re-lay-out
                        -> write, compared byte for byte with ptxas's file
     `sasstool check` : decode / encode / print of every distinct word,
                        the text compared with nvdisasm's
  4. the totals are printed

Nothing here touches a GPU.  Environment: CUDA_BIN (default
/usr/local/cuda-13/bin), SASSTOOL (default ./sasstool next to this file),
JOBS (default 12).
"""
import glob, hashlib, os, pickle, re, struct, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
CUDA = os.environ.get('CUDA_BIN', '/usr/local/cuda-13/bin')
TOOL = os.environ.get('SASSTOOL', os.path.join(HERE, 'sasstool'))
JOBS = int(os.environ.get('JOBS', '12'))
ARCH = os.environ.get('SASS_ARCH', 'sm_120a')
PTXAS_FLAGS = os.environ.get('PTXAS_FLAGS', '').split()
RI = re.compile(r'^\s*/\*([0-9a-f]+)\*/\s+(.*?)\s*;')


def text_sections(path):
    b = open(path, 'rb').read()
    shoff, = struct.unpack_from('<Q', b, 40)
    shnum, shstr = struct.unpack_from('<HH', b, 60)
    sh = [struct.unpack_from('<IIQQQQIIQQ', b, shoff + i * 64) for i in range(shnum)]
    so = sh[shstr][4]
    out = []
    for s in sh:
        name = b[so + s[0]:b.index(b'\0', so + s[0])].decode()
        if s[1] == 1 and (s[2] & 4) and not (s[2] & 0x10000000):
            out.append((name, b[s[4]:s[4] + s[5]]))
    return out


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    work = sys.argv[1]
    for d in ('obj', 'raw'):
        os.makedirs(os.path.join(work, d), exist_ok=True)
    srcs, cubins = [], []
    for a in sys.argv[2:]:
        if os.path.isdir(a):
            srcs += sorted(glob.glob(os.path.join(a, '**', '*.ptx'), recursive=True))
            cubins += sorted(glob.glob(os.path.join(a, '**', '*.o'), recursive=True))
            cubins += sorted(glob.glob(os.path.join(a, '**', '*.cubin'), recursive=True))
        elif a.endswith('.o') or a.endswith('.cubin'):
            cubins.append(a)
        else:
            srcs.append(a)
    uniq = {}
    for p in srcs:
        h = hashlib.sha256(open(p, 'rb').read()).hexdigest()[:16]
        uniq.setdefault(h, p)
    # cubins made elsewhere (nvcc -cubin, ptxas with other options) are taken as they are
    extra = []
    for p in cubins:
        if os.path.abspath(p).startswith(os.path.abspath(os.path.join(work, 'obj')) + os.sep):
            continue
        d = open(p, 'rb').read()
        h = 'c' + hashlib.sha256(d).hexdigest()[:15]
        o = os.path.join(work, 'obj', h + '.o')
        if not os.path.exists(o):
            open(o, 'wb').write(d)
        if h not in extra:
            extra.append(h)

    def compile_one(item):
        h, p = item
        o = os.path.join(work, 'obj', h + '.o')
        if os.path.exists(o):
            return h, True
        r = subprocess.run([os.path.join(CUDA, 'ptxas'), '-arch=' + ARCH, '-O3'] + PTXAS_FLAGS + [p, '-o', o],
                           capture_output=True, text=True)
        if r.returncode != 0 and os.path.exists(o):
            os.unlink(o)
        return h, r.returncode == 0

    with ThreadPoolExecutor(JOBS) as ex:
        res = list(ex.map(compile_one, sorted(uniq.items())))
    good = [h for h, ok in res if ok] + extra
    print('ptx files           %d (%d distinct)' % (len(srcs), len(uniq)))
    print('cubins given        %d' % len(extra))
    print('ptxas accepted      %d' % len(good))
    for h, ok in res:
        if not ok:
            print('  rejected: %s' % uniq[h])

    jobs = []
    for h in good:
        for k, (name, data) in enumerate(text_sections(os.path.join(work, 'obj', h + '.o'))):
            p = os.path.join(work, 'raw', '%s.%d.bin' % (h, k))
            if not os.path.exists(p):
                open(p, 'wb').write(data)
            jobs.append(p)

    def dis_one(p):
        r = subprocess.run([os.path.join(CUDA, 'nvdisasm'), '-b', 'SM' + ARCH[3:],
                            '-ndf', p], capture_output=True, text=True)
        if r.returncode:
            return p, None
        return p, [(int(m.group(1), 16), m.group(2)) for m in map(RI.match, r.stdout.splitlines()) if m]

    db, total, bad = {}, 0, []
    with ThreadPoolExecutor(JOBS) as ex:
        for p, out in ex.map(dis_one, jobs):
            d = open(p, 'rb').read()
            if out is None or len(out) * 16 != len(d):
                bad.append(p)
                continue
            for i, (a, t) in enumerate(out):
                lo, hi = struct.unpack_from('<QQ', d, i * 16)
                w = lo | (hi << 64)
                total += 1
                e = db.get(w)
                if e is None:
                    db[w] = [t, a, 1]
                else:
                    e[2] += 1
    pickle.dump(db, open(os.path.join(work, 'rawdb.pkl'), 'wb'))
    with open(os.path.join(work, 'rawdb.txt'), 'w') as f:
        for w, (t, a, c) in db.items():
            f.write('%016x %016x %x %d %s\n' % (w >> 64, w & (2**64 - 1), a, c, t))
    print('code sections       %d (%d nvdisasm could not take)' % (len(jobs), len(bad)))
    print('instructions        %d (%d distinct words)' % (total, len(db)))
    mn = set()
    for t, a, c in db.values():
        mn.add(re.sub(r'^@!?U?P[0-7T] ', '', t).split(' ')[0].split('.')[0])
    print('mnemonics           %d' % len(mn))
    print('opcodes             %d' % len(set((w & 0xfff) | (((w >> 91) & 1) << 12) for w in db)))

    print('--- sasstool rt (whole files) ---')
    objs = [os.path.join(work, 'obj', h + '.o') for h in good]
    sys.stdout.flush()
    r1 = subprocess.run([TOOL, 'rt'] + objs)
    print('--- sasstool check (distinct words against nvdisasm text) ---')
    sys.stdout.flush()
    r2 = subprocess.run([TOOL, 'check', os.path.join(work, 'rawdb.txt'), '0'])
    return r1.returncode or r2.returncode


if __name__ == '__main__':
    sys.exit(main())
