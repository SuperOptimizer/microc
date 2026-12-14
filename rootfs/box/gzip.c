/* gzip, gunzip, zcat: deflate with hash-chain matching and per-block Huffman codes, and the matching inflate, both
   passing the data through in pieces (zio.h). */
#include "zio.h"

/* ---- deflate */

static ZOut *zout;
static unsigned long bitbuf;
static int bitcnt;

static void putbits(unsigned v, int n)
{
    bitbuf |= (unsigned long)v << bitcnt;
    bitcnt += n;
    while (bitcnt >= 8) {
        zo_byte(zout, bitbuf & 255);
        bitbuf >>= 8;
        bitcnt -= 8;
    }
}

static const unsigned short len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
                                             67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const unsigned char len_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                             4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const unsigned short dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
                                              769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const unsigned char dist_extra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
                                              9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
static const unsigned char clen_order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };

/* Huffman code lengths for the frequencies, none longer than `limit` */
void box_huff_lengths(const unsigned *freq0, int n, int limit, unsigned char *len)
{
    unsigned freq[288];
    int parent[2 * 288], alive[2 * 288];
    unsigned long weight[2 * 288];
    int i, used, nodes, a, b, shift = 0;
    for (;;) {
        int maxlen = 0;
        used = 0;
        for (i = 0; i < n; i++) {
            freq[i] = freq0[i] ? (freq0[i] >> shift) + 1 : 0;
            len[i] = 0;
            if (freq[i])
                used++;
        }
        if (used == 0)
            return;
        if (used == 1) {
            for (i = 0; i < n; i++)
                if (freq[i])
                    len[i] = 1;
            return;
        }
        nodes = n;
        for (i = 0; i < n; i++) {
            weight[i] = freq[i];
            alive[i] = freq[i] != 0;
            parent[i] = -1;
        }
        for (;;) {
            a = b = -1;
            for (i = 0; i < nodes; i++) {
                if (!alive[i])
                    continue;
                if (a < 0 || weight[i] < weight[a]) {
                    b = a;
                    a = i;
                } else if (b < 0 || weight[i] < weight[b])
                    b = i;
            }
            if (b < 0)
                break;
            weight[nodes] = weight[a] + weight[b];
            alive[nodes] = 1;
            parent[nodes] = -1;
            alive[a] = alive[b] = 0;
            parent[a] = parent[b] = nodes;
            nodes++;
        }
        for (i = 0; i < n; i++) {
            int d = 0, p;
            if (!freq[i])
                continue;
            for (p = parent[i]; p >= 0; p = parent[p])
                d++;
            len[i] = (unsigned char)d;
            if (d > maxlen)
                maxlen = d;
        }
        if (maxlen <= limit)
            return;
        shift++; /* flatten the distribution and try again */
    }
}

static void huff_codes(const unsigned char *len, int n, unsigned short *code)
{
    int count[16], next[16], i, bits;
    for (i = 0; i < 16; i++)
        count[i] = 0;
    for (i = 0; i < n; i++)
        count[len[i]]++;
    count[0] = 0;
    next[0] = 0;
    for (bits = 1; bits < 16; bits++)
        next[bits] = (next[bits - 1] + count[bits - 1]) << 1;
    for (i = 0; i < n; i++) {
        unsigned c, r = 0;
        int k;
        if (!len[i])
            continue;
        c = (unsigned)next[len[i]]++;
        for (k = 0; k < len[i]; k++) {
            r = r << 1 | (c & 1);
            c >>= 1;
        }
        code[i] = (unsigned short)r;
    }
}

typedef struct Token {
    unsigned short dist, lit; /* dist 0: a literal; else lit is the length */
} Token;

static int len_code(int len)
{
    int c;
    for (c = 28; len < len_base[c]; c--)
        ;
    return c;
}

static int dist_code(int dist)
{
    int c;
    for (c = 29; dist < dist_base[c]; c--)
        ;
    return c;
}

