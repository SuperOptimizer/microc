/* zstd, unzstd, zstdcat: the Zstandard format (RFC 8878). The way back takes every frame there can be: all block and
   literal kinds, Huffman and FSE tables of all four modes, repeated offsets, skippable frames, several frames in a
   row, the checksum; windows up to 128 MB (as the reference tool without --long), and no dictionaries. The way there
   is a small compressor of our own: matches found through hash chains, literals in Huffman codes, the sequences in
   the format's predefined FSE tables; what it writes any Zstandard reader takes. Memory is the window, both ways. */
#include "zio.h"

#define BLOCKMAX (1 << 17)
#define ZSTD_MAGIC 0xfd2fb528ul

static int highbit(zu32 v)
{
    int n = 0;
    while (v >>= 1)
        n++;
    return n;
}

static zu64 le64(const zu8 *p)
{
    zu64 v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

/* ---- what both ways share: the codes of lengths, the predefined tables, the repeated offsets */

static const zu32 ll_base[36] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40,
                                  48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536 };
static const zu8 ll_bits[36] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3,
                                 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
static const zu32 ml_base[53] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29,
                                  30, 31, 32, 33, 34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051,
                                  4099, 8195, 16387, 32771, 65539 };
static const zu8 ml_bits[53] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
static const short ll_default[36] = { 4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1,
                                      -1, -1, -1, -1 };
static const short ml_default[53] = { 1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                      1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1 };
static const short of_default[29] = { 1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1 };

/* The offset a sequence means, from the value it carries (1..3: one of the last three, otherwise the offset + 3) and
   whether literals come before the match; the last three are brought up to date. 0: not a valid sequence. */
static zu32 rep_offset(zu32 *rep, zu32 value, int has_literals)
{
    zu32 off;
    if (value > 3) {
        off = value - 3;
        rep[2] = rep[1];
        rep[1] = rep[0];
        rep[0] = off;
        return off;
    }
    value -= 1;
    if (!has_literals)
        value++;
    if (value == 0)
        return rep[0];
    off = value < 3 ? rep[value] : rep[0] - 1;
    if (off == 0)
        return 0;
    if (value > 1)
        rep[2] = rep[1];
    rep[1] = rep[0];
    rep[0] = off;
    return off;
}

/* Where the symbols of an FSE table lie, from their normalised counts (-1: "less than one", a place at the top).
   This is the one layout both the decoding and the encoding table are made from. */
static int fse_spread(const short *norm, int nsym, int al, zu8 *spread)
{
    int size = 1 << al, high = size, step = (size >> 1) + (size >> 3) + 3, pos = 0, s, i;
    for (s = 0; s < nsym; s++)
        if (norm[s] == -1)
            spread[--high] = (zu8)s;
    for (s = 0; s < nsym; s++)
        for (i = 0; i < norm[s]; i++) {
            spread[pos] = (zu8)s;
            do
                pos = (pos + step) & (size - 1);
            while (pos >= high);
        }
    return pos == 0;
}

/* ---- the way back */

typedef struct Fse { /* a decoding table: by state, the symbol, the bits to read, and where the next state starts */
    int al;
    zu8 sym[512], nbits[512];
    unsigned short base[512];
} Fse;

typedef struct Dec {
    ZIn *in;
    ZWin w;
    zu8 *blk;               /* a block as it is in the file, with room to read 8 bytes at a time past both ends */
    zu8 *lit;               /* its literals */
    unsigned short huf[2048]; /* by the next hbits bits: symbol | bits << 8 */
    int hbits, have_huf;
    Fse ll, of, ml;
    int have_ll, have_of, have_ml;
    zu32 rep[3];
    zu64 window;
} Dec;

static void bad(void) { zfail("bad compressed data"); }

/* bits read forwards, the least significant first (table descriptions) */
typedef struct Fwd {
    const zu8 *p, *end;
    zu64 acc;
    int cnt;
} Fwd;

static zu32 fwd_bits(Fwd *f, int n)
{
    zu32 v;
    while (f->cnt < n) {
        if (f->p >= f->end)
            bad();
        f->acc |= (zu64)*f->p++ << f->cnt;
        f->cnt += 8;
    }
    v = (zu32)(f->acc & ((1ul << n) - 1));
    f->acc >>= n;
    f->cnt -= n;
    return v;
}

/* bits read backwards from the end of a piece, as FSE and Huffman streams are written: pos is how many are left */
typedef struct Back {
    const zu8 *p;
    long pos;
} Back;

static void back_init(Back *b, const zu8 *p, size_t n)
{
    if (!n || !p[n - 1])
        bad();
    b->p = p;
    b->pos = (long)n * 8 - (8 - highbit(p[n - 1]));
}

/* the next n (<= 32) bits; past the beginning they are zeros, and pos goes below 0 */
static zu32 back_bits(Back *b, int n)
{
    zu64 v;
    if (!n)
        return 0;
    b->pos -= n;
    if (b->pos < 0) {
        if (b->pos <= -n)
            return 0;
        v = le64(b->p) << -b->pos;
    } else
        v = le64(b->p + (b->pos >> 3)) >> (b->pos & 7);
    return (zu32)(v & ((1ul << n) - 1));
}

