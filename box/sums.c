/* md5sum sha1sum sha224sum sha256sum sha384sum sha512sum [-c [--quiet] [--status] [--ignore-missing] [-w]] [-b] [-t] [--tag]
   [FILE...]: the digest and the name of each file, or with -c the files a list of such lines names, each checked against
   its digest (OK / FAILED, status 1 when one fails or cannot be read). */
#include "box.h"

typedef unsigned int u32;
typedef unsigned long long u64;

typedef struct Sum {
    int kind;     /* 0 md5, 1 sha1, 2 sha224, 3 sha256, 4 sha384, 5 sha512 */
    u32 h[8];     /* md5, sha1, sha2-32 */
    u64 H[8];     /* sha2-64 */
    unsigned char buf[128];
    size_t n, block;
    u64 total;
} Sum;

static const char *const sum_names[] = {"md5sum", "sha1sum", "sha224sum", "sha256sum", "sha384sum", "sha512sum"};
static const char *const sum_tags[] = {"MD5", "SHA1", "SHA224", "SHA256", "SHA384", "SHA512"};
static const int sum_len[] = {16, 20, 28, 32, 48, 64};

#define ROL(x, n) (((x) << (n) | (x) >> (32 - (n))) & 0xffffffffu)
#define ROR(x, n) (((x) >> (n) | (x) << (32 - (n))) & 0xffffffffu)
#define ROR64(x, n) ((x) >> (n) | (x) << (64 - (n)))

