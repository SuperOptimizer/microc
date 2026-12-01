/* bzip2, bunzip2, bzcat. Run-length coding, the Burrows-Wheeler transform by prefix doubling, move-to-front, and up
   to six Huffman tables chosen per group of 50 symbols; and the way back. A block at a time (zio.h). */
#include "zio.h"

static ZOut *bzout;
static unsigned long bzbits;
static int bzcount;

static void bw(int n, unsigned long v)
{
    while (n > 0) {
        int take = n > 8 ? 8 : n;
        bzbits = bzbits << take | ((v >> (n - take)) & ((1ul << take) - 1));
        bzcount += take;
        n -= take;
        while (bzcount >= 8) {
            zo_byte(bzout, bzbits >> (bzcount - 8) & 255);
            bzcount -= 8;
        }
    }
}

static unsigned long bzcrc_table[256];

/* the CRC (the most significant bit first, unlike gzip's) with n more bytes; it starts as 0xffffffff and is inverted at the end */
static unsigned long bzcrc(unsigned long c, const unsigned char *p, size_t n)
{
    size_t i;
    int k;
    if (!bzcrc_table[1])
        for (i = 0; i < 256; i++) {
            unsigned long v = (unsigned long)i << 24;
            for (k = 0; k < 8; k++)
                v = (v & 0x80000000UL ? (v << 1) ^ 0x04c11db7UL : v << 1) & 0xffffffffUL;
            bzcrc_table[i] = v;
        }
    for (i = 0; i < n; i++)
        c = ((c << 8) ^ bzcrc_table[((c >> 24) ^ p[i]) & 255]) & 0xffffffffUL;
    return c;
}

/* sorting the rotations of the block: after each pass the ranks order them by
   twice as many leading bytes */
static int *brank, *btmp;
static int bh, bn;

static int rot_cmp(const void *pa, const void *pb)
{
    int a = *(const int *)pa, b = *(const int *)pb, ra, rb;
    if (brank[a] != brank[b])
        return brank[a] < brank[b] ? -1 : 1;
    ra = brank[a + bh < bn ? a + bh : a + bh - bn];
    rb = brank[b + bh < bn ? b + bh : b + bh - bn];
    if (ra != rb)
        return ra < rb ? -1 : 1;
    return 0;
}

static void sort_rotations(const unsigned char *s, int n, int *sa)
{
    int i, h, count[257], pos[256];
    brank = xmalloc((size_t)n * sizeof *brank);
    btmp = xmalloc((size_t)n * sizeof *btmp);
    bn = n;
    memset(count, 0, sizeof count);
    for (i = 0; i < n; i++)
        count[s[i] + 1]++;
    for (i = 0; i < 256; i++) {
        count[i + 1] += count[i];
        pos[i] = count[i];
    }
    for (i = 0; i < n; i++)
        sa[pos[s[i]]++] = i;
    for (i = 0; i < n; i++)
        brank[i] = count[s[i]];
    for (h = 1; h < n; h *= 2) {
        int start, distinct = 1;
        bh = h;
        for (start = 0; start < n;) {
            int end = start + 1;
            while (end < n && brank[sa[end]] == brank[sa[start]])
                end++;
            if (end - start > 1) {
                qsort(sa + start, (size_t)(end - start), sizeof *sa, rot_cmp);
                distinct = 0;
            }
            start = end;
        }
        if (distinct)
            break;
        btmp[sa[0]] = 0;
        for (i = 1; i < n; i++)
            btmp[sa[i]] = rot_cmp(&sa[i - 1], &sa[i]) ? i : btmp[sa[i - 1]];
        memcpy(brank, btmp, (size_t)n * sizeof *brank);
    }
    free(brank);
    free(btmp);
}

#define MAXGROUPS 6
#define GSIZE 50

static void assign_codes(const unsigned char *len, int n, unsigned *code)
{
    int l, i;
    unsigned v = 0;
    for (l = 1; l <= 20; l++) {
        for (i = 0; i < n; i++)
            if (len[i] == l)
                code[i] = v++;
        v <<= 1;
    }
}

