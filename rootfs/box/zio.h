/* zio.h: what the compressors and archivers share (gzip.c, bzip2.c, zstd.c, xz.c, zip.c, tar.c): input and output
   that pass through in pieces, so a file of any size takes the same memory; the window a decompressor copies its
   matches from; CRC-32; and the command line that gzip, zstd, xz and bzip2 have in common. */
#ifndef BOX_ZIO_H
#define BOX_ZIO_H
#include "box.h"

typedef unsigned long zu64; /* 64 bits on every machine mbox is built for (zio.c checks) */
typedef unsigned int zu32;
typedef unsigned char zu8;

#define ZBUF 65536
#define ZBACK 16 /* bytes that can always be given back (zi_unget) */

typedef struct ZIn {
    int fd;
    zu8 buf[ZBACK + ZBUF]; /* the data is from buf[ZBACK]; in front of it, the last bytes of the piece before */
    size_t pos, n;
    zu64 base;         /* the place in the input of buf[ZBACK] */
    zu64 left;         /* with bounded: how many more may be read into buf */
    size_t hidden;     /* with bounded: where the data in buf really ends, if beyond n */
    int bounded, eof;
} ZIn;

typedef struct ZOut {
    int fd; /* -1: nowhere (a test, a listing) */
    zu8 buf[ZBUF];
    size_t n;
    zu64 total;
    zu32 crc; /* CRC-32 of everything written, kept when want_crc */
    int want_crc;
    void (*sum)(void *ctx, const zu8 *p, size_t n); /* another checksum over what is written, if set */
    void *ctx;
} ZOut;

/* the last `size` bytes a decompressor has produced, which its matches copy from; what leaves it goes to out */
typedef struct ZWin {
    zu8 *buf;
    size_t size, pos, flushed;
    zu64 total;
    ZOut *out;
} ZWin;

void zfail(const char *msg); /* says it and leaves with 1 */
extern const char *zfail_unlink; /* a file being written that must not stay behind when that happens, if set */
ZIn *zi_open(int fd);
int zi_fill(ZIn *z); /* 0 at the end */
#define zi_byte(z) ((z)->pos < (z)->n ? (int)(z)->buf[(z)->pos++] : zi_slow(z)) /* -1 at the end */
int zi_slow(ZIn *z);
int zi_need(ZIn *z);                         /* a byte, or the end is an error */
size_t zi_read(ZIn *z, void *p, size_t n);   /* as many as there are */
void zi_must(ZIn *z, void *p, size_t n);     /* all of them, or the end is an error */
void zi_unget(ZIn *z, size_t n);             /* give back the last n (<= ZBACK) bytes taken */
zu64 zi_pos(ZIn *z);                         /* bytes taken */
void zi_bound(ZIn *z, zu64 n);               /* from here, only n more bytes are there */
void zi_unbound(ZIn *z);
void zi_seek(ZIn *z, zu64 off);                /* go on from that place in the file */

ZOut *zo_open(int fd);
void zo_write(ZOut *z, const void *p, size_t n);
#define zo_byte(z, c) ((z)->n < ZBUF ? (void)((z)->buf[(z)->n++] = (zu8)(c)) : zo_slow(z, c))
void zo_slow(ZOut *z, int c);
void zo_flush(ZOut *z);
void zo_le(ZOut *z, zu64 v, int bytes); /* little-endian */

void zw_init(ZWin *w, size_t size, ZOut *out);
#define zw_byte(w, c) ((w)->buf[(w)->pos++] = (zu8)(c), (w)->total++, (w)->pos == (w)->size ? zw_flush(w) : (void)0)
void zw_copy(ZWin *w, size_t dist, size_t len); /* a match: dist must not reach before the data (the caller checks) */
void zw_put(ZWin *w, const zu8 *p, size_t n);
void zw_flush(ZWin *w);
void zw_free(ZWin *w);

zu32 zcrc32(zu32 crc, const zu8 *p, size_t n); /* start with 0 */

typedef struct ZXxh { /* XXH64 of what is given piece by piece */
    zu64 v[4], total;
    zu8 mem[32];
    size_t n;
} ZXxh;
void zxxh_init(ZXxh *x);
void zxxh_update(void *ctx, const zu8 *p, size_t n);
zu64 zxxh_final(ZXxh *x);

/* a format: its coders run from one descriptor to the other until the input ends, and leave by zfail() on bad data */
typedef struct ZCodec {
    const char *name, *suffix;
    void (*enc)(ZIn *in, ZOut *out, int level);
    void (*dec)(ZIn *in, ZOut *out);
    int level, maxlevel, keep; /* the default and the highest level; keep: the source stays unless --rm (zstd) */
} ZCodec;
extern const ZCodec gz_codec, bz_codec, zst_codec, xz_codec;
const ZCodec *zcodec_magic(const zu8 *p, size_t n); /* which format begins so, or 0 */
const ZCodec *zcodec_suffix(const char *name);      /* which format a file of this name is in, or 0 */
int zcodec_run(const ZCodec *c, int in, int out, int decompress, int level); /* 0; a failure leaves the process */
int zcodec_main(const ZCodec *c, int argc, char **argv, int decompress, int tostdout);

/* raw deflate, for gzip and zip: both go on to the end of the input (inflate: of the deflate stream) */
void box_deflate(ZIn *in, ZOut *out, int level, zu32 *crc, zu64 *size);
void box_inflate(ZIn *in, ZOut *out);
/* SHA-256, for xz */
void box_sha256_block(unsigned int *h, const unsigned char *p); /* text.c: one 64-byte block into the state */
#endif