/* a table description: the normalised counts; the reader is left on the byte after it */
static int fse_counts(Fwd *f, short *norm, int maxsym, int maxal, int *alp)
{
    int al = (int)fwd_bits(f, 4) + 5, remaining, sym = 0;
    if (al > maxal)
        bad();
    remaining = 1 << al;
    while (remaining > 0 && sym <= maxsym) {
        int bits = highbit((zu32)remaining + 1) + 1, val = (int)fwd_bits(f, bits), lower = (1 << (bits - 1)) - 1;
        int threshold = (1 << bits) - 1 - (remaining + 1), proba;
        if ((val & lower) < threshold) {
            f->acc = f->acc << 1 | (zu64)(val >> (bits - 1)); /* the top bit was not part of it: put it back */
            f->cnt++;
            val &= lower;
        } else if (val > lower)
            val -= threshold;
        proba = val - 1;
        remaining -= proba < 0 ? -proba : proba;
        norm[sym++] = (short)proba;
        if (proba == 0) {
            int rep = (int)fwd_bits(f, 2);
            for (;;) {
                int i;
                for (i = 0; i < rep && sym <= maxsym; i++)
                    norm[sym++] = 0;
                if (rep != 3)
                    break;
                rep = (int)fwd_bits(f, 2);
            }
        }
    }
    if (remaining != 0 || sym > maxsym + 1)
        bad();
    f->p -= f->cnt / 8; /* (a byte looked into for a bit that was then put back) */
    f->acc = 0; /* the rest of the byte is padding */
    f->cnt = 0;
    *alp = al;
    return sym;
}

static void fse_build(Fse *t, const short *norm, int nsym, int al)
{
    zu8 spread[512];
    unsigned short next[256];
    int size = 1 << al, s, i;
    if (!fse_spread(norm, nsym, al, spread))
        bad();
    for (s = 0; s < nsym; s++)
        next[s] = (unsigned short)(norm[s] == -1 ? 1 : norm[s]);
    t->al = al;
    for (i = 0; i < size; i++) {
        unsigned n = next[spread[i]]++;
        int nb = al - highbit(n);
        t->sym[i] = spread[i];
        t->nbits[i] = (zu8)nb;
        t->base[i] = (unsigned short)((n << nb) - (unsigned)size);
    }
}

static void fse_rle(Fse *t, int sym)
{
    t->al = 0;
    t->sym[0] = (zu8)sym;
    t->nbits[0] = 0;
    t->base[0] = 0;
}

/* the Huffman table of the literals, from its description at p (n bytes at most); how many bytes that was */
static size_t huf_read(Dec *d, const zu8 *p, size_t n)
{
    zu8 w[256];
    int nw = 0, i, hb, maxbits, last;
    zu32 total = 0, rank[13], pos;
    size_t used;
    if (!n)
        bad();
    hb = p[0];
    if (hb >= 128) { /* the weights as they are, four bits each */
        nw = hb - 127;
        used = 1 + (size_t)(nw + 1) / 2;
        if (used > n)
            bad();
        for (i = 0; i < nw; i++)
            w[i] = (zu8)(i & 1 ? p[1 + i / 2] & 15 : p[1 + i / 2] >> 4);
    } else { /* FSE-coded, two states taking turns */
        Fwd f;
        Fse t;
        Back b;
        short norm[256];
        int al, nsym;
        zu32 s1, s2;
        used = 1 + (size_t)hb;
        if (used > n || hb < 2)
            bad();
        f.p = p + 1;
        f.end = p + 1 + hb;
        f.acc = 0;
        f.cnt = 0;
        nsym = fse_counts(&f, norm, 255, 6, &al);
        fse_build(&t, norm, nsym, al);
        back_init(&b, f.p, (size_t)(f.end - f.p));
        s1 = back_bits(&b, al);
        s2 = back_bits(&b, al);
        if (b.pos < 0)
            bad();
        for (;;) {
            if (nw >= 254)
                bad();
            w[nw++] = t.sym[s1];
            s1 = t.base[s1] + back_bits(&b, t.nbits[s1]);
            if (b.pos < 0) {
                w[nw++] = t.sym[s2];
                break;
            }
            w[nw++] = t.sym[s2];
            s2 = t.base[s2] + back_bits(&b, t.nbits[s2]);
            if (b.pos < 0) {
                w[nw++] = t.sym[s1];
                break;
            }
        }
    }
    /* the last weight is what completes the sum to a power of two */
    for (i = 0; i < nw; i++) {
        if (w[i] > 11)
            bad();
        if (w[i])
            total += 1u << (w[i] - 1);
    }
    if (!total)
        bad();
    maxbits = highbit(total) + 1;
    if (maxbits > 11)
        bad();
    last = (int)((1u << maxbits) - total);
    if (last & (last - 1))
        bad();
    w[nw++] = (zu8)(highbit((zu32)last) + 1);
    /* the codes: the symbols of weight 1 first, each weight in the order of the symbols */
    memset(rank, 0, sizeof rank);
    for (i = 0; i < nw; i++)
        rank[w[i]]++;
    pos = 0;
    for (i = 1; i <= maxbits; i++) {
        zu32 c = rank[i];
        rank[i] = pos;
        pos += c << (i - 1);
    }
    for (i = 0; i < nw; i++)
        if (w[i]) {
            zu32 k, len = 1u << (w[i] - 1);
            for (k = 0; k < len; k++)
                d->huf[rank[w[i]] + k] = (unsigned short)(i | (maxbits + 1 - w[i]) << 8);
            rank[w[i]] += len;
        }
    d->hbits = maxbits;
    d->have_huf = 1;
    return used;
}

