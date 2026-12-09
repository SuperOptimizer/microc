/* pg_elf.c - a program as an HSA code object (version 5, what ROCm's tools read: llvm-readelf --notes, llvm-objdump
   -d) and back.

   The file is a shared object for e_machine EM_AMDGPU: each kernel's code in .text (256-byte aligned) under its name
   (STT_FUNC), its kernel descriptor in .rodata under NAME.kd (STT_OBJECT, 64 bytes; kernel_code_entry_byte_offset
   from the descriptor to the code), the dynamic symbol table, a SysV hash and .dynamic as a loader wants them, and two
   notes: NT_AMDGPU_METADATA (the "AMDGPU" note: amdhsa.version, amdhsa.target, amdhsa.kernels in MessagePack) and an
   "MCUDA" note with what only this loader knows (pg_save's blob without the code: the parameters' offsets, the hidden
   arguments, local memory, the device globals). pg_load takes this or the bare blob. */
#include "pgi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int pg_save_blob(const struct pg_program *p, unsigned char **out, size_t *size, int code);

struct ob { unsigned char *b; size_t n, cap; };
static void oput(struct ob *o, const void *p, size_t n)
{
    if (o->n + n > o->cap) {
        o->cap = (o->n + n) * 2 + 4096;
        o->b = (unsigned char *)realloc(o->b, o->cap);
    }
    if (p)
        memcpy(o->b + o->n, p, n);
    else
        memset(o->b + o->n, 0, n);
    o->n += n;
}
static void oalign(struct ob *o, size_t a) { oput(o, 0, (a - o->n % a) % a); }
static void o8(struct ob *o, unsigned x) { unsigned char c = (unsigned char)x; oput(o, &c, 1); }
static void o16(struct ob *o, unsigned x) { unsigned short v = (unsigned short)x; oput(o, &v, 2); }
static void o32(struct ob *o, unsigned x) { oput(o, &x, 4); }
static void o64(struct ob *o, unsigned long long x) { oput(o, &x, 8); }

/* MessagePack, the little of it the metadata needs */
static void mstr(struct ob *o, const char *s)
{
    size_t n = strlen(s);
    if (n < 32)
        o8(o, 0xa0 | (unsigned)n);
    else
        o8(o, 0xd9), o8(o, (unsigned)n);
    oput(o, s, n);
}
static void muint(struct ob *o, unsigned long long v)
{
    if (v < 128)
        o8(o, (unsigned)v);
    else {
        unsigned char b[4];
        o8(o, 0xce);
        b[0] = (unsigned char)(v >> 24), b[1] = (unsigned char)(v >> 16), b[2] = (unsigned char)(v >> 8), b[3] = (unsigned char)v;
        oput(o, b, 4);
    }
}
static void mmap(struct ob *o, unsigned n) { o8(o, n < 16 ? 0x80 | n : 0xde), n < 16 ? (void)0 : (o8(o, n >> 8), o8(o, n & 255)); }
static void marr(struct ob *o, unsigned n) { o8(o, n < 16 ? 0x90 | n : 0xdc), n < 16 ? (void)0 : (o8(o, n >> 8), o8(o, n & 255)); }

/* e_flags: EF_AMDGPU_MACH_* and the code object v4+ feature fields */
static unsigned mach_of(unsigned gfxv)
{
    switch (gfxv) {
    case 90400: return 0x40;
    case 90401: return 0x4b;
    case 90402: return 0x4c | 0x100 | 0x400; /* gfx942: XNACK any, SRAMECC any */
    case 90500: return 0x4f | 0x100 | 0x400;
    case 100300: return 0x36;
    case 100301: return 0x37;
    case 100302: return 0x38;
    case 100303: return 0x39;
    case 100304: return 0x3e;
    case 100305: return 0x3d;
    case 100306: return 0x45;
    case 110000: return 0x41;
    case 110001: return 0x46;
    case 110002: return 0x47;
    case 110003: return 0x44;
    case 120000: return 0x48;
    case 120001: return 0x4e;
    }
    return 0;
}

