"""nvdoracle.py - ask `nvdisasm -b SM120a` what 128-bit words mean.

dis(words) returns, for each word (an int), the text nvdisasm prints or None
when it rejects the word.  nvdisasm fails as a whole on one bad word, so the
words go in small batches that are split on failure.  Answers are cached in a
pickle (SASS_NVD_CACHE, default ./nvd-cache.pkl).

Words of one batch sit at consecutive addresses, so pc-relative operands
print differently from call to call; pass batch=1 and a distinct key to get
every word disassembled at address 0.
"""
import os, pickle, re, struct, subprocess, tempfile
from concurrent.futures import ThreadPoolExecutor

NVD = os.environ.get('NVDISASM', '/usr/local/cuda-13/bin/nvdisasm')
CACHE = os.environ.get('SASS_NVD_CACHE', 'nvd-cache.pkl')
TMP = os.environ.get('SASS_NVD_TMP') or tempfile.gettempdir()
RI = re.compile(r'^\s*/\*([0-9a-f]+)\*/\s+(.*?)\s*;')
_cache = None
_dirty = 0


def _load():
    global _cache
    if _cache is None:
        try:
            _cache = pickle.load(open(CACHE, 'rb'))
        except Exception:
            _cache = {}
    return _cache


def save():
    global _dirty
    if _cache is not None and _dirty:
        pickle.dump(_cache, open(CACHE + '.tmp', 'wb'))
        os.replace(CACHE + '.tmp', CACHE)
        _dirty = 0


def _run(words, arch):
    fd, p = tempfile.mkstemp(dir=TMP, suffix='.bin')
    with os.fdopen(fd, 'wb') as f:
        for w in words:
            f.write(struct.pack('<QQ', w & (2**64 - 1), w >> 64))
    r = subprocess.run([NVD, '-b', arch, '-ndf', p], capture_output=True, text=True)
    os.unlink(p)
    if r.returncode != 0:
        return None
    out = []
    for l in r.stdout.splitlines():
        m = RI.match(l)
        if m:
            out.append(m.group(2))
    if len(out) != len(words):
        return None
    return out


def _solve(words, arch, res, base):
    if not words:
        return
    r = _run(words, arch)
    if r is not None:
        for i, t in enumerate(r):
            res[base + i] = t
        return
    if len(words) == 1:
        res[base] = None
        return
    h = len(words) // 2
    _solve(words[:h], arch, res, base)
    _solve(words[h:], arch, res, base + h)


ARCH = os.environ.get('SASS_NVD_ARCH', 'SM120a')


def dis(words, batch=16, arch=ARCH, key='', threads=28):
    global _dirty
    c = _load()
    if key == '@16':
        # the caller wants words[1] at address 16
        k = (key, words[1])
        if k not in c:
            r = _run(words, arch)
            c[k] = r[1] if r else None
            _dirty += 1
        return [None, c[k]]
    todo = [w for w in dict.fromkeys(words) if (key, w) not in c]
    if todo:
        res = [None] * len(todo)
        chunks = [(todo[i:i + batch], i) for i in range(0, len(todo), batch)]
        with ThreadPoolExecutor(threads) as ex:
            list(ex.map(lambda a: _solve(a[0], arch, res, a[1]), chunks))
        for w, t in zip(todo, res):
            c[(key, w)] = t
        _dirty += len(todo)
        if _dirty > 20000:
            save()
    return [c[(key, w)] for w in words]