static void md5_blk(u32 *h, const unsigned char *p)
{
    static const u32 K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
        0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
        0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
        0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
        0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
        0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    u32 w[16], a = h[0], b = h[1], c = h[2], d = h[3], f, t;
    int i, g;
    for (i = 0; i < 16; i++)
        w[i] = (u32)p[4 * i] | (u32)p[4 * i + 1] << 8 | (u32)p[4 * i + 2] << 16 | (u32)p[4 * i + 3] << 24;
    for (i = 0; i < 64; i++) {
        if (i < 16)
            f = (b & c) | (~b & d), g = i;
        else if (i < 32)
            f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
        else if (i < 48)
            f = b ^ c ^ d, g = (3 * i + 5) % 16;
        else
            f = c ^ (b | ~d), g = (7 * i) % 16;
        t = (a + f + K[i] + w[g]) & 0xffffffffu;
        a = d, d = c, c = b;
        b = (b + ROL(t, S[i])) & 0xffffffffu;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
}
static void sha1_blk(u32 *h, const unsigned char *p)
{
    u32 w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f, k, t;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (u32)p[4 * i] << 24 | (u32)p[4 * i + 1] << 16 | (u32)p[4 * i + 2] << 8 | (u32)p[4 * i + 3];
    for (; i < 80; i++) {
        t = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
        w[i] = ROL(t, 1);
    }
    for (i = 0; i < 80; i++) {
        if (i < 20)
            f = (b & c) | (~b & d), k = 0x5a827999;
        else if (i < 40)
            f = b ^ c ^ d, k = 0x6ed9eba1;
        else if (i < 60)
            f = (b & c) | (b & d) | (c & d), k = 0x8f1bbcdc;
        else
            f = b ^ c ^ d, k = 0xca62c1d6;
        t = (ROL(a, 5) + f + e + k + w[i]) & 0xffffffffu;
        e = d, d = c, c = ROL(b, 30), b = a, a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
}
static void sha256_blk(u32 *h, const unsigned char *p)
{
    static const u32 K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
        0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
        0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
        0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    u32 w[64], v[8], t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (u32)p[4 * i] << 24 | (u32)p[4 * i + 1] << 16 | (u32)p[4 * i + 2] << 8 | (u32)p[4 * i + 3];
    for (; i < 64; i++) {
        u32 s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3, s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & 0xffffffffu;
    }
    memcpy(v, h, sizeof v);
    for (i = 0; i < 64; i++) {
        t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
        t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        v[7] = v[6], v[6] = v[5], v[5] = v[4], v[4] = (v[3] + t1) & 0xffffffffu, v[3] = v[2], v[2] = v[1], v[1] = v[0];
        v[0] = (t1 + t2) & 0xffffffffu;
    }
    for (i = 0; i < 8; i++)
        h[i] = (h[i] + v[i]) & 0xffffffffu;
}
static void sha512_blk(u64 *h, const unsigned char *p)
{
    static const u64 K[80] = {
        0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull, 0x59f111f1b605d019ull,
        0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
        0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull,
        0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull, 0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
        0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
        0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
        0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull, 0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull,
        0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
        0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull,
        0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
        0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull, 0xca273eceea26619cull, 0xd186b8c721c0c207ull,
        0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
        0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull,
        0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull};
    u64 w[80], v[8], t1, t2;
    int i, k;
    for (i = 0; i < 16; i++)
        for (w[i] = 0, k = 0; k < 8; k++)
            w[i] = w[i] << 8 | p[8 * i + k];
    for (; i < 80; i++) {
        u64 s0 = ROR64(w[i - 15], 1) ^ ROR64(w[i - 15], 8) ^ w[i - 15] >> 7, s1 = ROR64(w[i - 2], 19) ^ ROR64(w[i - 2], 61) ^ w[i - 2] >> 6;
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(v, h, sizeof v);
    for (i = 0; i < 80; i++) {
        t1 = v[7] + (ROR64(v[4], 14) ^ ROR64(v[4], 18) ^ ROR64(v[4], 41)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
        t2 = (ROR64(v[0], 28) ^ ROR64(v[0], 34) ^ ROR64(v[0], 39)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        v[7] = v[6], v[6] = v[5], v[5] = v[4], v[4] = v[3] + t1, v[3] = v[2], v[2] = v[1], v[1] = v[0], v[0] = t1 + t2;
    }
    for (i = 0; i < 8; i++)
        h[i] += v[i];
}

static void sum_init(Sum *s, int kind)
{
    static const u32 i1[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    static const u32 i224[8] = {0xc1059ed8, 0x367cd507, 0x3070dd17, 0xf70e5939, 0xffc00b31, 0x68581511, 0x64f98fa7, 0xbefa4fa4};
    static const u32 i256[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    static const u64 i384[8] = {0xcbbb9d5dc1059ed8ull, 0x629a292a367cd507ull, 0x9159015a3070dd17ull, 0x152fecd8f70e5939ull,
                                0x67332667ffc00b31ull, 0x8eb44a8768581511ull, 0xdb0c2e0d64f98fa7ull, 0x47b5481dbefa4fa4ull};
    static const u64 i512[8] = {0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
                                0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull};
    memset(s, 0, sizeof *s);
    s->kind = kind;
    s->block = kind >= 4 ? 128 : 64;
    if (kind <= 1)
        memcpy(s->h, i1, sizeof i1);
    else if (kind <= 3)
        memcpy(s->h, kind == 2 ? i224 : i256, sizeof i256);
    else
        memcpy(s->H, kind == 4 ? i384 : i512, sizeof i512);
}
static void sum_block(Sum *s, const unsigned char *p)
{
    switch (s->kind) {
    case 0: md5_blk(s->h, p); break;
    case 1: sha1_blk(s->h, p); break;
    case 2: case 3: sha256_blk(s->h, p); break;
    default: sha512_blk(s->H, p); break;
    }
}
static void sum_update(Sum *s, const unsigned char *p, size_t n)
{
    s->total += n;
    if (s->n) {
        size_t k = s->block - s->n;
        if (k > n)
            k = n;
        memcpy(s->buf + s->n, p, k);
        s->n += k, p += k, n -= k;
        if (s->n < s->block)
            return;
        sum_block(s, s->buf);
        s->n = 0;
    }
    for (; n >= s->block; p += s->block, n -= s->block)
        sum_block(s, p);
    memcpy(s->buf, p, n);
    s->n = n;
}
static void sum_final(Sum *s, unsigned char *out)
{
    u64 bits = s->total * 8;
    size_t lenbytes = s->block == 128 ? 16 : 8;
    int i, k;
    s->buf[s->n++] = 0x80;
    if (s->n > s->block - lenbytes) {
        memset(s->buf + s->n, 0, s->block - s->n);
        sum_block(s, s->buf);
        s->n = 0;
    }
    memset(s->buf + s->n, 0, s->block - s->n);
    for (i = 0; i < 8; i++)
        s->buf[s->kind == 0 ? s->block - 8 + (size_t)i : s->block - 1 - (size_t)i] = (unsigned char)(bits >> (8 * i));
    sum_block(s, s->buf);
    if (s->kind == 0)
        for (i = 0; i < 4; i++)
            for (k = 0; k < 4; k++)
                out[4 * i + k] = (unsigned char)(s->h[i] >> (8 * k));
    else if (s->kind <= 3)
        for (i = 0; i < 8; i++)
            for (k = 0; k < 4; k++) {
                if (4 * i + k < sum_len[s->kind])
                    out[4 * i + k] = (unsigned char)(s->h[i] >> (24 - 8 * k));
            }
    else
        for (i = 0; i < 8; i++)
            for (k = 0; k < 8; k++)
                if (8 * i + k < sum_len[s->kind])
                    out[8 * i + k] = (unsigned char)(s->H[i] >> (56 - 8 * k));
}
/* the digest of a file as hexadecimal digits: 0, or -1 with errno */
static int sum_file(int kind, const char *name, char *hex)
{
    int fd = strcmp(name, "-") ? open(name, O_RDONLY) : 0, i;
    static unsigned char *buf;
    unsigned char out[64];
    struct stat st;
    Sum s;
    long r;
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        close(fd);
        errno = EISDIR;
        return -1;
    }
    if (!buf)
        buf = xmalloc(1 << 18);
    sum_init(&s, kind);
    while ((r = read(fd, buf, 1 << 18)) != 0) {
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            int e = errno;
            if (fd)
                close(fd);
            errno = e;
            return -1;
        }
        sum_update(&s, buf, (size_t)r);
    }
    if (fd)
        close(fd);
    sum_final(&s, out);
    for (i = 0; i < sum_len[kind]; i++)
        sprintf(hex + 2 * i, "%02x", out[i]);
    return 0;
}

int sums_main(int argc, char **argv)
{
    const char *me = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    int kind, i, check = 0, quiet = 0, status = 0, missing_ok = 0, warnbad = 0, tag = 0, st = 0, nfiles = 0, only_ops = 0, binary = 0;
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files), hex[129];
    for (kind = 0; kind < 6 && strcmp(me, sum_names[kind]); kind++) {}
    if (kind == 6)
        kind = 3;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only_ops || a[0] != '-' || !a[1])
            files[nfiles++] = argv[i];
        else if (!strcmp(a, "--"))
            only_ops = 1;
        else if (!strcmp(a, "--check"))
            check = 1;
        else if (!strcmp(a, "--quiet"))
            quiet = 1;
        else if (!strcmp(a, "--status"))
            status = 1;
        else if (!strcmp(a, "--ignore-missing"))
            missing_ok = 1;
        else if (!strcmp(a, "--warn"))
            warnbad = 1;
        else if (!strcmp(a, "--strict"))
            warnbad = 2;
        else if (!strcmp(a, "--tag"))
            tag = 1;
        else if (!strcmp(a, "--binary"))
            binary = 1;
        else if (!strcmp(a, "--text") || !strcmp(a, "--zero")) {
        } else if (a[1] == '-')
            die("unknown option %s", a);
        else
            for (p = a + 1; *p; p++) {
                if (*p == 'c')
                    check = 1;
                else if (*p == 'w')
                    warnbad = 1;
                else if (*p == 'b')
                    binary = 1;
                else if (*p != 't')
                    die("unknown option -%c", *p);
            }
    }
    if (!nfiles)
        files[nfiles++] = (char *)"-";
    if (!check) {
        for (i = 0; i < nfiles; i++) {
            if (sum_file(kind, files[i], hex) < 0) {
                warn("%s: %s", files[i], strerror(errno));
                st = 1;
            } else if (tag)
                printf("%s (%s) = %s\n", sum_tags[kind], files[i], hex);
            else
                printf("%s %c%s\n", hex, binary ? '*' : ' ', files[i]);
        }
        return st;
    }
    for (i = 0; i < nfiles; i++) {
        FILE *f = strcmp(files[i], "-") ? fopen(files[i], "r") : stdin;
        Buf line;
        long bad = 0, unread = 0, malformed = 0, good = 0, lineno = 0;
        if (!f) {
            warn("%s: %s", files[i], strerror(errno));
            st = 1;
            continue;
        }
        memset(&line, 0, sizeof line);
        while (readline(f, &line)) {
            char *l = line.s, *name = 0, *want = 0;
            size_t dl = (size_t)sum_len[kind] * 2, n = line.n, k;
            lineno++;
            if (n && l[n - 1] == '\r')
                l[--n] = 0;
            if (!n || l[0] == '#')
                continue;
            if (!strncmp(l, sum_tags[kind], strlen(sum_tags[kind])) && l[strlen(sum_tags[kind])] == ' ' && l[strlen(sum_tags[kind]) + 1] == '(') {
                /* the BSD way: SHA256 (name) = digest */
                char *close = strrchr(l, ')');
                if (close && !strncmp(close, ") = ", 4) && strlen(close + 4) == dl) {
                    name = l + strlen(sum_tags[kind]) + 2;
                    *close = 0;
                    want = close + 4;
                }
            } else if (n > dl + 2 && l[dl] == ' ' && (l[dl + 1] == ' ' || l[dl + 1] == '*')) {
                want = l;
                l[dl] = 0;
                name = l + dl + 2;
            } else if (n > dl + 1 && l[dl] == ' ') { /* (one space: some tools write that) */
                want = l;
                l[dl] = 0;
                name = l + dl + 1;
            }
            for (k = 0; want && k < dl; k++)
                if (!isxdigit((unsigned char)want[k]))
                    want = 0;
            if (!want || !name || !*name) {
                malformed++;
                if (warnbad)
                    warn("%s: %ld: improperly formatted %s checksum line", files[i], lineno, sum_tags[kind]);
                continue;
            }
            if (sum_file(kind, name, hex) < 0) {
                if (errno == ENOENT && missing_ok)
                    continue;
                fflush(stdout);
                warn("%s: %s", name, strerror(errno));
                if (!status)
                    printf("%s: FAILED open or read\n", name);
                unread++;
                continue;
            }
            for (k = 0; k < dl; k++)
                want[k] = (char)tolower((unsigned char)want[k]);
            if (strcmp(want, hex)) {
                bad++;
                if (!status)
                    printf("%s: FAILED\n", name);
            } else {
                good++;
                if (!status && !quiet)
                    printf("%s: OK\n", name);
            }
        }
        if (f != stdin)
            fclose(f);
        fflush(stdout);
        if (!good && !bad && !unread) {
            warn("%s: no properly formatted checksum lines found", files[i]);
            st = 1;
        }
        if (!status) {
            if (malformed && (good || bad || unread))
                warn("WARNING: %ld line%s improperly formatted", malformed, malformed == 1 ? " is" : "s are");
            if (unread)
                warn("WARNING: %ld listed file%s could not be read", unread, unread == 1 ? "" : "s");
            if (bad)
                warn("WARNING: %ld computed checksum%s did NOT match", bad, bad == 1 ? "" : "s");
        }
        if (bad || unread || (malformed && warnbad == 2))
            st = 1;
    }
    return st;
}