static void huf_stream(Dec *d, const zu8 *p, size_t n, zu8 *out, size_t count)
{
    Back b;
    int hb = d->hbits;
    size_t i;
    back_init(&b, p, n);
    for (i = 0; i < count; i++) {
        /* a look at the next hb bits (zeros past the beginning), of which the code takes some */
        zu64 v;
        unsigned e;
        long at = b.pos - hb;
        if (at >= 0)
            v = le64(b.p + (at >> 3)) >> (at & 7);
        else if (at > -64)
            v = le64(b.p) << -at;
        else
            v = 0;
        e = d->huf[v & ((1ul << hb) - 1)];
        out[i] = (zu8)e;
        b.pos -= (long)(e >> 8);
    }
    if (b.pos != 0)
        bad();
}

/* the literals of a block; how many bytes of the block they took */
static size_t literals(Dec *d, const zu8 *p, size_t n, size_t *nlit)
{
    int type, fmt;
    size_t regen, comp, hdr;
    if (!n)
        bad();
    type = p[0] & 3;
    fmt = p[0] >> 2 & 3;
    if (type < 2) {
        if (fmt == 0 || fmt == 2) {
            hdr = 1;
            regen = p[0] >> 3;
        } else if (fmt == 1) {
            hdr = 2;
            if (n < 2)
                bad();
            regen = (size_t)(p[0] >> 4) + ((size_t)p[1] << 4);
        } else {
            hdr = 3;
            if (n < 3)
                bad();
            regen = (size_t)(p[0] >> 4) + ((size_t)p[1] << 4) + ((size_t)p[2] << 12);
        }
        if (regen > BLOCKMAX)
            bad();
        if (type == 0) {
            if (hdr + regen > n)
                bad();
            memcpy(d->lit, p + hdr, regen);
            *nlit = regen;
            return hdr + regen;
        }
        if (hdr + 1 > n)
            bad();
        memset(d->lit, p[hdr], regen);
        *nlit = regen;
        return hdr + 1;
    }
    {
        zu64 v;
        int streams = fmt == 0 ? 1 : 4, bits = fmt < 2 ? 10 : fmt == 2 ? 14 : 18;
        const zu8 *q, *end;
        hdr = fmt < 2 ? 3 : fmt == 2 ? 4 : 5;
        if (n < hdr)
            bad();
        v = (zu64)p[0] | (zu64)p[1] << 8 | (zu64)p[2] << 16 | (hdr > 3 ? (zu64)p[3] << 24 : 0) | (hdr > 4 ? (zu64)p[4] << 32 : 0);
        regen = (size_t)(v >> 4 & ((1ul << bits) - 1));
        comp = (size_t)(v >> (4 + bits) & ((1ul << bits) - 1));
        if (regen > BLOCKMAX || hdr + comp > n)
            bad();
        q = p + hdr;
        end = q + comp;
        if (type == 2)
            q += huf_read(d, q, comp);
        else if (!d->have_huf)
            bad();
        if (streams == 1)
            huf_stream(d, q, (size_t)(end - q), d->lit, regen);
        else {
            size_t s1, s2, s3, each = (regen + 3) / 4;
            if (end - q < 6)
                bad();
            s1 = q[0] | (size_t)q[1] << 8;
            s2 = q[2] | (size_t)q[3] << 8;
            s3 = q[4] | (size_t)q[5] << 8;
            q += 6;
            if (s1 + s2 + s3 > (size_t)(end - q) || each * 3 > regen)
                bad();
            huf_stream(d, q, s1, d->lit, each);
            huf_stream(d, q + s1, s2, d->lit + each, each);
            huf_stream(d, q + s1 + s2, s3, d->lit + 2 * each, each);
            huf_stream(d, q + s1 + s2 + s3, (size_t)(end - q) - s1 - s2 - s3, d->lit + 3 * each, regen - 3 * each);
        }
        *nlit = regen;
        return hdr + comp;
    }
}

/* one of the three tables of a block's sequences, in the mode its two bits say */
static const zu8 *seq_table(Fse *t, int *have, int mode, const zu8 *p, const zu8 *end, const short *def, int ndef, int defal,
                            int maxsym, int maxal)
{
    if (mode == 0)
        fse_build(t, def, ndef, defal);
    else if (mode == 1) {
        if (p >= end || *p > maxsym)
            bad();
        fse_rle(t, *p++);
    } else if (mode == 2) {
        Fwd f;
        short norm[64];
        int al, nsym;
        f.p = p;
        f.end = end;
        f.acc = 0;
        f.cnt = 0;
        nsym = fse_counts(&f, norm, maxsym, maxal, &al);
        fse_build(t, norm, nsym, al);
        p = f.p;
    } else if (!*have)
        bad();
    *have = 1;
    return p;
}