static void write_block(const Token *t, int n, int last)
{
    unsigned lfreq[288], dfreq[30], cfreq[19];
    unsigned char llen[288], dlen[30], clen[19], all[288 + 30], rle[288 + 30], rlex[288 + 30];
    unsigned short lcode[288], dcode[30], ccode[19];
    int i, nl, nd, nrle = 0, nc, total;
    memset(lfreq, 0, sizeof lfreq);
    memset(dfreq, 0, sizeof dfreq);
    memset(cfreq, 0, sizeof cfreq);
    for (i = 0; i < n; i++) {
        if (t[i].dist) {
            lfreq[257 + len_code(t[i].lit)]++;
            dfreq[dist_code(t[i].dist)]++;
        } else
            lfreq[t[i].lit]++;
    }
    lfreq[256] = 1;
    box_huff_lengths(lfreq, 286, 15, llen);
    box_huff_lengths(dfreq, 30, 15, dlen);
    for (nl = 286; nl > 257 && !llen[nl - 1]; nl--)
        ;
    for (nd = 30; nd > 1 && !dlen[nd - 1]; nd--)
        ;
    memcpy(all, llen, (size_t)nl);
    memcpy(all + nl, dlen, (size_t)nd);
    total = nl + nd;
    for (i = 0; i < total;) {
        int run = 1, v = all[i];
        while (i + run < total && all[i + run] == v)
            run++;
        if (v == 0 && run >= 3) {
            if (run > 138)
                run = 138;
            rle[nrle] = (unsigned char)(run <= 10 ? 17 : 18);
            rlex[nrle++] = (unsigned char)(run <= 10 ? run - 3 : run - 11);
        } else if (run >= 4) {
            run--;
            if (run > 6)
                run = 6;
            rle[nrle] = (unsigned char)v;
            rlex[nrle++] = 0;
            rle[nrle] = 16;
            rlex[nrle++] = (unsigned char)(run - 3);
            run++;
        } else {
            run = 1;
            rle[nrle] = (unsigned char)v;
            rlex[nrle++] = 0;
        }
        i += run;
    }
    for (i = 0; i < nrle; i++)
        cfreq[rle[i]]++;
    box_huff_lengths(cfreq, 19, 7, clen);
    for (nc = 19; nc > 4 && !clen[clen_order[nc - 1]]; nc--)
        ;
    huff_codes(llen, 286, lcode);
    huff_codes(dlen, 30, dcode);
    huff_codes(clen, 19, ccode);
    putbits((unsigned)last, 1);
    putbits(2, 2);
    putbits((unsigned)(nl - 257), 5);
    putbits((unsigned)(nd - 1), 5);
    putbits((unsigned)(nc - 4), 4);
    for (i = 0; i < nc; i++)
        putbits(clen[clen_order[i]], 3);
    for (i = 0; i < nrle; i++) {
        putbits(ccode[rle[i]], clen[rle[i]]);
        if (rle[i] == 16)
            putbits(rlex[i], 2);
        else if (rle[i] == 17)
            putbits(rlex[i], 3);
        else if (rle[i] == 18)
            putbits(rlex[i], 7);
    }
    for (i = 0; i < n; i++) {
        if (t[i].dist) {
            int lc = len_code(t[i].lit), dc = dist_code(t[i].dist);
            putbits(lcode[257 + lc], llen[257 + lc]);
            if (len_extra[lc])
                putbits((unsigned)(t[i].lit - len_base[lc]), len_extra[lc]);
            putbits(dcode[dc], dlen[dc]);
            if (dist_extra[dc])
                putbits((unsigned)(t[i].dist - dist_base[dc]), dist_extra[dc]);
        } else
            putbits(lcode[t[i].lit], llen[t[i].lit]);
    }
    putbits(lcode[256], llen[256]);
}

#define WSIZE 32768
#define HSIZE 65536
#define BLOCK 65536
#define CHUNK (1 << 18) /* how much is read and compressed at a time, with the WSIZE bytes before it at hand */

