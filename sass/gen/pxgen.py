#!/usr/bin/env python3
"""pxgen.py - a random PTX case for pxdiff.sh / pxreduce (the case format of sass/pxreduce.c).

    pxgen.py OUTDIR SEED [NOPS]

One kernel k(out, in): each thread loads 4 words of in, runs NOPS (default 40) operations drawn from integer and
correctly rounded float ones over a pool of 8 registers (shifts by any amount, mul.hi, min / max,
selp on comparisons, prmt, cvt, f32 add / mul / fma / min / max / abs / neg), with a loop and a guarded block
now and then (64-bit products and pairs, warp shuffles outside the guarded blocks, and a round trip of the registers
through shared memory to another thread, in some), and stores the 8 registers to out. Every operation is exact in PTX's semantics, so the model is exact:
any word that differs between our SASS and ptxas's is a bug of one of them. 2 blocks of 64 threads.
"""
import os, random, sys

INT2 = ['add.s32', 'sub.s32', 'mul.lo.s32', 'mul.hi.s32', 'mul.hi.u32', 'and.b32', 'or.b32', 'xor.b32',
        'min.s32', 'max.s32', 'min.u32', 'max.u32', 'shl.b32', 'shr.u32', 'shr.s32', 'rem.u32', 'div.u32']
INT1 = ['not.b32', 'neg.s32', 'popc.b32', 'clz.b32', 'brev.b32', 'abs.s32']
FLT2 = ['add.rn.f32', 'sub.rn.f32', 'mul.rn.f32', 'min.f32', 'max.f32']
FLT1 = ['abs.f32', 'neg.f32']
CMP = ['lt.s32', 'le.u32', 'eq.b32', 'ne.b32', 'gt.s32', 'ge.u32']