static void block(Dec *d, const zu8 *p, size_t n)
{
    size_t nlit, used = literals(d, p, n, &nlit), lpos = 0, made = 0;
    const zu8 *q = p + used, *end = p + n;
    zu32 nseq, i;
    if (q >= end)
        bad();
    nseq = *q++;
    if (nseq >= 128) {
        if (nseq == 255) {
            if (end - q < 2)
                bad();
            nseq = (zu32)q[0] + ((zu32)q[1] << 8) + 0x7f00;
            q += 2;
        } else {
            if (q >= end)
                bad();
            nseq = ((nseq - 128) << 8) + *q++;
        }
    }
    if (nseq) {
        Back b;
        zu32 sl, so, sm;
        int modes;
        if (q >= end)
            bad();
        modes = *q++;
        if (modes & 3)
            bad();
        q = seq_table(&d->ll, &d->have_ll, modes >> 6, q, end, ll_default, 36, 6, 35, 9);
        q = seq_table(&d->of, &d->have_of, modes >> 4 & 3, q, end, of_default, 29, 5, 31, 8);
        q = seq_table(&d->ml, &d->have_ml, modes >> 2 & 3, q, end, ml_default, 53, 6, 52, 9);
        if (q >= end)
            bad();
        back_init(&b, q, (size_t)(end - q));
        sl = back_bits(&b, d->ll.al);
        so = back_bits(&b, d->of.al);
        sm = back_bits(&b, d->ml.al);
        for (i = 0; i < nseq; i++) {
            int oc = d->of.sym[so], lc = d->ll.sym[sl], mc = d->ml.sym[sm];
            zu32 value, mlen, llen, off;
            if (oc > 31 || lc > 35 || mc > 52)
                bad();
            value = (1u << oc) + back_bits(&b, oc);
            mlen = ml_base[mc] + back_bits(&b, ml_bits[mc]);
            llen = ll_base[lc] + back_bits(&b, ll_bits[lc]);
            if (i + 1 < nseq) {
                sl = d->ll.base[sl] + back_bits(&b, d->ll.nbits[sl]);
                sm = d->ml.base[sm] + back_bits(&b, d->ml.nbits[sm]);
                so = d->of.base[so] + back_bits(&b, d->of.nbits[so]);
            }
            if (b.pos < 0)
                bad();
            off = rep_offset(d->rep, value, llen != 0);
            if (!off || llen > nlit - lpos || made + llen + mlen > BLOCKMAX)
                bad();
            zw_put(&d->w, d->lit + lpos, llen);
            lpos += llen;
            if ((zu64)off > d->w.total || (zu64)off > d->window || off > d->w.size)
                bad();
            zw_copy(&d->w, off, mlen);
            made += llen + mlen;
        }
        if (b.pos != 0)
            bad();
    } else if (q != end)
        bad();
    if (made + (nlit - lpos) > BLOCKMAX)
        bad();
    zw_put(&d->w, d->lit + lpos, nlit - lpos);
}

static void zst_dec(ZIn *in, ZOut *out)
{
    Dec *d = xmalloc(sizeof *d);
    ZXxh x;
    int frames = 0;
    d->in = in;
    d->blk = (zu8 *)xmalloc(BLOCKMAX + 32) + 16;
    d->lit = xmalloc(BLOCKMAX + 32);
    memset(d->blk - 16, 0, 16);
    out->sum = zxxh_update;
    out->ctx = &x;
    for (;;) {
        zu8 h[14];
        zu32 magic;
        int desc, fcs_bytes, did_bytes, single, last, i;
        zu64 fcs = 0, window, produced;
        size_t got = zi_read(in, h, 4), wsize;
        if (got == 0 && frames)
            break;
        if (got != 4)
            zfail(frames ? "trailing garbage after the compressed data" : "not in zstd format");
        magic = (zu32)h[0] | (zu32)h[1] << 8 | (zu32)h[2] << 16 | (zu32)h[3] << 24;
        if ((magic & 0xfffffff0u) == 0x184d2a50u) { /* a frame to skip */
            zu64 n;
            zi_must(in, h, 4);
            n = (zu64)h[0] | (zu64)h[1] << 8 | (zu64)h[2] << 16 | (zu64)h[3] << 24;
            while (n--)
                zi_need(in);
            frames++;
            continue;
        }
        if (magic != ZSTD_MAGIC)
            zfail(frames ? "trailing garbage after the compressed data" : "not in zstd format");
        desc = zi_need(in);
        single = desc >> 5 & 1;
        if (desc & 8)
            zfail("bad compressed data (a reserved bit is set)");
        fcs_bytes = desc >> 6 == 0 ? single : desc >> 6 == 1 ? 2 : desc >> 6 == 2 ? 4 : 8;
        did_bytes = (desc & 3) == 3 ? 4 : desc & 3;
        window = 0;
        if (!single) {
            int wd = zi_need(in);
            window = 1ul << (10 + (wd >> 3));
            window += (window >> 3) * (zu64)(wd & 7);
        }
        zi_must(in, h, (size_t)did_bytes);
        for (i = 0; i < did_bytes; i++)
            if (h[i])
                zfail("the data was compressed with a dictionary: not supported");
        zi_must(in, h, (size_t)fcs_bytes);
        for (i = fcs_bytes - 1; i >= 0; i--)
            fcs = fcs << 8 | h[i];
        if (fcs_bytes == 2)
            fcs += 256;
        if (single)
            window = fcs;
        if (window > (1ul << 27))
            zfail("the data needs a window of more than 128 MB (made with --long or --ultra): not supported");
        d->window = window;
        wsize = (size_t)window;
        if (fcs_bytes && fcs < window)
            wsize = (size_t)fcs;
        if (wsize < 1024)
            wsize = 1024;
        zo_flush(out);
        zxxh_init(&x);
        produced = out->total;
        zw_init(&d->w, wsize, out);
        d->have_huf = d->have_ll = d->have_of = d->have_ml = 0;
        d->rep[0] = 1;
        d->rep[1] = 4;
        d->rep[2] = 8;
        do {
            zu32 bh, size;
            int type;
            zi_must(in, h, 3);
            bh = (zu32)h[0] | (zu32)h[1] << 8 | (zu32)h[2] << 16;
            last = (int)(bh & 1);
            type = (int)(bh >> 1 & 3);
            size = bh >> 3;
            if (type == 3 || size > BLOCKMAX)
                bad();
            if (type == 1) {
                int c = zi_need(in);
                while (size--)
                    zw_byte(&d->w, c);
            } else {
                zi_must(in, d->blk, size);
                memset(d->blk + size, 0, 16);
                if (type == 0)
                    zw_put(&d->w, d->blk, size);
                else
                    block(d, d->blk, size);
            }
        } while (!last);
        zw_flush(&d->w);
        zw_free(&d->w);
        zo_flush(out);
        if (fcs_bytes && out->total - produced != fcs)
            zfail("length error: the data is damaged");
        if (desc & 4) {
            zu32 want;
            zi_must(in, h, 4);
            want = (zu32)h[0] | (zu32)h[1] << 8 | (zu32)h[2] << 16 | (zu32)h[3] << 24;
            if (want != (zu32)(zxxh_final(&x) & 0xfffffffful))
                zfail("checksum error: the data is damaged");
        }
        frames++;
    }
    out->sum = 0;
    free(d->blk - 16);
    free(d->lit);
    free(d);
}