/* The deflate stream of everything `in` still has; the CRC-32 and the length of that go to *crc and *size. */
void box_deflate(ZIn *in, ZOut *out, int level, zu32 *crc, zu64 *size)
{
    int *head = xmalloc(HSIZE * sizeof *head), *prev = xmalloc((WSIZE + CHUNK) * sizeof *prev);
    unsigned char *buf = xmalloc(WSIZE + CHUNK);
    Token *tok = xmalloc(BLOCK * sizeof *tok);
    int ntok = 0, maxchain = level >= 8 ? 1024 : level >= 5 ? 128 : level >= 2 ? 16 : 4, i;
    size_t hist = 0, got;
    zu32 c = 0;
    zu64 total = 0;
    zout = out;
    bitbuf = 0;
    bitcnt = 0;
#define HASH(p) ((((unsigned)(p)[0] << 8) ^ ((unsigned)(p)[1] << 4) ^ ((unsigned)(p)[2] * 251u)) & (HSIZE - 1))
    while ((got = zi_read(in, buf + hist, CHUNK)) > 0) {
        size_t n = hist + got, pos;
        c = zcrc32(c, buf + hist, got);
        total += got;
        if (level == 0) { /* stored blocks */
            size_t off = hist;
            while (off < n) {
                size_t k = n - off > 65535 ? 65535 : n - off;
                putbits(0, 3);
                if (bitcnt)
                    putbits(0, 8 - bitcnt);
                zo_le(out, k, 2);
                zo_le(out, k ^ 0xffff, 2);
                zo_write(out, buf + off, k);
                off += k;
            }
        } else {
            for (i = 0; i < HSIZE; i++)
                head[i] = -1;
            for (pos = 0; pos < hist; pos++) { /* what came before can be matched */
                unsigned h = HASH(buf + pos);
                prev[pos] = head[h];
                head[h] = (int)pos;
            }
            pos = hist;
            while (pos < n) {
                int best = 0, bestdist = 0;
                if (pos + 3 <= n) {
                    unsigned h = HASH(buf + pos);
                    int cand = head[h], chain = maxchain;
                    int maxlen = n - pos < 258 ? (int)(n - pos) : 258;
                    while (cand >= 0 && pos - (size_t)cand <= WSIZE - 262 && chain-- > 0) {
                        const unsigned char *a = buf + pos, *b = buf + cand;
                        if (b[best] == a[best] && b[0] == a[0]) {
                            int l = 0;
                            while (l < maxlen && a[l] == b[l])
                                l++;
                            if (l > best) {
                                best = l;
                                bestdist = (int)(pos - (size_t)cand);
                                if (l == maxlen)
                                    break;
                            }
                        }
                        cand = prev[cand];
                    }
                    prev[pos] = head[h];
                    head[h] = (int)pos;
                }
                if (best >= 3 && !(best == 3 && bestdist > 4096)) {
                    int k;
                    tok[ntok].dist = (unsigned short)bestdist;
                    tok[ntok++].lit = (unsigned short)best;
                    for (k = 1; k < best; k++) {
                        size_t q = pos + (size_t)k;
                        if (q + 3 <= n) {
                            unsigned h = HASH(buf + q);
                            prev[q] = head[h];
                            head[h] = (int)q;
                        }
                    }
                    pos += (size_t)best;
                } else {
                    tok[ntok].dist = 0;
                    tok[ntok++].lit = buf[pos++];
                }
                if (ntok == BLOCK) {
                    write_block(tok, ntok, 0);
                    ntok = 0;
                }
            }
        }
        /* the last WSIZE bytes stay, in front */
        if (n > WSIZE) {
            memmove(buf, buf + n - WSIZE, WSIZE);
            hist = WSIZE;
        } else
            hist = n;
    }
#undef HASH
    if (ntok)
        write_block(tok, ntok, 0);
    putbits(1, 1); /* the last block: an empty one with the fixed codes */
    putbits(1, 2);
    putbits(0, 7);
    if (bitcnt)
        putbits(0, 8 - bitcnt);
    if (crc)
        *crc = c;
    if (size)
        *size = total;
    free(head);
    free(prev);
    free(buf);
    free(tok);
}

/* ---- inflate */

static ZIn *zin;
static zu64 ibuf;
static int icnt, iover; /* iover: bits past the end of the input that were looked at (as zeros) */

static void ifill(void)
{
    while (icnt <= 56) {
        int c = zi_byte(zin);
        if (c < 0) {
            iover += 8;
            icnt += 8;
        } else {
            ibuf |= (zu64)c << icnt;
            icnt += 8;
        }
    }
}