static void compress_block(const unsigned char *blk, int n, unsigned long crc)
{
    int *sa = xmalloc((size_t)n * sizeof *sa);
    unsigned char *bwt = xmalloc((size_t)n), yy[256], unseq[256];
    unsigned short *mtfv = xmalloc(((size_t)n + 2) * sizeof *mtfv);
    unsigned char len[MAXGROUPS][258], *sel;
    unsigned code[MAXGROUPS][258], freq[258], rfreq[MAXGROUPS][258];
    int inuse[256], ninuse = 0, i, j, t, orig = 0, nmtf = 0, zpend = 0, eob, alpha, ngroups, nsel, iter;
    sort_rotations(blk, n, sa);
    for (i = 0; i < n; i++) {
        if (sa[i] == 0)
            orig = i;
        bwt[i] = blk[sa[i] ? sa[i] - 1 : n - 1];
    }
    memset(inuse, 0, sizeof inuse);
    for (i = 0; i < n; i++)
        inuse[blk[i]] = 1;
    for (i = 0; i < 256; i++)
        if (inuse[i])
            unseq[i] = (unsigned char)ninuse++;
    eob = ninuse + 1;
    alpha = ninuse + 2;
    memset(freq, 0, sizeof freq);
    for (i = 0; i < ninuse; i++)
        yy[i] = (unsigned char)i;
    for (i = 0; i <= n; i++) {
        int c = 0;
        if (i < n) {
            c = unseq[bwt[i]];
            for (j = 0; yy[j] != c; j++)
                ;
            if (j == 0) {
                zpend++;
                continue;
            }
        }
        if (zpend > 0) {
            zpend--;
            for (;;) {
                mtfv[nmtf] = (unsigned short)(zpend & 1);
                freq[mtfv[nmtf++]]++;
                if (zpend < 2)
                    break;
                zpend = (zpend - 2) / 2;
            }
            zpend = 0;
        }
        if (i == n)
            break;
        memmove(yy + 1, yy, (size_t)j);
        yy[0] = (unsigned char)c;
        mtfv[nmtf++] = (unsigned short)(j + 1);
        freq[j + 1]++;
    }
    mtfv[nmtf++] = (unsigned short)eob;
    freq[eob]++;
    ngroups = nmtf < 200 ? 2 : nmtf < 600 ? 3 : nmtf < 1200 ? 4 : nmtf < 2400 ? 5 : 6;
    nsel = (nmtf + GSIZE - 1) / GSIZE;
    sel = xmalloc((size_t)nsel + 1);
    /* start with tables that each favour a slice of the alphabet */
    {
        int remaining = nmtf, gs = 0, ge;
        for (t = ngroups; t > 0; t--) {
            int target = remaining / t, sum = 0;
            ge = gs - 1;
            while (sum < target && ge < alpha - 1)
                sum += (int)freq[++ge];
            if (ge > gs && t != ngroups && t != 1 && ((ngroups - t) % 2 == 1))
                sum -= (int)freq[ge--];
            for (i = 0; i < alpha; i++)
                len[t - 1][i] = (unsigned char)(i >= gs && i <= ge ? 0 : 15);
            gs = ge + 1;
            remaining -= sum;
        }
    }
    for (iter = 0; iter < 4; iter++) {
        memset(rfreq, 0, sizeof rfreq);
        for (i = 0, j = 0; i < nmtf; i += GSIZE, j++) {
            int end = i + GSIZE < nmtf ? i + GSIZE : nmtf, best = 0, k;
            unsigned long bestcost = ~0ul;
            for (t = 0; t < ngroups; t++) {
                unsigned long cost = 0;
                for (k = i; k < end; k++)
                    cost += len[t][mtfv[k]];
                if (cost < bestcost) {
                    bestcost = cost;
                    best = t;
                }
            }
            sel[j] = (unsigned char)best;
            for (k = i; k < end; k++)
                rfreq[best][mtfv[k]]++;
        }
        for (t = 0; t < ngroups; t++) {
            for (i = 0; i < alpha; i++)
                rfreq[t][i]++;
            box_huff_lengths(rfreq[t], alpha, 17, len[t]);
        }
    }
    for (t = 0; t < ngroups; t++)
        assign_codes(len[t], alpha, code[t]);
    /* the block */
    bw(24, 0x314159);
    bw(24, 0x265359);
    bw(32, crc);
    bw(1, 0);
    bw(24, (unsigned long)orig);
    for (i = 0; i < 16; i++) {
        int any = 0;
        for (j = 0; j < 16; j++)
            any |= inuse[i * 16 + j];
        bw(1, (unsigned long)any);
    }
    for (i = 0; i < 16; i++) {
        int any = 0;
        for (j = 0; j < 16; j++)
            any |= inuse[i * 16 + j];
        if (any)
            for (j = 0; j < 16; j++)
                bw(1, (unsigned long)inuse[i * 16 + j]);
    }
    bw(3, (unsigned long)ngroups);
    bw(15, (unsigned long)nsel);
    {
        unsigned char order[MAXGROUPS];
        for (t = 0; t < ngroups; t++)
            order[t] = (unsigned char)t;
        for (i = 0; i < nsel; i++) {
            for (j = 0; order[j] != sel[i]; j++)
                ;
            for (t = 0; t < j; t++)
                bw(1, 1);
            bw(1, 0);
            memmove(order + 1, order, (size_t)j);
            order[0] = sel[i];
        }
    }
    for (t = 0; t < ngroups; t++) {
        int cur = len[t][0];
        bw(5, (unsigned long)cur);
        for (i = 0; i < alpha; i++) {
            while (cur < len[t][i]) {
                bw(2, 2);
                cur++;
            }
            while (cur > len[t][i]) {
                bw(2, 3);
                cur--;
            }
            bw(1, 0);
        }
    }
    for (i = 0; i < nmtf; i++) {
        t = sel[i / GSIZE];
        bw(len[t][mtfv[i]], code[t][mtfv[i]]);
    }
    free(sel);
    free(mtfv);
    free(bwt);
    free(sa);
}