/* ---- the way there */

typedef struct Bw { /* bits written forwards, the least significant first */
    zu8 *p;
    size_t n, cap;
    zu64 acc;
    int cnt, over;
} Bw;

static void bw_add(Bw *b, zu32 v, int n)
{
    b->acc |= (zu64)(v & (zu32)((1ul << n) - 1)) << b->cnt;
    b->cnt += n;
    while (b->cnt >= 8) {
        if (b->n < b->cap)
            b->p[b->n++] = (zu8)b->acc;
        else
            b->over = 1;
        b->acc >>= 8;
        b->cnt -= 8;
    }
}

/* the mark that says where the bits end, and the padding */
static void bw_close(Bw *b)
{
    bw_add(b, 1, 1);
    if (b->cnt)
        bw_add(b, 0, 8 - b->cnt);
}

typedef struct Fenc { /* an encoding table */
    int al;
    unsigned short state[512];
    int delta_bits[64], delta_state[64];
} Fenc;

static void fenc_build(Fenc *t, const short *norm, int nsym, int al)
{
    zu8 spread[512];
    int cumul[65], size = 1 << al, s, i, total = 0;
    fse_spread(norm, nsym, al, spread);
    cumul[0] = 0;
    for (s = 0; s < nsym; s++)
        cumul[s + 1] = cumul[s] + (norm[s] == -1 ? 1 : norm[s]);
    for (i = 0; i < size; i++)
        t->state[cumul[spread[i]]++] = (unsigned short)(size + i);
    for (s = 0; s < nsym; s++) {
        int c = norm[s] == -1 ? 1 : norm[s];
        if (c == 0)
            t->delta_bits[s] = ((al + 1) << 16) - size;
        else if (c == 1) {
            t->delta_bits[s] = (al << 16) - size;
            t->delta_state[s] = total - 1;
        } else {
            int maxbits = al - highbit((zu32)c - 1);
            t->delta_bits[s] = (maxbits << 16) - (c << maxbits);
            t->delta_state[s] = total - c;
        }
        total += c;
    }
    t->al = al;
}

static zu32 fenc_first(const Fenc *t, int s)
{
    int nb = (t->delta_bits[s] + (1 << 15)) >> 16, v = (nb << 16) - t->delta_bits[s];
    return t->state[(v >> nb) + t->delta_state[s]];
}

static zu32 fenc_put(const Fenc *t, Bw *b, zu32 state, int s)
{
    int nb = (int)((state + (zu32)t->delta_bits[s]) >> 16);
    bw_add(b, state, nb);
    return t->state[(state >> nb) + (zu32)t->delta_state[s]];
}

typedef struct Seq {
    zu32 ll, ml, value; /* literals before the match, its length, and the offset as the format carries it */
} Seq;

typedef struct Enc {
    zu8 *buf;       /* the window, and behind it what is being compressed */
    int *head, *prev;
    size_t wsize, hsize;
    int depth, wlog;
    Seq *seq;
    zu8 *lit, *cb;
    Fenc ll, of, ml, wt;
    zu32 rep[3];
} Enc;

static int ll_code(zu32 v)
{
    int c;
    if (v < 16)
        return (int)v;
    for (c = 35; v < ll_base[c]; c--)
        ;
    return c;
}

static int ml_code(zu32 v)
{
    int c;
    if (v < 35)
        return (int)v - 3;
    for (c = 52; v < ml_base[c]; c--)
        ;
    return c;
}

/* the weights 0..11 of a Huffman table in one fixed FSE table: every weight has a place in it */
static const short wt_norm[12] = { 6, 6, 6, 6, 6, 6, 5, 5, 5, 5, 4, 4 };