#define PEEK(n) (icnt < (n) ? ifill() : (void)0, (unsigned)(ibuf & ((1ul << (n)) - 1)))
#define DROP(n) (ibuf >>= (n), icnt -= (n), icnt < iover ? zfail("unexpected end of data") : (void)0)

static unsigned getbits(int n)
{
    unsigned v;
    if (!n)
        return 0;
    v = PEEK(n);
    DROP(n);
    return v;
}

#define FAST 10
typedef struct Huff {
    short count[16], symbol[288];
    unsigned short fast[1 << FAST]; /* by the next FAST bits: symbol << 4 | length, or 0 for a longer code */
} Huff;

static void huff_build(Huff *h, const unsigned char *len, int n)
{
    short offs[16];
    int i, code = 0, l, left = 1;
    for (i = 0; i < 16; i++)
        h->count[i] = 0;
    for (i = 0; i < n; i++)
        h->count[len[i]]++;
    h->count[0] = 0;
    for (i = 1; i < 16; i++) { /* more codes of a length than there can be: not a code */
        left = left * 2 - h->count[i];
        if (left < 0)
            zfail("bad compressed data");
    }
    offs[1] = 0;
    for (i = 1; i < 15; i++)
        offs[i + 1] = (short)(offs[i] + h->count[i]);
    for (i = 0; i < n; i++)
        if (len[i])
            h->symbol[offs[len[i]]++] = (short)i;
    memset(h->fast, 0, sizeof h->fast);
    i = 0;
    for (l = 1; l <= FAST; l++) {
        int k;
        for (k = 0; k < h->count[l]; k++, i++, code++) {
            unsigned r = 0, c = (unsigned)code, step = 1u << l;
            int b;
            for (b = 0; b < l; b++) {
                r = r << 1 | (c & 1);
                c >>= 1;
            }
            for (; r < (1u << FAST); r += step)
                h->fast[r] = (unsigned short)(h->symbol[i] << 4 | l);
        }
        code <<= 1;
    }
}

