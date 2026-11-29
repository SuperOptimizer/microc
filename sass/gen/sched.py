#!/usr/bin/env python3
"""sched.py - what ptxas does with the scheduling fields, measured on a corpus.

    sched.py WORK            (WORK as built by corpus.py: raw/*.bin, rawdb.pkl)

Prints
  * the values of the stall / yield / batch fields that occur
  * per mnemonic, how often the write and read barriers are used
  * for register dependencies inside straight-line code, the smallest sum of
    stall counts ptxas ever left between a producer and its first consumer,
    per (producer mnemonic, consumer mnemonic) - an upper bound on the
    latency ptxas assumes for the pair, tight where the count is large

Operand roles come from the text: the first register operand is taken as the
destination, the others as sources (stores and branches have no destination).
That is a heuristic; pairs it gets wrong show up as outliers with count 1.
"""
import glob, os, pickle, re, struct, sys, collections

NODEST = ('ST', 'STG', 'STL', 'STS', 'BRA', 'BRX', 'CALL', 'RET', 'EXIT', 'BSSY', 'BSYNC', 'NOP', 'BAR',
          'WARPSYNC', 'REDG', 'DEPBAR', 'LDGDEPBAR', 'BPT', 'ENDCOLLECTIVE', 'BMOV', 'ATOMS', 'STSM',
          'LDGSTS', 'R2UR', 'REDUX', 'ISETP', 'FSETP', 'DSETP', 'UISETP', 'PLOP3', 'UPLOP3', 'VOTEU',
          'VOTE', 'FCHK', 'UFSETP', 'HSETP2', 'YIELD', 'KILL')
CTRL = ('BRA', 'BRX', 'CALL', 'RET', 'EXIT', 'BSSY', 'BSYNC', 'WARPSYNC', 'BPT', 'JMP', 'BREAK', 'ENDCOLLECTIVE')
PDEST = ('ISETP', 'FSETP', 'DSETP', 'PLOP3', 'FCHK', 'HSETP2', 'VOTE')
PRED = re.compile(r'(?<![A-Za-z0-9_])(P[0-6])(?![A-Za-z0-9_])')
REG = re.compile(r'(?<![A-Za-z0-9_])(R\d+)(?![A-Za-z0-9_])')