/* The description of a table in which no count is zero or "less than one" (wt_norm) */
static void fse_describe(Bw *b, const short *norm, int nsym, int al)
{
    int remaining = (1 << al) + 1, threshold = 1 << al, nbits = al + 1, s;
    bw_add(b, (zu32)(al - 5), 4);
    for (s = 0; s < nsym && remaining > 1; s++) {
        int count = norm[s], max = 2 * threshold - 1 - remaining;
        remaining -= count;
        count++;
        if (count >= threshold)
            count += max;
        bw_add(b, (zu32)count, nbits - (count < max));
        while (remaining < threshold) {
            nbits--;
            threshold >>= 1;
        }
    }
    if (b->cnt)
        bw_add(b, 0, 8 - b->cnt);
}

/* The literals in Huffman codes at out (cap bytes): the section's size, or 0 if that is not worth it or does not fit. */
static size_t lit_huffman(Enc *e, const zu8 *lit, size_t n, zu8 *out, size_t cap)
{
    unsigned freq[256];
    zu8 len[256], w[256];
    zu32 code[256], rank[13], pos;
    int maxsym = 0, nused = 0, maxbits = 0, i, streams, hdr, fmt, k;
    size_t at, sizes[4], each, total;
    Bw b;
    if (n < 64)
        return 0;
    memset(freq, 0, sizeof freq);
    for (at = 0; at < n; at++)
        freq[lit[at]]++;
    for (i = 0; i < 256; i++)
        if (freq[i]) {
            maxsym = i;
            nused++;
        }
    if (nused < 2)
        return 0;
    box_huff_lengths(freq, 256, 11, len);
    for (i = 0; i < 256; i++)
        if (len[i] > maxbits)
            maxbits = len[i];
    memset(rank, 0, sizeof rank);
    for (i = 0; i <= maxsym; i++) {
        w[i] = (zu8)(len[i] ? maxbits + 1 - len[i] : 0);
        rank[w[i]]++;
    }
    pos = 0;
    for (i = 1; i <= maxbits; i++) {
        zu32 c = rank[i];
        rank[i] = pos;
        pos += c << (i - 1);
    }
    for (i = 0; i <= maxsym; i++)
        if (w[i]) {
            code[i] = rank[w[i]] >> (w[i] - 1);
            rank[w[i]] += 1u << (w[i] - 1);
        }
    streams = n < 1024 ? 1 : 4;
    fmt = streams == 1 ? 0 : n < 16384 ? 2 : 3;
    hdr = fmt == 0 ? 3 : fmt == 2 ? 4 : 5;
    if (cap < (size_t)hdr + 300)
        return 0;
    b.p = out + hdr;
    b.cap = cap - (size_t)hdr;
    b.n = 0;
    b.acc = 0;
    b.cnt = 0;
    b.over = 0;
    /* the weights of all symbols but the last, which the reader works out */
    if (maxsym <= 128) {
        bw_add(&b, (zu32)(127 + maxsym), 8);
        for (i = 0; i < maxsym; i += 2) {
            bw_add(&b, i + 1 < maxsym ? w[i + 1] : 0, 4);
            bw_add(&b, w[i], 4);
        }
    } else {
        zu32 s1, s2;
        size_t start = b.n;
        b.n++;
        fse_describe(&b, wt_norm, 12, 6);
        i = maxsym;
        if (maxsym & 1) {
            s1 = fenc_first(&e->wt, w[--i]);
            s2 = fenc_first(&e->wt, w[--i]);
            s1 = fenc_put(&e->wt, &b, s1, w[--i]);
        } else {
            s2 = fenc_first(&e->wt, w[--i]);
            s1 = fenc_first(&e->wt, w[--i]);
        }
        while (i > 0) {
            s2 = fenc_put(&e->wt, &b, s2, w[--i]);
            s1 = fenc_put(&e->wt, &b, s1, w[--i]);
        }
        bw_add(&b, s2, 6);
        bw_add(&b, s1, 6);
        bw_close(&b);
        if (b.over || b.n - start - 1 > 127)
            return 0;
        b.p[start] = (zu8)(b.n - start - 1);
    }
    if (streams == 4)
        b.n += 6; /* the sizes of the first three streams come here */
    each = streams == 1 ? n : (n + 3) / 4;
    at = 0;
    for (k = 0; k < streams; k++) {
        size_t cnt = k == streams - 1 ? n - at : each, j, before = b.n;
        for (j = cnt; j > 0; j--) /* the last symbol first: the reader starts at the end */
            bw_add(&b, code[lit[at + j - 1]], len[lit[at + j - 1]]);
        bw_close(&b);
        sizes[k] = b.n - before;
        at += cnt;
    }
    if (b.over)
        return 0;
    if (streams == 4) {
        zu8 *j = b.p + b.n - sizes[0] - sizes[1] - sizes[2] - sizes[3] - 6;
        for (k = 0; k < 3; k++) {
            if (sizes[k] > 65535)
                return 0;
            j[2 * k] = (zu8)sizes[k];
            j[2 * k + 1] = (zu8)(sizes[k] >> 8);
        }
    }
    total = b.n;
    if (total >= n || total >= (fmt == 0 ? 1024u : fmt == 2 ? 16384u : 262144u))
        return 0;
    {
        int bits = fmt == 0 ? 10 : fmt == 2 ? 14 : 18;
        zu64 v = 2 | (zu64)fmt << 2 | (zu64)n << 4 | (zu64)total << (4 + bits);
        for (i = 0; i < hdr; i++)
            out[i] = (zu8)(v >> (8 * i));
    }
    return (size_t)hdr + total;
}

