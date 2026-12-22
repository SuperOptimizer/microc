/* tests/fakefw.h - firmware for the card in fakecard.c: files as NVIDIA's are, with noise in them. */
#ifndef FAKEFW_H
#define FAKEFW_H
#include "../gsp.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
static void noise(gsp_u8 *p, size_t n, gsp_u32 seed) { for (size_t i = 0; i < n; i++) seed = seed * 1103515245 + 12345, p[i] = (gsp_u8)(seed >> 16); }
struct sec { const char *name; const void *p; size_t n; };
static int elf(const char *path, int c64, const struct sec *s, int n) /* its sections, and one with the names */
{
    FILE *f = fopen(path, "wb");
    if (!f) return perror(path), -1;
    char names[512] = "";
    gsp_u32 nl = 1, one = c64 ? 64 : 40, hd = c64 ? 64 : 52;
    gsp_u8 h[64] = "\177ELF";
    gsp_u64 at = hd, tab;
    fwrite(h, 1, hd, f);
    gsp_u8 t[10][64] = {{0}};
    for (int i = 0; i <= n; i++) {
        const char *nm = i < n ? s[i].name : ".shstrtab";
        gsp_u32 k = nl, type = i < n ? 1 : 3;
        strcpy(names + nl, nm), nl += (gsp_u32)strlen(nm) + 1;
        const void *p = i < n ? s[i].p : names;
        gsp_u64 len = i < n ? s[i].n : nl;
        gsp_u8 *e = t[i + 1];
        memcpy(e, &k, 4), memcpy(e + 4, &type, 4);
        if (c64) memcpy(e + 0x18, &at, 8), memcpy(e + 0x20, &len, 8);
        else memcpy(e + 0x10, &at, 4), memcpy(e + 0x14, &len, 4);
        fwrite(p, 1, len, f), at += len;
    }
    while (at % 8) fputc(0, f), at++;
    tab = at;
    for (int i = 0; i < n + 2; i++) fwrite(t[i], 1, one, f);
    h[4] = c64 ? 2 : 1, h[5] = h[6] = 1;
    memcpy(h + (c64 ? 0x28 : 0x20), &tab, c64 ? 8 : 4);
    h[c64 ? 0x34 : 0x28] = (gsp_u8)hd, h[c64 ? 0x3a : 0x2e] = (gsp_u8)one, h[c64 ? 0x3c : 0x30] = (gsp_u8)(n + 2), h[c64 ? 0x3e : 0x32] = (gsp_u8)(n + 1);
    fseek(f, 0, SEEK_SET), fwrite(h, 1, hd, f);
    return fclose(f);
}
static int firmware(const char *dir, const char *ver) /* an image of more pages than one list holds; no part is whole pages */
{
    enum { IMAGE = 700 * 4096 + 123, FMC = 150 * 1024 + 17, BOOT = 66 * 1024 + 8 };
    static gsp_u8 image[IMAGE], fmc[FMC], boot[BOOT + 200], sig[4096], hash[48], key[97], fsig[96];
    char path[600];
    noise(image, IMAGE, 1), noise(fmc, FMC, 2), noise(boot + 108, BOOT, 3), noise(sig, sizeof sig, 4), noise(hash, 48, 5), noise(key, 97, 6), noise(fsig, 96, 7);
    fmc[FMC - 1] = 9;
    const struct sec g[] = {{".fwimage", image, IMAGE}, {".fwversion", ver, 8}, {".fwsignature_ga10x", fmc, 4096}, {".fwsignature_gb20x", sig, 4096}},
                     m[] = {{"hash", hash, 48}, {"signature", fsig, 96}, {"publickey", key, 97}, {"image", fmc, FMC}};
    struct gsp_bin h = {0x10de, 1, BOOT + 108, 24, 108, BOOT};
    struct gsp_ucode u = {.version = 5, .manifest = 2560, .manifest_size = 2560, .data = 43008, .data_size = 2560, .code = 45568, .code_size = 1000};
    memcpy(boot, &h, sizeof h), memcpy(boot + 24, &u, sizeof u);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/gsp-%s.bin", dir, ver);
    if (elf(path, 1, g, 4)) return -1;
    snprintf(path, sizeof path, "%s/fmc-%s.bin", dir, ver);
    if (elf(path, 0, m, 4)) return -1;
    snprintf(path, sizeof path, "%s/bootloader-%s.bin", dir, ver);
    FILE *f = fopen(path, "wb");
    return !f || fwrite(boot, 1, BOOT + 108, f) != BOOT + 108 || fclose(f);
}

/* ---- the same as tinygrad does ---- */
struct root { gsp_u32 client, pid; char name[100]; gsp_u32 pad; gsp_u64 info; };
struct device { gsp_u32 id, share, target[2], flags, pad; gsp_u64 va[3]; gsp_u32 mode, pad2; };
#endif