def main():
    work = sys.argv[1]
    db = pickle.load(open(os.path.join(work, 'rawdb.pkl'), 'rb'))
    info = {}

    def get(w):
        e = info.get(w)
        if e is None:
            t = db[w][0]
            guard = t.startswith('@')
            body = re.sub(r'^@!?U?P[0-7T] ', '', t)
            mn = body.split(' ')[0]
            base = mn.split('.')[0]
            ops = body[len(mn):]
            regs = REG.findall(ops)
            wide = '.64' in mn or 'WIDE' in mn or base in ('DADD', 'DMUL', 'DFMA', 'F2F')
            # the destination: the first operand that is not a predicate
            toks = [x.strip() for x in ops.split(',')]
            while toks and re.fullmatch(r'!?U?P[0-7T]', toks[0]):
                toks.pop(0)
            if base in NODEST or not toks or not re.fullmatch(r'R\d+', toks[0]):
                dst, src = None, regs
            else:
                dst, src = toks[0], regs[1:]
            tgt = None
            if base in CTRL:
                m = re.search(r'0x([0-9a-f]+)$', body)
                if m:
                    tgt = int(m.group(1), 16)
            e = info[w] = (base, dst, tuple(src), wide, tgt, base in CTRL, guard)
        return e

    usched = collections.Counter()
    batch = collections.Counter()
    pm = collections.Counter()
    wb = collections.defaultdict(collections.Counter)
    rb = collections.defaultdict(collections.Counter)
    wait_n = collections.Counter()
    dist = {}
    yield_after = collections.Counter()
    nins = 0
    pdist = {}
    sb_ok = sb_viol = 0
    sb_ex = []
    show = os.environ.get('SCHED_SHOW', '').split(',') if os.environ.get('SCHED_SHOW') else None
    shown = 0
    for p in sorted(glob.glob(os.path.join(work, 'raw', '*.bin'))):
        d = open(p, 'rb').read()
        n = len(d) // 16
        ws = [None] * n
        targets = set()
        for i in range(n):
            lo, hi = struct.unpack_from('<QQ', d, i * 16)
            ws[i] = lo | (hi << 64)
            t = get(ws[i])[4]
            if t is not None:
                targets.add(t // 16)
        last = {}      # reg -> (index, cumulative stall at its issue, producer mnemonic)
        plast = {}     # predicate -> (cumulative stall, producer mnemonic)
        pend = {}      # reg -> barrier its pending write holds
        cum = 0
        for i in range(n):
            w = ws[i]
            base, dst, src, wide, tgt, ctrl, guard = get(w)
            us = (w >> 105) & 0x1f
            ex = (w >> 122) & 7
            nins += 1
            usched[us] += 1
            if us < 16:
                batch[ex] += 1
            pm[(w >> 102) & 3] += 1
            wbar = (w >> 110) & 7
            rbar = (w >> 113) & 7
            wb[base][wbar != 7] += 1
            rb[base][rbar != 7] += 1
            wait_n[bin((w >> 116) & 63).count('1')] += 1
            if i in targets:
                last = {}
                plast = {}
                pend = {}
            # --- scoreboard discipline: a result written behind barrier k must
            # not be read before some instruction has waited on k
            wmask = (w >> 116) & 63
            for k in range(6):
                if (wmask >> k) & 1:
                    for r in [r for r, kk in pend.items() if kk == k]:
                        del pend[r]
            for r in src:
                if r in pend:
                    sb_viol += 1
                    if sb_viol <= 3:
                        sb_ex.append('%s %05x %s' % (os.path.basename(p), i * 16, db[w][0]))
                    del pend[r]
                else:
                    sb_ok += 1
            # --- predicates: producer -> guard or operand use
            t_ = db[w][0]
            for pr_ in set(PRED.findall(t_ if base not in PDEST else t_.split(',', 1)[1] if ',' in t_ else '')):
                e = plast.get(pr_)
                if e is not None:
                    k = (e[1], 'guard' if t_.startswith('@' + pr_) or t_.startswith('@!' + pr_) else base)
                    dlt = cum - e[0]
                    x = pdist.get(k)
                    if x is None:
                        pdist[k] = [dlt, 1, 1]
                    else:
                        x[2] += 1
                        if dlt < x[0]:
                            x[0], x[1] = dlt, 1
                        elif dlt == x[0]:
                            x[1] += 1
                    del plast[pr_]
            if base in PDEST:
                m_ = re.match(r'(?:@!?U?P[0-7T] )?\S+ (P[0-6])', t_)
                if m_:
                    plast[m_.group(1)] = (cum, base)
            for r in src:
                e = last.get(r)
                if e is not None and e[3]:
                    k = (e[2], base)
                    dlt = cum - e[1]
                    if show and k == (show[0], show[1]) and dlt <= int(show[2]) and shown < 4:
                        shown += 1
                        print('--- %s' % os.path.basename(p))
                        for j in range(max(0, e[0] - 1), i + 1):
                            wj = ws[j]
                            print('  %05x us=%2d wb=%d rb=%d wait=%02x  %s' % (
                                j * 16, (wj >> 105) & 31, (wj >> 110) & 7, (wj >> 113) & 7, (wj >> 116) & 63, db[wj][0]))
                    x = dist.get(k)
                    if x is None:
                        dist[k] = [dlt, 1, 1]
                    else:
                        x[2] += 1
                        if dlt < x[0]:
                            x[0], x[1] = dlt, 1
                        elif dlt == x[0]:
                            x[1] += 1
                    # only the first consumer is the binding one
                    last[r] = (e[0], e[1], e[2], False)
            if dst is not None and dst != 'RZ':
                pend.pop(dst, None)
                if wbar != 7:
                    pend[dst] = wbar
                # a write behind a barrier is released by the scoreboard, not by stall
                last[dst] = (i, cum, base, wbar == 7)
                if wide:
                    m = int(dst[1:])
                    last['R%d' % (m + 1)] = (i, cum, base, False)
            cum += us & 15
            if ctrl:
                last = {}
                plast = {}
                pend = {}
    print('instructions %d' % nins)
    print('\nusched_info (bits 105..109): value count   [0 = drain, 1..15 = stall n + yield, 17..27 = stall n-16, no yield]')
    for k in sorted(usched):
        print('  %2d %d' % (k, usched[k]))
    print('\nbits 122..124 when yielding (batch): ' + ' '.join('%d:%d' % kv for kv in sorted(batch.items())))
    print('pm_pred (bits 102..103): ' + ' '.join('%d:%d' % kv for kv in sorted(pm.items())))
    print('wait mask population: ' + ' '.join('%d:%d' % kv for kv in sorted(wait_n.items())))
    print('\nwrite barrier used, by mnemonic (used/total):')
    print('  ' + ' '.join('%s:%d/%d' % (m, c[True], c[True] + c[False]) for m, c in sorted(wb.items()) if c[True]))
    print('  never: ' + ' '.join(m for m, c in sorted(wb.items()) if not c[True]))
    print('\nread barrier used, by mnemonic (used/total):')
    print('  ' + ' '.join('%s:%d/%d' % (m, c[True], c[True] + c[False]) for m, c in sorted(rb.items()) if c[True]))
    print('\nsmallest stall sum producer -> first consumer (no write barrier), pairs seen >= 200 times:')
    prods = collections.defaultdict(list)
    for (a, b), (mn, cnt, tot) in dist.items():
        if tot >= 200:
            prods[a].append((b, mn, cnt, tot))
    for a in sorted(prods):
        print('  %-8s ' % a + ' '.join('%s=%d(%d/%d)' % x for x in sorted(prods[a])))


    print('\nsmallest stall sum, predicate producer -> first use (pairs seen >= 100 times):')
    pp = collections.defaultdict(list)
    for (a, b), (mn, cnt, tot) in pdist.items():
        if tot >= 100:
            pp[a].append((b, mn, cnt, tot))
    for a in sorted(pp):
        print('  %-8s ' % a + ' '.join('%s=%d(%d/%d)' % x for x in sorted(pp[a])))
    print('\nscoreboard discipline: register reads with no pending barrier write %d, reads of a register whose'
          '\n  producer holds a barrier nobody waited on since: %d' % (sb_ok, sb_viol))
    for x in sb_ex:
        print('  e.g. ' + x)


if __name__ == '__main__':
    main()