/* One block of the frame: n bytes at e->buf + start, of which the nseq sequences and nlit literals were found. The
   compressed block's size at e->cb, or 0 when it would not be smaller than the bytes themselves. */
static size_t enc_block(Enc *e, size_t n, zu32 nseq, size_t nlit)
{
    zu8 *out = e->cb;
    size_t cap = n - 1, at = 0, got;
    Bw b;
    zu32 i, sl, so, sm;
    if (n < 16)
        return 0;
    got = lit_huffman(e, e->lit, nlit, out, cap);
    if (got)
        at = got;
    else {
        /* as they are (or one byte, if they are all the same) */
        int same = nlit > 0;
        size_t k;
        for (k = 1; k < nlit && same; k++)
            same = e->lit[k] == e->lit[0];
        if (3 + (same ? 1 : nlit) > cap)
            return 0;
        out[0] = (zu8)((same ? 1 : 0) | 3 << 2 | (nlit & 15) << 4);
        out[1] = (zu8)(nlit >> 4);
        out[2] = (zu8)(nlit >> 12);
        if (same)
            out[3] = e->lit[0];
        else
            memcpy(out + 3, e->lit, nlit);
        at = 3 + (same ? 1 : nlit);
    }
    if (at + 4 > cap)
        return 0;
    if (nseq < 128)
        out[at++] = (zu8)nseq;
    else if (nseq < 0x7f00) {
        out[at++] = (zu8)((nseq >> 8) + 128);
        out[at++] = (zu8)nseq;
    } else {
        out[at++] = 255;
        out[at++] = (zu8)(nseq - 0x7f00);
        out[at++] = (zu8)((nseq - 0x7f00) >> 8);
    }
    if (!nseq)
        return at;
    out[at++] = 0; /* all three tables are the predefined ones */
    b.p = out + at;
    b.cap = cap - at;
    b.n = 0;
    b.acc = 0;
    b.cnt = 0;
    b.over = 0;
    /* from the last sequence to the first: the reader goes through the bits from the end */
    {
        const Seq *s = &e->seq[nseq - 1];
        int lc = ll_code(s->ll), mc = ml_code(s->ml), oc = highbit(s->value);
        sm = fenc_first(&e->ml, mc);
        so = fenc_first(&e->of, oc);
        sl = fenc_first(&e->ll, lc);
        bw_add(&b, s->ll - ll_base[lc], ll_bits[lc]);
        bw_add(&b, s->ml - ml_base[mc], ml_bits[mc]);
        bw_add(&b, s->value - (1u << oc), oc);
    }
    for (i = nseq - 1; i-- > 0;) {
        const Seq *s = &e->seq[i];
        int lc = ll_code(s->ll), mc = ml_code(s->ml), oc = highbit(s->value);
        so = fenc_put(&e->of, &b, so, oc);
        sm = fenc_put(&e->ml, &b, sm, mc);
        sl = fenc_put(&e->ll, &b, sl, lc);
        bw_add(&b, s->ll - ll_base[lc], ll_bits[lc]);
        bw_add(&b, s->ml - ml_base[mc], ml_bits[mc]);
        bw_add(&b, s->value - (1u << oc), oc);
    }
    bw_add(&b, sm, e->ml.al);
    bw_add(&b, so, e->of.al);
    bw_add(&b, sl, e->ll.al);
    bw_close(&b);
    if (b.over)
        return 0;
    return at + b.n;
}

#define ZHASH(p, bits) ((zu32)(((zu32)(p)[0] | (zu32)(p)[1] << 8 | (zu32)(p)[2] << 16 | (zu32)(p)[3] << 24) * 2654435761u) >> (32 - (bits)))