def gen(rnd, nops):
    wide, warp, shared = rnd.random() < 0.6, rnd.random() < 0.6, rnd.random() < 0.4
    b = []
    e = b.append
    R = lambda: '%%r%d' % rnd.randrange(8)
    F = lambda: '%%f%d' % rnd.randrange(8)

    def imm():
        return str(rnd.choice([0, 1, 2, 7, 31, 32, 33, 63, 255, -1, -32, 0x7fffffff, -0x80000000,
                               rnd.randrange(-2 ** 31, 2 ** 31)]))

    def small():
        return str(rnd.choice([0, 1, 7, 8, 16, 24, 31, 32, 40, rnd.randrange(256)]))

    st = {'div': 0}  # (in a block some threads skip: no shuffle there, it would be divergent)

    def op():
        k = rnd.random()
        if k < 0.45:
            o = rnd.choice(INT2)
            src = imm() if rnd.random() < 0.35 else R()
            if o in ('rem.u32', 'div.u32'):
                e('\tor.b32 %%r9, %s, 1;' % R())  # (never by 0)
                src = '%r9'
            e('\t%s %s, %s, %s;' % (o, R(), R(), src))
        elif k < 0.55:
            e('\t%s %s, %s;' % (rnd.choice(INT1), R(), R()))
        elif k < 0.72:
            e('\tprmt.b32 %s, %s, %s, %s;' % (R(), R(), R(), rnd.choice([R(), imm()])))
        elif k < 0.80:
            e('\tsetp.%s %%p1, %s, %s;' % (rnd.choice(CMP), R(), rnd.choice([R(), imm()])))
            e('\tselp.b32 %s, %s, %s, %%p1;' % (R(), R(), rnd.choice([R(), imm()])))
        elif k < 0.90:
            if rnd.random() < 0.7:
                e('\t%s %s, %s, %s;' % (rnd.choice(FLT2), F(), F(), F()))
            else:
                e('\t%s %s, %s;' % (rnd.choice(FLT1), F(), F()))
        elif k < 0.94:
            e('\tfma.rn.f32 %s, %s, %s, %s;' % (F(), F(), F(), F()))
        elif k < 0.955:
            e('\tcvt.%s.f32 %s, %s;' % (rnd.choice(['rzi.s32', 'rni.s32', 'rzi.u32']), R(), F()))
        elif k < 0.975 and wide:
            # 64-bit: a wide product or a pair, an op, the halves back
            a, b = R(), R()
            e('\t%s %%rd8, %s, %s;' % (rnd.choice(['mul.wide.s32', 'mul.wide.u32']), a, b) if rnd.random() < 0.5 else
              '\tcvt.u64.u32 %%rd8, %s;\n\tcvt.u64.u32 %%rd7, %s;\n\tshl.b64 %%rd7, %%rd7, 32;\n\tor.b64 %%rd8, %%rd8, %%rd7;' % (a, b))
            o = rnd.choice(['add.s64 %rd8, %rd8, %rd9', 'sub.s64 %rd8, %rd9, %rd8', 'shl.b64 %rd8, %rd8, ' + str(rnd.randrange(64)),
                            'shr.s64 %rd8, %rd8, ' + str(rnd.randrange(64)), 'shr.u64 %rd8, %rd8, %r' + str(rnd.randrange(8)),
                            'xor.b64 %rd8, %rd8, %rd9', 'mul.lo.s64 %rd8, %rd8, %rd9', 'min.s64 %rd8, %rd8, %rd9',
                            'max.u64 %rd8, %rd8, %rd9'])
            e('\t%s;' % o)
            e('\tmov.b64 %%rd9, %%rd8;\n\tcvt.u32.u64 %s, %%rd8;\n\tshr.u64 %%rd7, %%rd8, 32;\n\tcvt.u32.u64 %s, %%rd7;' % (R(), R()))
        elif k < 0.99 and warp and not st['div']:
            e('\tshfl.sync.%s.b32 %s, %s, %s, %s, -1;' % (rnd.choice(['bfly', 'idx', 'up', 'down']), R(), R(),
                                                         rnd.choice([str(rnd.randrange(32)), R()]),
                                                         rnd.choice(['31', '0', '7711', '0x1f'])))
        else:
            e('\tcvt.rn.f32.%s %s, %s;' % (rnd.choice(['s32', 'u32']), F(), R()))
        if rnd.random() < 0.15:
            e('\tmov.b32 %s, %s;' % (F(), R()))
        if rnd.random() < 0.15:
            e('\tmov.b32 %s, %s;' % (R(), F()))

    head = []
    h = head.append
    h('\tmov.u32 %r10, %tid.x;\n\tmov.u32 %r11, %ctaid.x;\n\tmov.u32 %r12, %ntid.x;\n\tmul.lo.s32 %r11, %r11, %r12;\n\tadd.s32 %r10, %r11, %r10;')
    h('\tld.param.u64 %rd1, [k_param_0];\n\tld.param.u64 %rd2, [k_param_1];')
    h('\tcvta.to.global.u64 %rd1, %rd1;\n\tcvta.to.global.u64 %rd2, %rd2;')
    h('\tmul.wide.u32 %rd3, %r10, 16;\n\tadd.s64 %rd4, %rd2, %rd3;')
    h('\tld.global.v4.u32 {%r0, %r1, %r2, %r3}, [%rd4];')
    h('\tld.global.v4.f32 {%f0, %f1, %f2, %f3}, [%rd4];')
    h('\tmov.b64 %rd9, %rd4;')
    h('\tadd.s32 %r4, %r0, %r10;\n\txor.b32 %r5, %r1, %r10;\n\tmov.u32 %r6, %r10;\n\tmov.u32 %r7, 12345;')
    h('\tcvt.rn.f32.s32 %f4, %r10;\n\tmov.f32 %f5, 0f3F800000;\n\tmov.f32 %f6, 0fC0490FDB;\n\tmov.f32 %f7, 0f7F7FFFFF;')
    n, i = nops, 0
    while i < n:
        c = rnd.random()
        if c < 0.06 and n - i > 6:  # a loop of a few rounds
            m = rnd.randrange(2, 6)
            e('\tmov.u32 %%r13, %d;\n$L_l%d:' % (rnd.randrange(1, 5), i))
            for _ in range(m):
                op()
            e('\tsub.s32 %%r13, %%r13, 1;\n\tsetp.ne.s32 %%p2, %%r13, 0;\n\t@%%p2 bra $L_l%d;' % i)
            i += m
        elif c < 0.12 and n - i > 4:  # a block some threads skip
            m = rnd.randrange(1, 4)
            e('\tsetp.%s %%p3, %s, %s;\n\t@%%p3 bra $L_s%d;' % (rnd.choice(CMP), R(), imm(), i))
            st['div'] = 1
            for _ in range(m):
                op()
            st['div'] = 0
            e('$L_s%d:' % i)
            i += m
        else:
            op()
            i += 1
    if shared:  # every register through shared memory, read back by another thread after a barrier
        e('\tmov.u32 %r13, sm;\n\tmov.u32 %r12, %tid.x;\n\tshl.b32 %r11, %r12, 5;\n\tadd.s32 %r11, %r13, %r11;')
        e('\tst.shared.v4.u32 [%r11], {%r0, %r1, %r2, %r3};\n\tst.shared.v4.u32 [%r11+16], {%r4, %r5, %r6, %r7};')
        e('\tbar.sync 0;\n\txor.b32 %%r12, %%r12, %d;\n\tshl.b32 %%r11, %%r12, 5;\n\tadd.s32 %%r11, %%r13, %%r11;' % rnd.randrange(1, 64))
        e('\tld.shared.v4.u32 {%r0, %r1, %r2, %r3}, [%r11];\n\tld.shared.v2.u32 {%r4, %r5}, [%r11+16];')
    tail = ['\tmul.wide.u32 %rd5, %r10, 64;\n\tadd.s64 %rd6, %rd1, %rd5;',
            '\tst.global.v4.u32 [%rd6], {%r0, %r1, %r2, %r3};',
            '\tst.global.v4.u32 [%rd6+16], {%r4, %r5, %r6, %r7};',
            '\tst.global.v4.f32 [%rd6+32], {%f0, %f1, %f2, %f3};',
            '\tst.global.v4.f32 [%rd6+48], {%f4, %f5, %f6, %f7};', '\tret;']
    return ('.version 8.8\n.target sm_120a\n.address_size 64\n\n' + ('.shared .align 16 .b8 sm[2048];\n\n' if shared else '') +
            '.visible .entry k(\n\t.param .u64 k_param_0,\n'
            '\t.param .u64 k_param_1\n)\n{\n\t.reg .pred %p<4>;\n\t.reg .b32 %r<14>;\n\t.reg .f32 %f<8>;\n'
            '\t.reg .b64 %rd<10>;\n\n' + '\n'.join(head + b + tail) + '\n}\n')


def main():
    out, seed = sys.argv[1], int(sys.argv[2])
    nops = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    rnd = random.Random(seed)
    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, 'k.ptx'), 'w').write(gen(rnd, nops))
    open(os.path.join(out, 'case.txt'), 'w').write(
        'entry k\ngrid 2 1 1\nblock 64 1 1\nsmem 0\nseed %d\nmodel exact\nbuf 0 8192 zero\nbuf 1 2048 seed\nout 0\n'
        'predicate pxdiff.sh\n' % seed)


if __name__ == '__main__':
    main()
