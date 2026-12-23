/* pe.c - x86-64 Windows executables. The ELF linker lays the program out as for Linux (eld.c, eld_link: two load
   segments at fixed addresses, the ELF header at the start of the first); this writes that image as a PE32+ console
   program at the same addresses. The segments become sections. The only imports are kernel32's GetProcAddress and
   LoadLibraryA, whose addresses the loader puts in __win_iat (libc's winsys.c), which finds everything else by name. */
#include "mcc.h"
#include <string.h>

#define PE_LEAD 0x10000 /* the image starts this far below the first segment (an image base is a multiple of 64 KB) */
#define PE_STACK 0x100000 /* reserved; Windows runs the start and the end of a thread on it, the program has its own (winsys.c) */
#define PE_COMMIT 0x40000 /* there from the first: the code does not probe the stack page by page as a guard page wants */

static u32 g32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u64 g64(const u8 *p) { return (u64)g32(p) | (u64)g32(p + 4) << 32; }
static void p16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void p32(u8 *p, u32 v) { p16(p, v); p16(p + 2, v >> 16); }
static void p64(u8 *p, u64 v) { p32(p, (u32)v); p32(p + 4, (u32)(v >> 32)); }
static u32 up(u32 v, u32 a) { return (v + a - 1) & ~(a - 1); }

static void sect(u8 *h, const char *name, u32 vsize, u32 rva, u32 fsize, u32 off, u32 flags)
{
    memcpy(h, name, strlen(name));
    p32(h + 8, vsize);
    p32(h + 12, rva);
    p32(h + 16, fsize);
    p32(h + 20, off);
    p32(h + 36, flags);
}

/* elf: the image eld_link made; entry and iat: the addresses of its entry point and of __win_iat */
void pe_write(const char *path, const u8 *elf, u64 entry, u64 iat)
{
    static const char hint[] = "\0\0GetProcAddress\0\0\0\0LoadLibraryA\0\0kernel32.dll";
    Buf out;
    u8 idata[160], *o, *h;
    const u8 *seg[2];
    u32 k, n = 0, nph = (u32)elf[56] | (u32)elf[57] << 8, rva[3], fsz[3], msz[3], off[3], at, irva;
    u64 base = 0;
    for (k = 0; k < nph; k++) {
        const u8 *ph = elf + g64(elf + 32) + 56 * k;
        if (g32(ph) == 1 && g64(ph + 40)) {
            if (n == 2)
                die("internal: pe: more than two segments");
            seg[n++] = ph;
        }
    }
    if (n != 2)
        die("internal: pe: a program without data");
    base = g64(seg[0] + 16) - PE_LEAD;
    at = 0x400;
    for (k = 0; k < 2; k++) {
        /* (a segment starts inside a page, as its place in the ELF file asks: the section starts with the page) */
        u32 in = (u32)(g64(seg[k] + 16) & 4095);
        rva[k] = (u32)(g64(seg[k] + 16) - base) - in;
        fsz[k] = up((u32)g64(seg[k] + 32) + in, 512);
        msz[k] = (u32)g64(seg[k] + 40) + in;
        off[k] = at;
        at += fsz[k];
    }
    msz[0] = rva[1] - rva[0]; /* the loader wants no gap between sections */
    irva = rva[2] = up(rva[1] + msz[1], 4096);
    fsz[2] = 512;
    off[2] = at;
    /* the import directory (two entries, the second empty), the lookup table, the names */
    memset(idata, 0, sizeof idata);
    p32(idata, irva + 40);
    p32(idata + 12, irva + 64 + 34);
    p32(idata + 16, (u32)(iat - base));
    p64(idata + 40, irva + 64);
    p64(idata + 48, irva + 64 + 18);
    memcpy(idata + 64, hint, sizeof hint);
    msz[2] = sizeof idata;

    memset(&out, 0, sizeof out);
    buf_zero(&out, off[2] + fsz[2]);
    o = out.p;
    memcpy(o, "MZ", 2);
    p32(o + 60, 64);
    h = o + 64;
    memcpy(h, "PE\0\0", 4);
    p16(h + 4, 0x8664);
    p16(h + 6, 4);
    p16(h + 20, 240);
    p16(h + 22, 0x0023); /* fixed address, executable, addresses above 2 GB */
    h += 24;
    p16(h, 0x20b);
    p32(h + 4, fsz[0]);
    p32(h + 8, fsz[1] + fsz[2]);
    p32(h + 16, (u32)(entry - base));
    p32(h + 20, rva[0]);
    p64(h + 24, base);
    p32(h + 32, 4096);
    p32(h + 36, 512);
    p16(h + 40, 6); /* (6: a console subsystem version of 10 is refused, STATUS_INVALID_IMAGE_FORMAT) */
    p16(h + 48, 6);
    p32(h + 56, up(irva + msz[2], 4096));
    p32(h + 60, 0x400);
    p16(h + 68, 3); /* console */
    p16(h + 70, 0x8100); /* no execution of data; terminal server aware */
    p64(h + 72, PE_STACK);
    p64(h + 80, PE_COMMIT);
    p64(h + 88, 0x100000);
    p64(h + 96, 0x1000);
    p32(h + 108, 16);
    p32(h + 120, irva);
    p32(h + 124, 40);
    h += 240;
    sect(h, ".lead", PE_LEAD - 4096, 4096, 0, 0, 0x40000080UL);
    sect(h + 40, ".text", msz[0], rva[0], fsz[0], off[0], 0x60000020UL);
    sect(h + 80, ".data", msz[1], rva[1], fsz[1], off[1], 0xc0000040UL);
    sect(h + 120, ".idata", msz[2], rva[2], fsz[2], off[2], 0x40000040UL);
    for (k = 0; k < 2; k++)
        memcpy(o + off[k] + (g64(seg[k] + 16) & 4095), elf + g64(seg[k] + 8), (size_t)g64(seg[k] + 32));
    memcpy(o + off[2], idata, sizeof idata);
    os_write_file(path, out.p, out.len, 1);
    buf_free(&out);
}