static void bz_enc(ZIn *in, ZOut *out, int level)
{
    size_t max, bn_ = 0;
    unsigned char *blk, run[255];
    unsigned long combined = 0, crc = 0xffffffffUL;
    int c, cur = -1, nrun = 0;
    if (level < 1)
        level = 1;
    max = (size_t)level * 100000 - 19;
    blk = xmalloc(max + 8);
    bzout = out;
    bzbits = 0;
    bzcount = 0;
    bw(8, 'B');
    bw(8, 'Z');
    bw(8, 'h');
    bw(8, (unsigned long)('0' + level));
    for (;;) {
        c = zi_byte(in);
        if (c >= 0 && c == cur && nrun < 255) {
            nrun++;
            continue;
        }
        if (nrun) { /* a run of 4 to 255 equal bytes is four of them and a count of the rest */
            if (bn_ + 5 > max) {
                crc = ~crc & 0xffffffffUL;
                combined = ((combined << 1 | combined >> 31) ^ crc) & 0xffffffffUL;
                compress_block(blk, (int)bn_, crc);
                bn_ = 0;
                crc = 0xffffffffUL;
            }
            memset(run, cur, (size_t)nrun);
            crc = bzcrc(crc, run, (size_t)nrun);
            if (nrun >= 4) {
                memset(blk + bn_, cur, 4);
                blk[bn_ + 4] = (unsigned char)(nrun - 4);
                bn_ += 5;
            } else {
                memset(blk + bn_, cur, (size_t)nrun);
                bn_ += (size_t)nrun;
            }
        }
        if (c < 0)
            break;
        cur = c;
        nrun = 1;
    }
    if (bn_) {
        crc = ~crc & 0xffffffffUL;
        combined = ((combined << 1 | combined >> 31) ^ crc) & 0xffffffffUL;
        compress_block(blk, (int)bn_, crc);
    }
    bw(24, 0x177245);
    bw(24, 0x385090);
    bw(32, combined);
    if (bzcount)
        bw(8 - bzcount, 0);
    free(blk);
}