static const char *target_name(unsigned gfxv, char *b, size_t n)
{
    snprintf(b, n, "amdgcn-amd-amdhsa--gfx%u%u%x%s", gfxv / 10000, gfxv / 100 % 100, gfxv % 100, gfxv / 100 == 904 || gfxv / 100 == 905 ? ":sramecc+:xnack-" : "");
    return b;
}

static void note(struct ob *o, const char *name, unsigned type, const unsigned char *d, size_t n)
{
    size_t nl = strlen(name) + 1;
    o32(o, (unsigned)nl), o32(o, (unsigned)n), o32(o, type);
    oput(o, name, nl);
    oalign(o, 4);
    oput(o, d, n);
    oalign(o, 4);
}

static void sym(struct ob *o, unsigned name, unsigned char info, unsigned char other, unsigned shndx, unsigned long long v, unsigned long long size)
{
    o32(o, name), o8(o, info), o8(o, other), o16(o, shndx), o64(o, v), o64(o, size);
}
static void shdr(struct ob *o, unsigned name, unsigned type, unsigned long long flags, unsigned long long addr, unsigned long long off,
                 unsigned long long size, unsigned link, unsigned info, unsigned long long align, unsigned long long entsize)
{
    o32(o, name), o32(o, type), o64(o, flags), o64(o, addr), o64(o, off), o64(o, size), o32(o, link), o32(o, info), o64(o, align), o64(o, entsize);
}
static void phdr(struct ob *o, unsigned type, unsigned flags, unsigned long long off, unsigned long long size, unsigned long long align)
{
    o32(o, type), o32(o, flags), o64(o, off), o64(o, off), o64(o, off), o64(o, size), o64(o, size), o64(o, align);
}

enum { SH_NOTE = 1, SH_DYNSYM, SH_DYNSTR, SH_HASH, SH_RODATA, SH_TEXT, SH_DYNAMIC, SH_SYMTAB, SH_STRTAB, SH_SHSTRTAB, NSH };

