/* xz, unxz, xzcat: the .xz format with its LZMA2 filter (which is what xz writes unless told otherwise; the BCJ and
   delta filters are refused by name). The way back takes any such file: several blocks and streams, padding, every
   check there is (none, CRC-32, CRC-64, SHA-256), all verified, as are the headers, the index and the footer. The way
   there is a small LZMA encoder of our own: the longest match through hash chains or the last distance again, coded
   as it comes; one block, CRC-64. Memory is the dictionary, both ways (8 MB when writing at the default level). */
#include "zio.h"

static void bad(void) { zfail("bad compressed data"); }

/* ---- CRC-64 (ECMA-182, reflected) and SHA-256, as checks over what is written */

static zu64 crc64_t[256];

static void crc64_update(void *ctx, const zu8 *p, size_t n)
{
    zu64 c = ~*(zu64 *)ctx;
    size_t i;
    if (!crc64_t[1]) {
        int k;
        for (i = 0; i < 256; i++) {
            zu64 v = i;
            for (k = 0; k < 8; k++)
                v = v & 1 ? 0xc96c5795d7870f42ul ^ (v >> 1) : v >> 1;
            crc64_t[i] = v;
        }
    }
    for (i = 0; i < n; i++)
        c = crc64_t[(c ^ p[i]) & 255] ^ (c >> 8);
    *(zu64 *)ctx = ~c;
}

typedef struct Sha {
    unsigned int h[8];
    zu8 buf[64];
    size_t fill;
    zu64 len;
} Sha;