static void zst_enc(ZIn *in, ZOut *out, int level)
{
    Enc *e = xmalloc(sizeof *e);
    ZXxh x;
    int hbits, i;
    size_t hist = 0, got;
    if (level < 1)
        level = 1;
    e->wlog = level <= 2 ? 19 : level <= 6 ? 21 : level <= 12 ? 22 : 23;
    e->depth = level <= 1 ? 1 : level <= 3 ? 4 : level <= 6 ? 16 : level <= 12 ? 48 : 256;
    hbits = level <= 2 ? 16 : 18;
    e->wsize = (size_t)1 << e->wlog;
    e->hsize = (size_t)1 << hbits;
    e->buf = xmalloc(2 * e->wsize + 8);
    e->head = xmalloc(e->hsize * sizeof *e->head);
    e->prev = xmalloc(2 * e->wsize * sizeof *e->prev);
    e->seq = xmalloc((BLOCKMAX / 4 + 1) * sizeof *e->seq);
    e->lit = xmalloc(BLOCKMAX);
    e->cb = xmalloc(BLOCKMAX + 16);
    fenc_build(&e->ll, ll_default, 36, 6);
    fenc_build(&e->of, of_default, 29, 5);
    fenc_build(&e->ml, ml_default, 53, 6);
    fenc_build(&e->wt, wt_norm, 12, 6);
    for (i = 0; i < (int)e->hsize; i++)
        e->head[i] = -1;
    e->rep[0] = 1;
    e->rep[1] = 4;
    e->rep[2] = 8;
    zxxh_init(&x);
    zo_le(out, ZSTD_MAGIC, 4);
    zo_byte(out, 4);                        /* a checksum; the length is not known beforehand */
    zo_byte(out, (e->wlog - 10) << 3);
    for (;;) {
        size_t n, pos, end;
        got = zi_read(in, e->buf + hist, e->wsize);
        if (!got)
            break;
        zxxh_update(&x, e->buf + hist, got);
        n = hist + got;
        pos = hist;
        while (pos < n) {
            /* a block: at most BLOCKMAX bytes */
            size_t bstart = pos, bend = n - pos > BLOCKMAX ? pos + BLOCKMAX : n, lstart = pos, nlit = 0, csize;
            zu32 nseq = 0;
            zu32 rep_before[3];
            memcpy(rep_before, e->rep, sizeof rep_before);
            end = bend;
            while (pos + 4 <= end) {
                zu32 h = ZHASH(e->buf + pos, hbits);
                int cand = e->head[h], chain = e->depth;
                size_t best = 0, bestoff = 0, maxlen = end - pos;
                const zu8 *a = e->buf + pos;
                /* the offset used last, first: it costs the least */
                if (pos > lstart && pos >= e->rep[0]) {
                    const zu8 *r = a - e->rep[0];
                    if (r[0] == a[0] && r[1] == a[1] && r[2] == a[2] && r[3] == a[3]) {
                        size_t l = 4;
                        while (l < maxlen && a[l] == r[l])
                            l++;
                        best = l;
                        bestoff = e->rep[0];
                    }
                }
                while (cand >= 0 && pos - (size_t)cand <= e->wsize && chain-- > 0) {
                    const zu8 *c = e->buf + cand;
                    if (c[best] == a[best] && c[0] == a[0] && c[1] == a[1] && c[2] == a[2] && c[3] == a[3]) {
                        size_t l = 4;
                        while (l < maxlen && a[l] == c[l])
                            l++;
                        if (l > best + (bestoff == e->rep[0] && best ? 1 : 0)) {
                            best = l;
                            bestoff = pos - (size_t)cand;
                            if (l == maxlen)
                                break;
                        }
                    }
                    cand = e->prev[cand];
                }
                e->prev[pos] = e->head[h];
                e->head[h] = (int)pos;
                if (best >= 4) {
                    Seq *s = &e->seq[nseq++];
                    size_t k, ll = pos - lstart;
                    s->ll = (zu32)ll;
                    s->ml = (zu32)best;
                    if (ll && bestoff == e->rep[0])
                        s->value = 1;
                    else if (ll && bestoff == e->rep[1])
                        s->value = 2;
                    else
                        s->value = (zu32)bestoff + 3;
                    rep_offset(e->rep, s->value, ll != 0);
                    memcpy(e->lit + nlit, e->buf + lstart, ll);
                    nlit += ll;
                    for (k = 1; k < best && pos + k + 4 <= n; k++) {
                        zu32 hk = ZHASH(e->buf + pos + k, hbits);
                        e->prev[pos + k] = e->head[hk];
                        e->head[hk] = (int)(pos + k);
                        if (best > 64 && k >= 16 && level < 7) { /* a long match: not every place in it is remembered */
                            k += 7;
                        }
                    }
                    pos += best;
                    lstart = pos;
                } else
                    pos += 1 + ((pos - lstart) >> 8); /* (data without matches is gone through faster and faster, as the original does) */
            }
            pos = end;
            memcpy(e->lit + nlit, e->buf + lstart, end - lstart);
            nlit += end - lstart;
            csize = enc_block(e, end - bstart, nseq, nlit);
            if (csize) {
                zo_le(out, (zu64)(2 << 1) | (zu64)csize << 3, 3);
                zo_write(out, e->cb, csize);
            } else {
                zo_le(out, (zu64)(end - bstart) << 3, 3);
                zo_write(out, e->buf + bstart, end - bstart);
                /* (a block that goes out as it is has no sequences: the offsets are as they were before it) */
                memcpy(e->rep, rep_before, sizeof rep_before);
            }
        }
        /* the last wsize bytes stay, in front, and what is remembered of them moves with them */
        if (n > e->wsize) {
            size_t shift = n - e->wsize, k;
            memmove(e->buf, e->buf + shift, e->wsize);
            for (k = 0; k < e->hsize; k++)
                e->head[k] = e->head[k] >= (int)shift ? e->head[k] - (int)shift : -1;
            for (k = shift; k < n; k++)
                e->prev[k - shift] = e->prev[k] >= (int)shift ? e->prev[k] - (int)shift : -1;
            hist = e->wsize;
        } else
            hist = n;
    }
    zo_le(out, 1, 3); /* the last block: an empty one */
    zo_le(out, zxxh_final(&x) & 0xfffffffful, 4);
    free(e->buf);
    free(e->head);
    free(e->prev);
    free(e->seq);
    free(e->lit);
    free(e->cb);
    free(e);
}

const ZCodec zst_codec = { "zstd", ".zst", zst_enc, zst_dec, 3, 19, 1 };

int zstd_main(int argc, char **argv)
{
    return zcodec_main(&zst_codec, argc, argv, !strcmp(argv[0], "unzstd") || !strcmp(argv[0], "zstdcat"), !strcmp(argv[0], "zstdcat"));
}