int pg_save(const struct pg_program *p, unsigned char **out, size_t *size)
{
    struct ob f = {0, 0, 0}, md = {0, 0, 0}, str = {0, 0, 0}, notes = {0, 0, 0}, syms = {0, 0, 0}, sh = {0, 0, 0};
    unsigned char *blob;
    size_t bn;
    char tn[64];
    int i, j, nsym = 1 + 2 * p->nk;
    unsigned *nmoff = (unsigned *)malloc((size_t)(p->nk + 1) * 2 * sizeof(unsigned));
    unsigned long long *toff = (unsigned long long *)malloc((size_t)(p->nk + 1) * sizeof *toff);
    unsigned long long o_note, o_dynsym, o_dynstr, o_hash, o_rodata, o_text, e_text, o_dyn, o_symtab, o_strtab, o_shstr, o_sh;
    static const char shs[] = "\0.note\0.dynsym\0.dynstr\0.hash\0.rodata\0.text\0.dynamic\0.symtab\0.strtab\0.shstrtab";
    static const unsigned shn[NSH] = {0, 1, 7, 15, 23, 29, 37, 43, 52, 60, 68};
    /* the metadata */
    mmap(&md, 3);
    mstr(&md, "amdhsa.version");
    marr(&md, 2), muint(&md, 1), muint(&md, 2);
    mstr(&md, "amdhsa.target");
    mstr(&md, target_name(p->gfxv, tn, sizeof tn));
    mstr(&md, "amdhsa.kernels");
    marr(&md, (unsigned)p->nk);
    for (i = 0; i < p->nk; i++) {
        const struct pg_kernel *k = &p->k[i];
        char kd[512];
        snprintf(kd, sizeof kd, "%s.kd", k->name);
        mmap(&md, 11);
        mstr(&md, ".name"), mstr(&md, k->name);
        mstr(&md, ".symbol"), mstr(&md, kd);
        mstr(&md, ".kernarg_segment_size"), muint(&md, k->hidden + PG_H_SIZE);
        mstr(&md, ".kernarg_segment_align"), muint(&md, 8);
        mstr(&md, ".group_segment_fixed_size"), muint(&md, k->lds);
        mstr(&md, ".private_segment_fixed_size"), muint(&md, 0);
        mstr(&md, ".wavefront_size"), muint(&md, p->gfxv / 10000 >= 10 ? 32 : 64);
        mstr(&md, ".sgpr_count"), muint(&md, (unsigned)k->nsgpr);
        mstr(&md, ".vgpr_count"), muint(&md, (unsigned)k->nvgpr);
        mstr(&md, ".max_flat_workgroup_size"), muint(&md, k->maxntid ? k->maxntid : 1024);
        mstr(&md, ".args");
        marr(&md, (unsigned)k->nparam + 1);
        for (j = 0; j < k->nparam; j++) {
            mmap(&md, 3);
            mstr(&md, ".offset"), muint(&md, k->poff[j]);
            mstr(&md, ".size"), muint(&md, k->psize[j]);
            mstr(&md, ".value_kind"), mstr(&md, "by_value");
        }
        /* (this loader's own hidden arguments: pg.h) */
        mmap(&md, 3);
        mstr(&md, ".offset"), muint(&md, k->hidden);
        mstr(&md, ".size"), muint(&md, PG_H_SIZE);
        mstr(&md, ".value_kind"), mstr(&md, "hidden_none");
    }
    pg_save_blob(p, &blob, &bn, 0);
    note(&notes, "AMDGPU", 32, md.b, md.n);
    note(&notes, "MCUDA", 1, blob, bn);
    free(blob);
    free(md.b);
    /* the names */
    o8(&str, 0);
    for (i = 0; i < p->nk; i++) {
        nmoff[2 * i] = (unsigned)str.n;
        oput(&str, p->k[i].name, strlen(p->k[i].name) + 1);
        nmoff[2 * i + 1] = (unsigned)str.n;
        oput(&str, p->k[i].name, strlen(p->k[i].name));
        oput(&str, ".kd", 4);
    }
    /* the layout: headers, notes, dynsym, dynstr, hash, rodata | text (a page of its own) | dynamic | the rest */
    oput(&f, 0, 64 + 5 * 56);
    oalign(&f, 4), o_note = f.n, oput(&f, notes.b, notes.n);
    oalign(&f, 8), o_dynsym = f.n, oput(&f, 0, (size_t)nsym * 24);
    o_dynstr = f.n, oput(&f, str.b, str.n);
    oalign(&f, 4), o_hash = f.n;
    o32(&f, 1), o32(&f, (unsigned)nsym), o32(&f, (unsigned)nsym - 1);
    for (i = 0; i < nsym; i++)
        o32(&f, i > 0 ? (unsigned)i - 1 : 0);
    oalign(&f, 64), o_rodata = f.n, oput(&f, 0, (size_t)p->nk * 64);
    oalign(&f, 4096), o_text = f.n;
    for (i = 0; i < p->nk; i++) {
        oalign(&f, 256);
        toff[i] = f.n;
        oput(&f, p->k[i].code + 256, (size_t)p->k[i].size - 256);
    }
    e_text = f.n;
    oalign(&f, 4096), o_dyn = f.n;
    o64(&f, 4), o64(&f, o_hash);              /* DT_HASH */
    o64(&f, 5), o64(&f, o_dynstr);            /* DT_STRTAB */
    o64(&f, 6), o64(&f, o_dynsym);            /* DT_SYMTAB */
    o64(&f, 10), o64(&f, str.n);              /* DT_STRSZ */
    o64(&f, 11), o64(&f, 24);                 /* DT_SYMENT */
    o64(&f, 0), o64(&f, 0);                   /* DT_NULL */
    /* the symbols (the same in .dynsym and .symtab) and the descriptors */
    sym(&syms, 0, 0, 0, 0, 0, 0);
    for (i = 0; i < p->nk; i++) {
        unsigned char kd[64];
        long long eo = (long long)toff[i] - (long long)(o_rodata + 64u * (unsigned)i);
        sym(&syms, nmoff[2 * i], 0x10 | 2, 3, SH_TEXT, toff[i], (unsigned long long)p->k[i].size - 256);   /* GLOBAL FUNC, protected */
        sym(&syms, nmoff[2 * i + 1], 0x10 | 1, 3, SH_RODATA, o_rodata + 64u * (unsigned)i, 64);        /* GLOBAL OBJECT */
        memcpy(kd, p->k[i].code, 64);
        memcpy(kd + 16, &eo, 8);
        memcpy(f.b + o_rodata + 64u * (unsigned)i, kd, 64);
    }
    memcpy(f.b + o_dynsym, syms.b, syms.n);
    oalign(&f, 8), o_symtab = f.n, oput(&f, syms.b, syms.n);
    o_strtab = f.n, oput(&f, str.b, str.n);
    o_shstr = f.n, oput(&f, shs, sizeof shs);
    oalign(&f, 8), o_sh = f.n;
    shdr(&sh, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    shdr(&sh, shn[SH_NOTE], 7, 2, o_note, o_note, notes.n, 0, 0, 4, 0);
    shdr(&sh, shn[SH_DYNSYM], 11, 2, o_dynsym, o_dynsym, syms.n, SH_DYNSTR, 1, 8, 24);
    shdr(&sh, shn[SH_DYNSTR], 3, 2, o_dynstr, o_dynstr, str.n, 0, 0, 1, 0);
    shdr(&sh, shn[SH_HASH], 5, 2, o_hash, o_hash, 4u * (3u + (unsigned)nsym), SH_DYNSYM, 0, 4, 4);
    shdr(&sh, shn[SH_RODATA], 1, 2, o_rodata, o_rodata, 64u * (unsigned)p->nk, 0, 0, 64, 0);
    shdr(&sh, shn[SH_TEXT], 1, 6, o_text, o_text, e_text - o_text, 0, 0, 256, 0);
    shdr(&sh, shn[SH_DYNAMIC], 6, 3, o_dyn, o_dyn, 6 * 16, SH_DYNSTR, 0, 8, 16);
    shdr(&sh, shn[SH_SYMTAB], 2, 0, 0, o_symtab, syms.n, SH_STRTAB, 1, 8, 24);
    shdr(&sh, shn[SH_STRTAB], 3, 0, 0, o_strtab, str.n, 0, 0, 1, 0);
    shdr(&sh, shn[SH_SHSTRTAB], 3, 0, 0, o_shstr, sizeof shs, 0, 0, 1, 0);
    oput(&f, sh.b, sh.n);
    /* the headers */
    {
        struct ob h = {0, 0, 0};
        static const unsigned char id[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 64, 3};
        oput(&h, id, 16);
        o16(&h, 3), o16(&h, 224), o32(&h, 1);            /* ET_DYN, EM_AMDGPU */
        o64(&h, 0), o64(&h, 64), o64(&h, o_sh);           /* entry, phoff, shoff */
        o32(&h, mach_of(p->gfxv));
        o16(&h, 64), o16(&h, 56), o16(&h, 5), o16(&h, 64), o16(&h, NSH), o16(&h, SH_SHSTRTAB);
        phdr(&h, 1, 4, 0, o_rodata + 64u * (unsigned)p->nk, 4096);   /* PT_LOAD R */
        phdr(&h, 1, 5, o_text, e_text - o_text, 4096);              /* PT_LOAD R X */
        phdr(&h, 1, 6, o_dyn, 6 * 16, 4096);                        /* PT_LOAD R W */
        phdr(&h, 2, 6, o_dyn, 6 * 16, 8);                           /* PT_DYNAMIC */
        phdr(&h, 4, 4, o_note, notes.n, 4);                         /* PT_NOTE */
        memcpy(f.b, h.b, h.n);
        free(h.b);
    }
    free(notes.b), free(str.b), free(syms.b), free(sh.b), free(nmoff), free(toff);
    *out = f.b;
    *size = f.n;
    return 1;
}

int pg_load_blob(const unsigned char *b, size_t size, struct pg_program *p);

static unsigned long long g64(const unsigned char *b) { unsigned long long x; memcpy(&x, b, 8); return x; }
static unsigned g32(const unsigned char *b) { unsigned x; memcpy(&x, b, 4); return x; }
static unsigned g16(const unsigned char *b) { return (unsigned)b[0] | (unsigned)b[1] << 8; }

/* an HSA code object of pg_save's: the MCUDA note's blob, each kernel's descriptor and code from its symbols */
int pg_load(const unsigned char *b, size_t size, struct pg_program *p)
{
    unsigned long long shoff;
    unsigned shnum, i, k;
    const unsigned char *blob = 0, *symt = 0, *strt = 0;
    size_t bn = 0, nsym = 0, strn = 0;
    memset(p, 0, sizeof *p);
    if (size >= 16 && !memcmp(b, PG_MAGIC, 8))
        return pg_load_blob(b, size, p);
    if (size < 64 || memcmp(b, "\x7f" "ELF", 4) || b[4] != 2 || g16(b + 18) != 224)
        return 0;
    shoff = g64(b + 40);
    shnum = g16(b + 60);
    if (shoff > size || shnum * 64ull > size - shoff)
        return 0;
    for (i = 0; i < shnum; i++) {
        const unsigned char *s = b + shoff + 64u * i;
        unsigned type = g32(s + 4);
        unsigned long long off = g64(s + 24), sz = g64(s + 32);
        if (off > size || sz > size - off)
            return 0;
        if (type == 7) { /* the notes */
            unsigned long long at = off;
            while (at + 12 <= off + sz) {
                unsigned nl = g32(b + at), dl = g32(b + at + 4), ty = g32(b + at + 8);
                unsigned long long d = at + 12 + ((nl + 3u) & ~3u);
                if (d + dl > off + sz)
                    break;
                if (ty == 1 && nl == 6 && !memcmp(b + at + 12, "MCUDA", 6))
                    blob = b + d, bn = dl;
                at = d + ((dl + 3u) & ~3u);
            }
        } else if (type == 2) { /* .symtab, and its names */
            unsigned link = g32(s + 40);
            const unsigned char *ls = link < shnum ? b + shoff + 64u * link : 0;
            if (!ls || g64(ls + 24) > size || g64(ls + 32) > size - g64(ls + 24))
                return 0;
            symt = b + off, nsym = (size_t)(sz / 24);
            strt = b + g64(ls + 24), strn = (size_t)g64(ls + 32);
        }
    }
    if (!blob || !symt || !pg_load_blob(blob, bn, p))
        return 0;
    for (k = 0; k < (unsigned)p->nk; k++) {
        struct pg_kernel *kk = &p->k[k];
        size_t nl = strlen(kk->name);
        unsigned long long kd = 0, code = 0, csz = 0;
        int have = 0;
        for (i = 1; i < nsym; i++) {
            const unsigned char *s = symt + 24u * i;
            unsigned nm = g32(s);
            if (nm >= strn || strnlen((const char *)strt + nm, strn - nm) == strn - nm)
                continue;
            if (!strcmp((const char *)strt + nm, kk->name))
                code = g64(s + 8), csz = g64(s + 16), have |= 1;
            else if (!strncmp((const char *)strt + nm, kk->name, nl) && !strcmp((const char *)strt + nm + nl, ".kd"))
                kd = g64(s + 8), have |= 2;
        }
        /* (vaddr is the file offset in pg_save's files) */
        if (have != 3 || kd + 64 > size || code > size || csz > size - code) {
            pg_free(p);
            return 0;
        }
        free(kk->code);
        kk->size = (int)csz + 256;
        kk->code = (unsigned char *)calloc(1, (size_t)kk->size);
        memcpy(kk->code, b + kd, 64);
        memcpy(kk->code + 256, b + code, (size_t)csz);
        {
            long long eo = 256; /* (the loader's layout: the code 256 bytes after the descriptor) */
            memcpy(kk->code + 16, &eo, 8);
        }
    }
    return 1;
}