/* ---- the way back */

static ZIn *bzin;
static unsigned long rbits;
static int rcount;

static unsigned long br(int n)
{
    unsigned long v;
    while (rcount < n) {
        rbits = (rbits << 8 | (unsigned long)zi_need(bzin)) & 0xffffffffffUL;
        rcount += 8;
    }
    v = rbits >> (rcount - n) & ((1ul << n) - 1);
    rcount -= n;
    return v;
}

static void bz_dec(ZIn *in, ZOut *out)
{
    unsigned *tt = 0;
    int streams = 0;
    bzin = in;
    for (;;) {
        unsigned long combined = 0, max;
        int c = zi_byte(in), level;
        if (c < 0 && streams)
            break;
        if (c != 'B' || zi_byte(in) != 'Z' || zi_byte(in) != 'h')
            zfail(streams ? "trailing garbage after the compressed data" : "not in bzip2 format");
        level = zi_need(in) - '0';
        if (level < 1 || level > 9)
            zfail("not in bzip2 format");
        max = (unsigned long)level * 100000;
        if (!tt)
            tt = xmalloc(900000 * sizeof *tt);
        rbits = 0;
        rcount = 0;
        for (;;) {
            unsigned long m1 = br(24), m2 = br(24), crc, orig, got = 0xffffffffUL;
            static unsigned char sel[32768], len[MAXGROUPS][258];
            static int limit[MAXGROUPS][22], base[MAXGROUPS][22], perm[MAXGROUPS][258], minlen[MAXGROUPS];
            unsigned char seq[256], yy[256], order[MAXGROUPS];
            int cftab[257], nin = 0, alpha, ngroups, nsel, i, j, t, eob, gleft = 0, g = -1, run = 0, runbit = 1;
            unsigned long n = 0;
            if (m1 == 0x177245 && m2 == 0x385090) {
                if (br(32) != combined)
                    zfail("crc error: the data is damaged");
                break;
            }
            if (m1 != 0x314159 || m2 != 0x265359)
                zfail("bad compressed data");
            crc = br(32);
            if (br(1))
                zfail("a randomised block (bzip2 before 0.9.5): not supported");
            orig = br(24);
            {
                unsigned long used = br(16);
                for (i = 0; i < 16; i++)
                    if (used >> (15 - i) & 1) {
                        unsigned long bits = br(16);
                        for (j = 0; j < 16; j++)
                            if (bits >> (15 - j) & 1)
                                seq[nin++] = (unsigned char)(i * 16 + j);
                    }
            }
            if (!nin)
                zfail("bad compressed data");
            alpha = nin + 2;
            eob = nin + 1;
            ngroups = (int)br(3);
            nsel = (int)br(15);
            if (ngroups < 2 || ngroups > MAXGROUPS || nsel < 1)
                zfail("bad compressed data");
            for (t = 0; t < ngroups; t++)
                order[t] = (unsigned char)t;
            for (i = 0; i < nsel; i++) {
                unsigned char v;
                for (j = 0; br(1); j++)
                    if (j >= ngroups - 1)
                        zfail("bad compressed data");
                v = order[j];
                memmove(order + 1, order, (size_t)j);
                order[0] = v;
                sel[i] = v;
            }
            for (t = 0; t < ngroups; t++) {
                int cur = (int)br(5), vec, lo = 32, hi = 0, pp = 0;
                for (i = 0; i < alpha; i++) {
                    for (;;) {
                        if (cur < 1 || cur > 20)
                            zfail("bad compressed data");
                        if (!br(1))
                            break;
                        cur += br(1) ? -1 : 1;
                    }
                    len[t][i] = (unsigned char)cur;
                    if (cur < lo)
                        lo = cur;
                    if (cur > hi)
                        hi = cur;
                }
                /* the codes in order: limit[l] is the last code of length l, base[l] what takes a code to its place in perm */
                for (i = lo; i <= hi; i++)
                    for (j = 0; j < alpha; j++)
                        if (len[t][j] == i)
                            perm[t][pp++] = j;
                vec = 0;
                pp = 0;
                for (i = lo; i <= hi; i++) {
                    int cnt = 0;
                    for (j = 0; j < alpha; j++)
                        cnt += len[t][j] == i;
                    base[t][i] = pp - vec;
                    vec += cnt;
                    pp += cnt;
                    limit[t][i] = vec - 1;
                    vec <<= 1;
                }
                limit[t][hi + 1] = 0x7fffffff;
                minlen[t] = lo;
            }
            for (i = 0; i < nin; i++)
                yy[i] = (unsigned char)i;
            memset(cftab, 0, sizeof cftab);
            for (;;) {
                int l, code, sym;
                if (gleft == 0) {
                    if (++g >= nsel)
                        zfail("bad compressed data");
                    gleft = GSIZE;
                }
                gleft--;
                t = sel[g];
                l = minlen[t];
                code = (int)br(l);
                while (code > limit[t][l]) {
                    if (++l > 20)
                        zfail("bad compressed data");
                    code = code << 1 | (int)br(1);
                }
                if (code + base[t][l] < 0 || code + base[t][l] >= alpha)
                    zfail("bad compressed data");
                sym = perm[t][code + base[t][l]];
                if (sym <= 1) { /* RUNA, RUNB: a count of the front byte, in a bijective base 2 */
                    if (runbit > 0x200000)
                        zfail("bad compressed data");
                    run += runbit << sym;
                    runbit <<= 1;
                    continue;
                }
                if (run) {
                    unsigned char b = seq[yy[0]];
                    if (n + (unsigned long)run > max)
                        zfail("bad compressed data");
                    cftab[b + 1] += run;
                    while (run--)
                        tt[n++] = b;
                    run = 0;
                    runbit = 1;
                }
                if (sym == eob)
                    break;
                {
                    unsigned char v = yy[sym - 1];
                    memmove(yy + 1, yy, (size_t)(sym - 1));
                    yy[0] = v;
                    if (n >= max)
                        zfail("bad compressed data");
                    cftab[seq[v] + 1]++;
                    tt[n++] = seq[v];
                }
            }
            if (orig >= n)
                zfail("bad compressed data");
            /* undo the sort: tt[i]'s high bits say where the byte after the i-th of the sorted column is */
            for (i = 1; i <= 256; i++)
                cftab[i] += cftab[i - 1];
            {
                unsigned long k, pos;
                int prev = -1, cnt = 0;
                unsigned char one;
                for (k = 0; k < n; k++) {
                    unsigned b = tt[k] & 255;
                    tt[cftab[b]++] |= (unsigned)k << 8;
                }
                pos = tt[orig] >> 8;
                for (k = 0; k < n; k++) {
                    unsigned e = tt[pos];
                    int b = (int)(e & 255);
                    pos = e >> 8;
                    if (cnt == 4) { /* after four equal bytes: how many more of them */
                        int r = b;
                        one = (unsigned char)prev;
                        while (r--) {
                            zo_byte(out, prev);
                            got = bzcrc(got, &one, 1);
                        }
                        cnt = 0;
                        prev = -1;
                        continue;
                    }
                    cnt = b == prev ? cnt + 1 : 1;
                    prev = b;
                    one = (unsigned char)b;
                    zo_byte(out, b);
                    got = bzcrc(got, &one, 1);
                }
            }
            got = ~got & 0xffffffffUL;
            if (got != crc)
                zfail("crc error: the data is damaged");
            combined = ((combined << 1 | combined >> 31) ^ got) & 0xffffffffUL;
        }
        streams++;
    }
    free(tt);
}

const ZCodec bz_codec = { "bzip2", ".bz2", bz_enc, bz_dec, 9, 9, 0 };

int bzip2_main(int argc, char **argv)
{
    return zcodec_main(&bz_codec, argc, argv, !strcmp(argv[0], "bunzip2") || !strcmp(argv[0], "bzcat"), !strcmp(argv[0], "bzcat"));
}
