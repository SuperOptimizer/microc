/* microbuild oci TAR DIR NAME ARCH [KEY=VALUE ...]: a root file system's tar made an OCI image layout, the action
   rootfs_image runs after its builder. DIR (made new): oci-layout, index.json, blobs/sha256/<config, manifest,
   layer>, and DIR/<NAME>.tar.zst, a link to the layer. The layer is TAR compressed with zstd at level 19 on one
   thread, so the same tar gives the same bytes (and the same digests) wherever this binary runs; this binary is
   the action's tool, so its identity is in the action's key. KEY=VALUE: the manifest's annotations (the lock hash). */
#include "mb.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

static int put_blob(const char *dir, const void *p, size_t n, char hx[65]) {
    dig_hex(sha_buf(p, n), hx);
    char *path = fmt("%s/blobs/sha256/%s", dir, hx);
    int r = writefile_atomic(path, p, n, 0644);
    free(path);
    return r;
}

/* TAR to OUT compressed; the digests of the tar (the diff_id) and of OUT (the layer), and OUT's size */
static int compress(const char *tar, const char *out, char diff[65], char layer[65], long long *size) {
    FILE *in = fopen(tar, "rb"), *o = fopen(out, "wb");
    if (!in || !o) {
        if (in) fclose(in);
        if (o) fclose(o);
        return -1;
    }
    ZSTD_CCtx *cx = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(cx, ZSTD_c_compressionLevel, 19);
    ZSTD_CCtx_setParameter(cx, ZSTD_c_checksumFlag, 1);
    ZSTD_CCtx_setParameter(cx, ZSTD_c_nbWorkers, 0);
    size_t ib = ZSTD_CStreamInSize(), ob = ZSTD_CStreamOutSize();
    char *ibuf = xmalloc(ib), *obuf = xmalloc(ob);
    Sha su, sc;
    sha_init(&su);
    sha_init(&sc);
    *size = 0;
    int r = 0;
    for (;;) {
        size_t n = fread(ibuf, 1, ib, in);
        sha_update(&su, ibuf, n);
        int last = n < ib;
        ZSTD_inBuffer ip = {ibuf, n, 0};
        int done = 0;
        while (!done) {
            ZSTD_outBuffer op = {obuf, ob, 0};
            size_t left = ZSTD_compressStream2(cx, &op, &ip, last ? ZSTD_e_end : ZSTD_e_continue);
            if (ZSTD_isError(left)) {
                r = -1;
                break;
            }
            sha_update(&sc, obuf, op.pos);
            if (fwrite(obuf, 1, op.pos, o) != op.pos) r = -1;
            *size += (long long)op.pos;
            done = last ? left == 0 : ip.pos == ip.size;
        }
        if (r || last) break;
    }
    if (ferror(in)) r = -1;
    fclose(in);
    if (fclose(o)) r = -1;
    ZSTD_freeCCtx(cx);
    free(ibuf);
    free(obuf);
    dig_hex(sha_final(&su), diff);
    dig_hex(sha_final(&sc), layer);
    return r;
}

int oci_main(int argc, char **argv) {
    if (argc < 4) {
        fputs("usage: microbuild oci TAR DIR NAME ARCH [KEY=VALUE ...]\n", stderr);
        return 2;
    }
    const char *tar = argv[0], *dir = argv[1], *name = argv[2], *arch = argv[3];
    char *bl = fmt("%s/blobs/sha256", dir);
    if (mkdirs(bl)) {
        fprintf(stderr, "microbuild oci: cannot make %s\n", bl);
        return 1;
    }
    char diff[65], layer[65];
    long long lsize;
    char *tmp = fmt("%s/layer.tmp", bl);
    if (compress(tar, tmp, diff, layer, &lsize)) {
        fprintf(stderr, "microbuild oci: cannot compress %s: %s\n", tar, strerror(errno));
        return 1;
    }
    char *lp = fmt("%s/%s", bl, layer);
    if (rename(tmp, lp)) return 1;
    Buf cfg = {0};
    bprintf(&cfg, "{\"architecture\":\"%s\",\"os\":\"linux\",\"config\":{\"Env\":[\"PATH=/usr/bin:/bin\"]},"
                  "\"rootfs\":{\"type\":\"layers\",\"diff_ids\":[\"sha256:%s\"]}}", arch, diff);
    char ch[65];
    if (put_blob(dir, cfg.p, cfg.n, ch)) return 1;
    Buf man = {0};
    bprintf(&man, "{\"schemaVersion\":2,\"mediaType\":\"application/vnd.oci.image.manifest.v1+json\","
                  "\"config\":{\"mediaType\":\"application/vnd.oci.image.config.v1+json\",\"digest\":\"sha256:%s\",\"size\":%zu},"
                  "\"layers\":[{\"mediaType\":\"application/vnd.oci.image.layer.v1.tar+zstd\",\"digest\":\"sha256:%s\",\"size\":%lld}]",
            ch, cfg.n, layer, lsize);
    if (argc > 4) {
        bprintf(&man, ",\"annotations\":{");
        for (int i = 4; i < argc; i++) {
            const char *eq = strchr(argv[i], '=');
            if (!eq) continue;
            bprintf(&man, "%s\"%.*s\":\"%s\"", i > 4 ? "," : "", (int)(eq - argv[i]), argv[i], eq + 1);
        }
        bprintf(&man, "}");
    }
    bprintf(&man, "}");
    char mh[65];
    if (put_blob(dir, man.p, man.n, mh)) return 1;
    Buf idx = {0};
    bprintf(&idx, "{\"schemaVersion\":2,\"mediaType\":\"application/vnd.oci.image.index.v1+json\",\"manifests\":[{\"mediaType\":"
                  "\"application/vnd.oci.image.manifest.v1+json\",\"digest\":\"sha256:%s\",\"size\":%zu,"
                  "\"platform\":{\"architecture\":\"%s\",\"os\":\"linux\"},\"annotations\":{\"org.opencontainers.image.ref.name\":\"%s\"}}]}\n",
            mh, man.n, arch, name);
    char *ip = fmt("%s/index.json", dir), *ol = fmt("%s/oci-layout", dir), *zl = fmt("%s/%s.tar.zst", dir, name),
         *zt = fmt("blobs/sha256/%s", layer);
    static const char layout[] = "{\"imageLayoutVersion\":\"1.0.0\"}\n";
    if (writefile_atomic(ip, idx.p, idx.n, 0644) || writefile_atomic(ol, layout, sizeof layout - 1, 0644)) return 1;
    unlink(zl);
    if (symlink(zt, zl)) return 1;
    printf("%s: layer sha256:%s (%lld bytes), manifest sha256:%s\n", name, layer, lsize, mh);
    return 0;
}