static int huff_decode(const Huff *h)
{
    unsigned v = PEEK(15), e = h->fast[v & ((1 << FAST) - 1)];
    int code = 0, first = 0, index = 0, len;
    if (e) {
        DROP((int)(e & 15));
        return (int)(e >> 4);
    }
    for (len = 1; len <= 15; len++) {
        int count = h->count[len];
        code |= (int)(v & 1);
        v >>= 1;
        if (code - count < first) {
            DROP(len);
            return h->symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    zfail("bad compressed data");
    return 0;
}

/* One deflate stream from `in`, which is left just behind it. */
void box_inflate(ZIn *in, ZOut *out)
{
    static Huff lh, dh, ch;
    ZWin w;
    int last, type, i;
    zin = in;
    ibuf = 0;
    icnt = iover = 0;
    zw_init(&w, WSIZE, out);
    do {
        last = (int)getbits(1);
        type = (int)getbits(2);
        if (type == 0) {
            unsigned len, nlen;
            getbits(icnt & 7);
            len = getbits(16);
            nlen = getbits(16);
            if ((len ^ nlen) != 0xffff)
                zfail("bad compressed data");
            while (len--)
                zw_byte(&w, getbits(8));
        } else if (type == 1 || type == 2) {
            unsigned char len[320];
            if (type == 1) {
                for (i = 0; i < 288; i++)
                    len[i] = (unsigned char)(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
                huff_build(&lh, len, 288);
                for (i = 0; i < 30; i++)
                    len[i] = 5;
                huff_build(&dh, len, 30);
            } else {
                int nl = (int)getbits(5) + 257, nd = (int)getbits(5) + 1, nc = (int)getbits(4) + 4;
                unsigned char cl[19];
                if (nl > 286 || nd > 30)
                    zfail("bad compressed data");
                memset(cl, 0, sizeof cl);
                for (i = 0; i < nc; i++)
                    cl[clen_order[i]] = (unsigned char)getbits(3);
                huff_build(&ch, cl, 19);
                for (i = 0; i < nl + nd;) {
                    int sym = huff_decode(&ch), rep = 0, v = 0;
                    if (sym < 16) {
                        len[i++] = (unsigned char)sym;
                        continue;
                    }
                    if (sym == 16) {
                        if (!i)
                            zfail("bad compressed data");
                        v = len[i - 1];
                        rep = 3 + (int)getbits(2);
                    } else if (sym == 17)
                        rep = 3 + (int)getbits(3);
                    else
                        rep = 11 + (int)getbits(7);
                    if (i + rep > nl + nd)
                        zfail("bad compressed data");
                    while (rep--)
                        len[i++] = (unsigned char)v;
                }
                if (!len[256])
                    zfail("bad compressed data");
                huff_build(&lh, len, nl);
                huff_build(&dh, len + nl, nd);
            }
            for (;;) {
                int sym = huff_decode(&lh);
                if (sym < 256)
                    zw_byte(&w, sym);
                else if (sym == 256)
                    break;
                else {
                    int l, d, ds;
                    sym -= 257;
                    if (sym >= 29)
                        zfail("bad compressed data");
                    l = len_base[sym] + (int)getbits(len_extra[sym]);
                    ds = huff_decode(&dh);
                    if (ds >= 30)
                        zfail("bad compressed data");
                    d = dist_base[ds] + (int)getbits(dist_extra[ds]);
                    if ((zu64)d > w.total)
                        zfail("bad compressed data");
                    zw_copy(&w, (size_t)d, (size_t)l);
                }
            }
        } else
            zfail("bad compressed data");
    } while (!last);
    if (icnt < iover)
        zfail("unexpected end of data");
    zi_unget(in, (size_t)((icnt - iover) / 8)); /* the whole bytes that were taken and not used */
    zw_flush(&w);
    zw_free(&w);
}

/* ---- gzip's wrapping */

static void gz_enc(ZIn *in, ZOut *out, int level)
{
    zu32 crc;
    zu64 size;
    zo_byte(out, 0x1f);
    zo_byte(out, 0x8b);
    zo_byte(out, 8);
    zo_byte(out, 0);
    zo_le(out, 0, 4);
    zo_byte(out, level >= 9 ? 2 : level <= 1 ? 4 : 0);
    zo_byte(out, 3);
    box_deflate(in, out, level, &crc, &size);
    zo_le(out, crc, 4);
    zo_le(out, size & 0xffffffffUL, 4);
}

static zu64 le_in(ZIn *in, int bytes)
{
    zu64 v = 0;
    int i;
    for (i = 0; i < bytes; i++)
        v |= (zu64)zi_need(in) << (8 * i);
    return v;
}

/* every member of the file, one after the other; zeros may follow the last */
static void gz_dec(ZIn *in, ZOut *out)
{
    int members = 0;
    out->want_crc = 1;
    for (;;) {
        int c = zi_byte(in), flags, i;
        zu64 before;
        if (c < 0 && members)
            break;
        if (c == 0 && members) { /* padding, as tapes and some tools add */
            while ((c = zi_byte(in)) == 0)
                ;
            if (c < 0)
                break;
            zfail("trailing garbage after the compressed data");
        }
        if (c != 0x1f || zi_byte(in) != 0x8b)
            zfail(members ? "trailing garbage after the compressed data" : "not in gzip format");
        if (zi_need(in) != 8)
            zfail("unknown compression method");
        flags = zi_need(in);
        for (i = 0; i < 6; i++)
            zi_need(in);
        if (flags & 4) {
            zu64 n = le_in(in, 2);
            while (n--)
                zi_need(in);
        }
        if (flags & 8)
            while (zi_need(in))
                ;
        if (flags & 16)
            while (zi_need(in))
                ;
        if (flags & 2)
            le_in(in, 2);
        zo_flush(out);
        out->crc = 0;
        before = out->total;
        box_inflate(in, out);
        zo_flush(out);
        if (le_in(in, 4) != out->crc)
            zfail("crc error: the data is damaged");
        if (le_in(in, 4) != ((out->total - before) & 0xffffffffUL))
            zfail("length error: the data is damaged");
        members++;
    }
}

const ZCodec gz_codec = { "gzip", ".gz", gz_enc, gz_dec, 6, 9, 0 };

int gzip_main(int argc, char **argv)
{
    return zcodec_main(&gz_codec, argc, argv, !strcmp(argv[0], "gunzip") || !strcmp(argv[0], "zcat"), !strcmp(argv[0], "zcat"));
}