static void sha_init(Sha *s)
{
    static const unsigned int h0[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
    memcpy(s->h, h0, sizeof h0);
    s->fill = 0;
    s->len = 0;
}

static void sha_update(void *ctx, const zu8 *p, size_t n)
{
    Sha *s = ctx;
    s->len += n;
    while (n) {
        size_t k = 64 - s->fill;
        if (k > n)
            k = n;
        memcpy(s->buf + s->fill, p, k);
        s->fill += k;
        p += k;
        n -= k;
        if (s->fill == 64) {
            box_sha256_block(s->h, s->buf);
            s->fill = 0;
        }
    }
}

static void sha_final(Sha *s, zu8 *digest)
{
    zu64 bits = s->len * 8;
    int i;
    s->buf[s->fill++] = 0x80;
    if (s->fill > 56) {
        memset(s->buf + s->fill, 0, 64 - s->fill);
        box_sha256_block(s->h, s->buf);
        s->fill = 0;
    }
    memset(s->buf + s->fill, 0, 64 - s->fill);
    for (i = 0; i < 8; i++)
        s->buf[63 - i] = (zu8)(bits >> (8 * i));
    box_sha256_block(s->h, s->buf);
    for (i = 0; i < 32; i++)
        digest[i] = (zu8)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

/* ---- LZMA: the probabilities both ways use */

#define NSTATES 12
#define LEN_LOW 8
#define LEN_HIGH 256
typedef unsigned short Prob;

typedef struct LenModel {
    Prob choice, choice2, low[16][LEN_LOW], mid[16][LEN_LOW], high[LEN_HIGH];
} LenModel;

typedef struct Model {
    Prob is_match[NSTATES][16], is_rep[NSTATES], is_rep_g0[NSTATES], is_rep_g1[NSTATES], is_rep_g2[NSTATES];
    Prob is_rep0_long[NSTATES][16];
    Prob pos_slot[4][64], spec_pos[115], align[16];
    LenModel len, rep_len;
    Prob lit[16][0x300];
    int lc, lp, pb, state;
    zu32 rep[4];
} Model;

static void model_reset(Model *m)
{
    Prob *p = (Prob *)m, *end = (Prob *)&m->lc;
    while (p < end)
        *p++ = 1024;
    m->state = 0;
    m->rep[0] = m->rep[1] = m->rep[2] = m->rep[3] = 0;
}

static int model_props(Model *m, int props)
{
    if (props >= 9 * 5 * 5)
        return 0;
    m->lc = props % 9;
    props /= 9;
    m->lp = props % 5;
    m->pb = props / 5;
    return m->lc + m->lp <= 4;
}

/* ---- the way back */

typedef struct Rd { /* the range decoder, over one chunk held in memory */
    const zu8 *p, *end;
    zu32 range, code;
} Rd;

#define NORM(r) \
    if ((r)->range < 0x1000000u) { \
        if ((r)->p >= (r)->end) \
            bad(); \
        (r)->range <<= 8; \
        (r)->code = (r)->code << 8 | *(r)->p++; \
    }

static int rd_bit(Rd *r, Prob *prob)
{
    zu32 bound;
    NORM(r)
    bound = (r->range >> 11) * *prob;
    if (r->code < bound) {
        r->range = bound;
        *prob = (Prob)(*prob + ((2048 - *prob) >> 5));
        return 0;
    }
    r->range -= bound;
    r->code -= bound;
    *prob = (Prob)(*prob - (*prob >> 5));
    return 1;
}

static zu32 rd_tree(Rd *r, Prob *probs, int bits)
{
    zu32 m = 1;
    int i;
    for (i = 0; i < bits; i++)
        m = m << 1 | (zu32)rd_bit(r, &probs[m]);
    return m - ((zu32)1 << bits);
}

static zu32 rd_rtree(Rd *r, Prob *probs, int bits)
{
    zu32 m = 1, v = 0;
    int i;
    for (i = 0; i < bits; i++) {
        int b = rd_bit(r, &probs[m]);
        m = m << 1 | (zu32)b;
        v |= (zu32)b << i;
    }
    return v;
}

static zu32 rd_direct(Rd *r, int bits)
{
    zu32 v = 0;
    while (bits-- > 0) {
        NORM(r)
        r->range >>= 1;
        if (r->code >= r->range) {
            r->code -= r->range;
            v = v << 1 | 1;
        } else
            v <<= 1;
    }
    return v;
}

static zu32 rd_len(Rd *r, LenModel *l, int ps)
{
    if (!rd_bit(r, &l->choice))
        return rd_tree(r, l->low[ps], 3);
    if (!rd_bit(r, &l->choice2))
        return 8 + rd_tree(r, l->mid[ps], 3);
    return 16 + rd_tree(r, l->high, 8);
}

#define BACK(w, d) ((w)->buf[(w)->pos >= (d) ? (w)->pos - (d) : (w)->pos + (w)->size - (d)])

/* One LZMA chunk: n bytes that become `want` bytes. *filled: how many bytes the dictionary has had since it was reset. */
static void lzma_chunk(Model *m, ZWin *w, const zu8 *p, size_t n, size_t want, zu64 *filled)
{
    Rd r;
    zu32 pmask = (1u << m->pb) - 1, lpmask = (1u << m->lp) - 1;
    if (n < 5 || p[0])
        bad();
    r.p = p + 5;
    r.end = p + n;
    r.range = 0xffffffffu;
    r.code = (zu32)p[1] << 24 | (zu32)p[2] << 16 | (zu32)p[3] << 8 | p[4];
    while (want) {
        int ps = (int)(*filled & pmask), st = m->state;
        zu32 len;
        if (!rd_bit(&r, &m->is_match[st][ps])) {
            Prob *probs = m->lit[((*filled & lpmask) << m->lc) + (*filled ? (zu32)BACK(w, 1) >> (8 - m->lc) : 0)];
            zu32 sym = 1;
            if (st >= 7) {
                zu32 mb = BACK(w, m->rep[0] + 1);
                do {
                    zu32 mbit = mb >> 7 & 1, bit;
                    mb <<= 1;
                    bit = (zu32)rd_bit(&r, &probs[((1 + mbit) << 8) + sym]);
                    sym = sym << 1 | bit;
                    if (mbit != bit)
                        break;
                } while (sym < 0x100);
            }
            while (sym < 0x100)
                sym = sym << 1 | (zu32)rd_bit(&r, &probs[sym]);
            zw_byte(w, sym);
            (*filled)++;
            want--;
            m->state = st < 4 ? 0 : st < 10 ? st - 3 : st - 6;
            continue;
        }
        if (rd_bit(&r, &m->is_rep[st])) {
            if (!*filled)
                bad();
            if (!rd_bit(&r, &m->is_rep_g0[st])) {
                if (!rd_bit(&r, &m->is_rep0_long[st][ps])) {
                    m->state = st < 7 ? 9 : 11;
                    if ((zu64)m->rep[0] >= *filled || m->rep[0] >= w->size)
                        bad();
                    len = BACK(w, m->rep[0] + 1); /* (one byte: the one at the last distance) */
                    zw_byte(w, len);
                    (*filled)++;
                    want--;
                    continue;
                }
            } else {
                zu32 d;
                if (!rd_bit(&r, &m->is_rep_g1[st]))
                    d = m->rep[1];
                else {
                    if (!rd_bit(&r, &m->is_rep_g2[st]))
                        d = m->rep[2];
                    else {
                        d = m->rep[3];
                        m->rep[3] = m->rep[2];
                    }
                    m->rep[2] = m->rep[1];
                }
                m->rep[1] = m->rep[0];
                m->rep[0] = d;
            }
            len = rd_len(&r, &m->rep_len, ps);
            m->state = st < 7 ? 8 : 11;
        } else {
            zu32 slot, d;
            m->rep[3] = m->rep[2];
            m->rep[2] = m->rep[1];
            m->rep[1] = m->rep[0];
            len = rd_len(&r, &m->len, ps);
            m->state = st < 7 ? 7 : 10;
            slot = rd_tree(&r, m->pos_slot[len < 4 ? len : 3], 6);
            if (slot < 4)
                d = slot;
            else {
                int nd = (int)(slot >> 1) - 1;
                d = (2 | (slot & 1)) << nd;
                if (slot < 14)
                    d += rd_rtree(&r, m->spec_pos + d - slot, nd);
                else {
                    d += rd_direct(&r, nd - 4) << 4;
                    d += rd_rtree(&r, m->align, 4);
                }
            }
            m->rep[0] = d;
        }
        len += 2;
        if ((zu64)m->rep[0] >= *filled || m->rep[0] >= w->size || len > want)
            bad();
        zw_copy(w, (size_t)m->rep[0] + 1, len);
        *filled += len;
        want -= len;
    }
    NORM(&r)
    if (r.p != r.end || r.code != 0)
        bad();
}

/* a number as .xz writes it: seven bits a byte, the least significant first */
static zu64 mbi(ZIn *in, zu32 *crc)
{
    zu64 v = 0;
    int i;
    for (i = 0; i < 9; i++) {
        zu8 c = (zu8)zi_need(in);
        if (crc)
            *crc = zcrc32(*crc, &c, 1);
        v |= (zu64)(c & 0x7f) << (7 * i);
        if (!(c & 0x80)) {
            if (!c && i)
                bad();
            return v;
        }
    }
    bad();
    return 0;
}

static zu32 le32(const zu8 *p) { return (zu32)p[0] | (zu32)p[1] << 8 | (zu32)p[2] << 16 | (zu32)p[3] << 24; }

/* the LZMA2 data of one block, to its end mark */
static void lzma2(ZIn *in, ZOut *out, size_t dict)
{
    Model *m = xmalloc(sizeof *m);
    ZWin w;
    zu8 *chunk = xmalloc(65536 + 8);
    zu64 filled = 0;
    int need_dict = 1, need_props = 1, need_state = 1;
    zw_init(&w, dict, out);
    for (;;) {
        int c = zi_need(in);
        size_t un, cn;
        if (c == 0)
            break;
        if (c == 1 || c == 2) { /* bytes as they are */
            if (c == 1) {
                filled = 0;
                need_dict = 0;
            } else if (need_dict)
                bad();
            un = (size_t)zi_need(in) << 8;
            un += (size_t)zi_need(in) + 1;
            zi_must(in, chunk, un);
            zw_put(&w, chunk, un);
            filled += un;
            need_state = 1;
            continue;
        }
        if (c < 0x80)
            bad();
        un = (size_t)(c & 31) << 16;
        un += (size_t)zi_need(in) << 8;
        un += (size_t)zi_need(in) + 1;
        cn = (size_t)zi_need(in) << 8;
        cn += (size_t)zi_need(in) + 1;
        switch (c >> 5 & 3) {
        case 3:
            filled = 0;
            need_dict = 0;
            /* fall through */
        case 2:
            if (!model_props(m, zi_need(in)))
                bad();
            need_props = 0;
            /* fall through */
        case 1:
            if (need_props)
                bad();
            model_reset(m);
            need_state = 0;
            break;
        default:
            if (need_state)
                bad();
        }
        if (need_dict)
            bad();
        zi_must(in, chunk, cn);
        lzma_chunk(m, &w, chunk, cn, un, &filled);
    }
    zw_flush(&w);
    zw_free(&w);
    free(chunk);
    free(m);
}

static void xz_dec(ZIn *in, ZOut *out)
{
    int streams = 0;
    for (;;) {
        zu8 h[1024], sflags[2];
        int check, c, i;
        zu64 nblocks = 0, nrec, index_start;
        zu32 blocks_crc = 0, recs_crc = 0, crc;
        size_t got = zi_read(in, h, 12);
        if (got == 0 && streams)
            break;
        if (streams && got >= 4 && !h[0] && !h[1] && !h[2] && !h[3]) { /* padding between streams: zeros, four at a time */
            zi_unget(in, got - 4);
            continue;
        }
        if (got != 12 || memcmp(h, "\3757zXZ\0", 6))
            zfail(streams ? "trailing garbage after the compressed data" : "not in xz format");
        if (le32(h + 8) != zcrc32(0, h + 6, 2) || h[6] || (h[7] & 0xf0))
            zfail("bad compressed data (the stream's header)");
        sflags[0] = h[6];
        sflags[1] = h[7];
        check = h[7];
        if (check != 0 && check != 1 && check != 4 && check != 10)
            zfail("a kind of check that is not known: not supported");
        for (;;) {
            size_t hsize, at;
            zu64 csize = 0, usize = 0, start, ustart, cstart, unpadded;
            int have_c, have_u, nfilters, f;
            size_t dict = 0;
            zu64 c64 = 0;
            Sha sha;
            zu8 rec[16], want[32];
            start = zi_pos(in);
            c = zi_need(in);
            if (c == 0)
                break; /* the index */
            hsize = ((size_t)c + 1) * 4;
            h[0] = (zu8)c;
            zi_must(in, h + 1, hsize - 1);
            if (le32(h + hsize - 4) != zcrc32(0, h, hsize - 4) || (h[1] & 0x3c))
                zfail("bad compressed data (a block's header)");
            nfilters = (h[1] & 3) + 1;
            have_c = h[1] >> 6 & 1;
            have_u = h[1] >> 7;
            at = 2;
#define HNUM(v) \
    for ((v) = 0, i = 0;; i++) { \
        if (at >= hsize - 4 || i > 8) \
            bad(); \
        (v) |= (zu64)(h[at] & 0x7f) << (7 * i); \
        if (!(h[at++] & 0x80)) \
            break; \
    }
            if (have_c)
                HNUM(csize)
            if (have_u)
                HNUM(usize)
            for (f = 0; f < nfilters; f++) {
                zu64 id, psize;
                HNUM(id)
                HNUM(psize)
                if (at + psize > hsize - 4)
                    bad();
                if (id != 0x21) {
                    static char msg[100];
                    sprintf(msg, "the data went through the %s filter as well: not supported",
                            id == 3 ? "delta" : id >= 4 && id <= 11 ? "BCJ (machine code)" : "an unknown");
                    zfail(msg);
                }
                if (f != nfilters - 1 || psize != 1 || h[at] > 40)
                    bad();
                dict = h[at] == 40 ? (size_t)0xffffffffu : (size_t)(2 | (h[at] & 1)) << (h[at] / 2 + 11);
                at += (size_t)psize;
            }
            while (at < hsize - 4)
                if (h[at++])
                    bad();
            /* no more dictionary than the data is long; LZMA positions count in sixteens */
            if (have_u && usize < dict)
                dict = (size_t)usize;
            dict = (dict + 15) & ~(size_t)15;
            if (dict < 4096)
                dict = 4096;
            zo_flush(out);
            ustart = out->total;
            out->crc = 0;
            out->want_crc = check == 1;
            out->sum = check == 4 ? crc64_update : check == 10 ? sha_update : 0;
            out->ctx = check == 4 ? (void *)&c64 : (void *)&sha;
            sha_init(&sha);
            cstart = zi_pos(in);
            lzma2(in, out, dict);
            zo_flush(out);
            out->sum = 0;
            out->want_crc = 0;
            if ((have_c && zi_pos(in) - cstart != csize) || (have_u && out->total - ustart != usize))
                zfail("length error: the data is damaged");
            unpadded = zi_pos(in) - start;
            while ((zi_pos(in) - start) & 3)
                if (zi_need(in))
                    bad();
            if (check == 1) {
                zi_must(in, want, 4);
                if (le32(want) != out->crc)
                    zfail("crc error: the data is damaged");
                unpadded += 4;
            } else if (check == 4) {
                zi_must(in, want, 8);
                if (le32(want) != (zu32)(c64 & 0xffffffffu) || le32(want + 4) != (zu32)(c64 >> 32))
                    zfail("crc error: the data is damaged");
                unpadded += 8;
            } else if (check == 10) {
                zu8 dg[32];
                zi_must(in, want, 32);
                sha_final(&sha, dg);
                if (memcmp(dg, want, 32))
                    zfail("sha256 error: the data is damaged");
                unpadded += 32;
            }
            /* what the index must say of this block */
            for (i = 0; i < 8; i++) {
                rec[i] = (zu8)(unpadded >> (8 * i));
                rec[8 + i] = (zu8)((out->total - ustart) >> (8 * i));
            }
            blocks_crc = zcrc32(blocks_crc, rec, 16);
            nblocks++;
        }
        /* the index: a record for each block, as they were */
        index_start = zi_pos(in) - 1;
        crc = zcrc32(0, (const zu8 *)"", 1);
        nrec = mbi(in, &crc);
        if (nrec != nblocks)
            zfail("bad compressed data (the index)");
        while (nrec--) {
            zu64 a = mbi(in, &crc), b = mbi(in, &crc);
            zu8 rec[16];
            for (i = 0; i < 8; i++) {
                rec[i] = (zu8)(a >> (8 * i));
                rec[8 + i] = (zu8)(b >> (8 * i));
            }
            recs_crc = zcrc32(recs_crc, rec, 16);
        }
        while ((zi_pos(in) - index_start) & 3) {
            zu8 z = (zu8)zi_need(in);
            if (z)
                bad();
            crc = zcrc32(crc, &z, 1);
        }
        zi_must(in, h, 4);
        if (le32(h) != crc || recs_crc != blocks_crc)
            zfail("bad compressed data (the index)");
        {
            zu64 isize = zi_pos(in) - index_start;
            zi_must(in, h, 12);
            if (le32(h) != zcrc32(0, h + 4, 6) || h[10] != 'Y' || h[11] != 'Z' || h[8] != sflags[0] || h[9] != sflags[1] ||
                ((zu64)le32(h + 4) + 1) * 4 != isize)
                zfail("bad compressed data (the stream's footer)");
        }
        streams++;
    }
}

/* ---- the way there */

typedef struct Re { /* the range encoder, into one chunk */
    zu8 *p;
    size_t n, cap;
    zu64 low;
    zu32 range;
    zu8 cache;
    zu64 pending;
} Re;

static void re_init(Re *r)
{
    r->n = 0;
    r->low = 0;
    r->range = 0xffffffffu;
    r->cache = 0;
    r->pending = 1;
}

static void re_shift(Re *r)
{
    if ((zu32)(r->low & 0xffffffffu) < 0xff000000u || (r->low >> 32) != 0) {
        zu8 t = r->cache;
        do {
            if (r->n < r->cap)
                r->p[r->n] = (zu8)(t + (zu8)(r->low >> 32));
            r->n++;
            t = 0xff;
        } while (--r->pending);
        r->cache = (zu8)(r->low >> 24);
    }
    r->pending++;
    r->low = (r->low & 0x00fffffful) << 8;
}

static void re_bit(Re *r, Prob *prob, int bit)
{
    zu32 bound = (r->range >> 11) * *prob;
    if (!bit) {
        r->range = bound;
        *prob = (Prob)(*prob + ((2048 - *prob) >> 5));
    } else {
        r->low += bound;
        r->range -= bound;
        *prob = (Prob)(*prob - (*prob >> 5));
    }
    while (r->range < 0x1000000u) {
        r->range <<= 8;
        re_shift(r);
    }
}

static void re_tree(Re *r, Prob *probs, int bits, zu32 v)
{
    zu32 m = 1;
    int i;
    for (i = bits - 1; i >= 0; i--) {
        int b = (int)(v >> i & 1);
        re_bit(r, &probs[m], b);
        m = m << 1 | (zu32)b;
    }
}

static void re_rtree(Re *r, Prob *probs, int bits, zu32 v)
{
    zu32 m = 1;
    int i;
    for (i = 0; i < bits; i++) {
        int b = (int)(v >> i & 1);
        re_bit(r, &probs[m], b);
        m = m << 1 | (zu32)b;
    }
}

static void re_direct(Re *r, zu32 v, int bits)
{
    int i;
    for (i = bits - 1; i >= 0; i--) {
        r->range >>= 1;
        if (v >> i & 1)
            r->low += r->range;
        while (r->range < 0x1000000u) {
            r->range <<= 8;
            re_shift(r);
        }
    }
}

static void re_len(Re *r, LenModel *l, int ps, zu32 len)
{
    if (len < 8) {
        re_bit(r, &l->choice, 0);
        re_tree(r, l->low[ps], 3, len);
    } else if (len < 16) {
        re_bit(r, &l->choice, 1);
        re_bit(r, &l->choice2, 0);
        re_tree(r, l->mid[ps], 3, len - 8);
    } else {
        re_bit(r, &l->choice, 1);
        re_bit(r, &l->choice2, 1);
        re_tree(r, l->high, 8, len - 16);
    }
}

#define XHASH(p, bits) ((zu32)(((zu32)(p)[0] | (zu32)(p)[1] << 8 | (zu32)(p)[2] << 16 | (zu32)(p)[3] << 24) * 2654435761u) >> (32 - (bits)))
#define CHUNKMAX 65536

static void xz_enc(ZIn *in, ZOut *out, int level)
{
    Model *m = xmalloc(sizeof *m);
    int dbits = level <= 2 ? 20 : level <= 5 ? 22 : 23, hbits = level <= 2 ? 16 : 18;
    int depth = level <= 1 ? 4 : level <= 3 ? 16 : level <= 6 ? 48 : 192, i, first = 1, need_state = 0;
    size_t dsize = (size_t)1 << dbits, hsize = (size_t)1 << hbits, hist = 0, got;
    zu8 *buf = xmalloc(2 * dsize + 8), *cb = xmalloc(CHUNKMAX + 64), hdr[16];
    int *head = xmalloc(hsize * sizeof *head), *prev = xmalloc(2 * dsize * sizeof *prev);
    zu64 c64 = 0, total = 0, cstart, unpadded;
    Model save;
    zu32 crc;
    Re r;
    for (i = 0; i < (int)hsize; i++)
        head[i] = -1;
    /* the stream's header (the check is CRC-64) and the block's: one filter, LZMA2 with this dictionary */
    memcpy(hdr, "\3757zXZ\0\0\4", 8);
    zo_write(out, hdr, 8);
    zo_le(out, zcrc32(0, hdr + 6, 2), 4);
    hdr[0] = 2;
    hdr[1] = 0;
    hdr[2] = 0x21;
    hdr[3] = 1;
    hdr[4] = (zu8)((dbits - 12) * 2);
    hdr[5] = hdr[6] = hdr[7] = 0;
    zo_write(out, hdr, 8);
    zo_le(out, zcrc32(0, hdr, 8), 4);
    zo_flush(out);
    cstart = out->total;
    model_props(m, 3 + 9 * (0 + 5 * 2)); /* lc 3, lp 0, pb 2 */
    model_reset(m);
    r.p = cb;
    r.cap = CHUNKMAX + 64;
    for (;;) {
        size_t n, pos;
        got = zi_read(in, buf + hist, dsize);
        if (!got)
            break;
        crc64_update(&c64, buf + hist, got);
        n = hist + got;
        pos = hist;
        while (pos < n) {
            /* a chunk: up to CHUNKMAX bytes, in LZMA if that is shorter, otherwise as they are */
            size_t cstartpos = pos, cend = n - pos > CHUNKMAX ? pos + CHUNKMAX : n, un;
            int failed = 0;
            save = *m;
            if (need_state)
                model_reset(m);
            re_init(&r);
            while (pos < cend) {
                zu64 filled = total + (pos - hist);
                int ps = (int)(filled & 3), st = m->state;
                size_t maxlen = cend - pos, best = 0, bestd = 0, replen = 0;
                const zu8 *a = buf + pos;
                if (maxlen > 273)
                    maxlen = 273;
                if (filled > m->rep[0] && pos > m->rep[0]) {
                    const zu8 *q = a - m->rep[0] - 1;
                    while (replen < maxlen && a[replen] == q[replen])
                        replen++;
                }
                if (pos + 4 <= n) {
                    zu32 h = XHASH(a, hbits);
                    int cand = head[h], chain = depth;
                    while (cand >= 0 && pos - (size_t)cand <= dsize && (zu64)(pos - (size_t)cand) <= filled && chain-- > 0) {
                        const zu8 *q = buf + cand;
                        if (q[best] == a[best] && q[0] == a[0]) {
                            size_t l = 0;
                            while (l < maxlen && a[l] == q[l])
                                l++;
                            if (l > best) {
                                best = l;
                                bestd = pos - (size_t)cand - 1;
                                if (l == maxlen)
                                    break;
                            }
                        }
                        cand = prev[cand];
                    }
                    prev[pos] = head[h];
                    head[h] = (int)pos;
                }
                if (replen >= 2 && replen + 1 >= best) {
                    /* the last distance again */
                    re_bit(&r, &m->is_match[st][ps], 1);
                    re_bit(&r, &m->is_rep[st], 1);
                    re_bit(&r, &m->is_rep_g0[st], 0);
                    re_bit(&r, &m->is_rep0_long[st][ps], 1);
                    re_len(&r, &m->rep_len, ps, (zu32)replen - 2);
                    m->state = st < 7 ? 8 : 11;
                    best = replen;
                } else if (best >= 4 || (best == 3 && bestd < 4096) || (best == 2 && bestd < 128)) {
                    zu32 d = (zu32)bestd, slot, len = (zu32)best - 2;
                    re_bit(&r, &m->is_match[st][ps], 1);
                    re_bit(&r, &m->is_rep[st], 0);
                    re_len(&r, &m->len, ps, len);
                    if (d < 4)
                        slot = d;
                    else {
                        int hb = 0;
                        zu32 t = d;
                        while (t >>= 1)
                            hb++;
                        slot = (zu32)(2 * hb) + (d >> (hb - 1) & 1);
                    }
                    re_tree(&r, m->pos_slot[len < 4 ? len : 3], 6, slot);
                    if (slot >= 4) {
                        int nd = (int)(slot >> 1) - 1;
                        zu32 base = (2 | (slot & 1)) << nd, rem = d - base;
                        if (slot < 14)
                            re_rtree(&r, m->spec_pos + base - slot, nd, rem);
                        else {
                            re_direct(&r, rem >> 4, nd - 4);
                            re_rtree(&r, m->align, 4, rem & 15);
                        }
                    }
                    m->rep[3] = m->rep[2];
                    m->rep[2] = m->rep[1];
                    m->rep[1] = m->rep[0];
                    m->rep[0] = d;
                    m->state = st < 7 ? 7 : 10;
                } else {
                    Prob *probs = m->lit[filled ? a[-1] >> 5 : 0]; /* (lc 3, lp 0) */
                    zu32 sym = 1;
                    int matched = st >= 7, k;
                    zu32 mb = matched ? a[-(long)m->rep[0] - 1] : 0;
                    re_bit(&r, &m->is_match[st][ps], 0);
                    for (k = 7; k >= 0; k--) {
                        int bit = a[0] >> k & 1;
                        if (matched) {
                            int mbit = (int)(mb >> k & 1);
                            re_bit(&r, &probs[((1 + mbit) << 8) + sym], bit);
                            if (mbit != bit)
                                matched = 0;
                        } else
                            re_bit(&r, &probs[sym], bit);
                        sym = sym << 1 | (zu32)bit;
                    }
                    m->state = st < 4 ? 0 : st < 10 ? st - 3 : st - 6;
                    best = 1;
                }
                /* the places a match went over are remembered too */
                {
                    size_t k;
                    for (k = 1; k < best && pos + k + 4 <= n; k++) {
                        zu32 hk = XHASH(a + k, hbits);
                        prev[pos + k] = head[hk];
                        head[hk] = (int)(pos + k);
                    }
                }
                pos += best;
                if (r.n > CHUNKMAX - 64) {
                    failed = 1;
                    break;
                }
            }
            if (!failed) {
                for (i = 0; i < 5; i++)
                    re_shift(&r);
                if (r.n >= pos - cstartpos || r.n > CHUNKMAX)
                    failed = 1;
            }
            if (failed) {
                /* as they are; the model starts afresh in the chunk after */
                pos = cend;
                un = cend - cstartpos;
                zo_byte(out, first ? 1 : 2);
                zo_byte(out, (un - 1) >> 8);
                zo_byte(out, un - 1);
                zo_write(out, buf + cstartpos, un);
                *m = save;
                need_state = 1;
            } else {
                un = pos - cstartpos;
                zo_byte(out, (first ? 0xe0 : need_state ? 0xc0 : 0x80) | (int)((un - 1) >> 16));
                zo_byte(out, (un - 1) >> 8);
                zo_byte(out, un - 1);
                zo_byte(out, (r.n - 1) >> 8);
                zo_byte(out, r.n - 1);
                if (first || need_state)
                    zo_byte(out, 3 + 9 * 5 * 2);
                zo_write(out, cb, r.n);
                need_state = 0;
            }
            first = 0;
        }
        total += got;
        if (n > dsize) {
            size_t shift = n - dsize, k;
            memmove(buf, buf + shift, dsize);
            for (k = 0; k < hsize; k++)
                head[k] = head[k] >= (int)shift ? head[k] - (int)shift : -1;
            for (k = shift; k < n; k++)
                prev[k - shift] = prev[k] >= (int)shift ? prev[k] - (int)shift : -1;
            hist = dsize;
        } else
            hist = n;
    }
    zo_byte(out, 0); /* the end of the LZMA2 data */
    zo_flush(out);
    unpadded = 12 + (out->total - cstart) + 8;
    while ((out->total + out->n - cstart) & 3)
        zo_byte(out, 0);
    zo_le(out, c64, 8);
    /* the index: one record; then the footer */
    {
        zu8 ix[32];
        size_t k = 0;
        zu64 v;
        ix[k++] = 0;
        ix[k++] = 1;
        for (v = unpadded; v >= 0x80; v >>= 7)
            ix[k++] = (zu8)(v | 0x80);
        ix[k++] = (zu8)v;
        for (v = total; v >= 0x80; v >>= 7)
            ix[k++] = (zu8)(v | 0x80);
        ix[k++] = (zu8)v;
        while (k & 3)
            ix[k++] = 0;
        zo_write(out, ix, k);
        zo_le(out, zcrc32(0, ix, k), 4);
        hdr[0] = (zu8)((k + 4) / 4 - 1);
        hdr[1] = hdr[2] = hdr[3] = 0;
        hdr[4] = 0;
        hdr[5] = 4;
        crc = zcrc32(0, hdr, 6);
        zo_le(out, crc, 4);
        zo_write(out, hdr, 6);
        zo_write(out, "YZ", 2);
    }
    free(buf);
    free(cb);
    free(head);
    free(prev);
    free(m);
}

const ZCodec xz_codec = { "xz", ".xz", xz_enc, xz_dec, 6, 9, 0 };

int xz_main(int argc, char **argv)
{
    return zcodec_main(&xz_codec, argc, argv, !strcmp(argv[0], "unxz") || !strcmp(argv[0], "xzcat"), !strcmp(argv[0], "xzcat"));
}
