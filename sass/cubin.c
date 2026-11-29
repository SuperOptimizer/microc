/* cubin.c - ELF64 container of sm_120 / sm_120a cubins: read, re-lay-out, write.
 *
 * The layout ptxas uses (confirmed by re-deriving every offset of every file
 * of the corpus, see docs/sass-sm120.md):
 *
 *   ELF header (64 bytes)
 *   sections 1..n-1 in header order, each at the previous end rounded up to
 *     its sh_addralign; NOBITS sections take no file space.  Two exceptions:
 *     - zero bytes no rule here predicts precede .strtab (36, always) and
 *       sometimes .symtab (24 or 40); they are kept as cu_sec.pad
 *     - the allocated .nv.merc.* data sections (.nv.merc.nv.constant.*,
 *       .nv.merc.nv.global.init) have no bytes of their own: they name the
 *       bytes of the section they mirror (cu_sec.alias)
 *   section header table, at the end of the last section rounded up to 8
 *   program header table, straight after the section headers
 */
#include "cubin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EHSIZE 64
#define SHSIZE 64
#define PHSIZE 56

static cu_u32 g16(const cu_u8 *p) { return (cu_u32)p[0] | ((cu_u32)p[1] << 8); }
static cu_u32 g32(const cu_u8 *p) { return g16(p) | (g16(p + 2) << 16); }
static cu_u64 g64(const cu_u8 *p) { return (cu_u64)g32(p) | ((cu_u64)g32(p + 4) << 32); }
static void p16(cu_u8 *p, cu_u32 v)
{
    p[0] = (cu_u8)v;
    p[1] = (cu_u8)(v >> 8);
}
static void p32(cu_u8 *p, cu_u32 v)
{
    p16(p, v & 0xffff);
    p16(p + 2, v >> 16);
}
static void p64(cu_u8 *p, cu_u64 v)
{
    p32(p, (cu_u32)(v & 0xffffffffu));
    p32(p + 4, (cu_u32)(v >> 32));
}

static cu_u64 align_up(cu_u64 v, cu_u64 a)
{
    if (a <= 1) return v;
    return (v + a - 1) / a * a;
}

void cubin_free(struct cubin *c)
{
    int i;
    for (i = 0; i < c->nsec; i++) free(c->sec[i].data);
    free(c->sec);
    free(c->seg);
    c->sec = 0;
    c->seg = 0;
    c->nsec = c->nseg = 0;
}

static cu_u32 sec_class(const struct cu_sec *s)
{
    if (!(s->flags & CU_SHF_ALLOC)) return 0;
    if (s->flags & CU_SHF_MERC) return 0;
    if (s->flags & CU_SHF_EXEC) return 5;
    if (s->flags & CU_SHF_WRITE) return 6;
    return 4;
}

/* The file range and memory size of a segment over sections first..last
 * (own 1: only those of the segment's protection; 2: only those with file bytes). */
static void seg_span(const struct cubin *c, const struct cu_seg *g, int own, cu_u64 *off, cu_u64 *filesz, cu_u64 *memsz)
{
    cu_u64 lo = 0, fend = 0, mem = 0;
    int k, any = 0;
    for (k = g->first; k <= g->last; k++) {
        const struct cu_sec *s = &c->sec[k];
        cu_u32 cl = sec_class(s);
        if (!cl || (own == 1 && cl != g->flags) || (own == 2 && s->type == CU_SHT_NOBITS)) continue;
        if (!any) {
            lo = s->off;
            any = 1;
        }
        if (s->type == CU_SHT_NOBITS) {
            if (s->off > lo && s->off - lo > mem) mem = s->off - lo;
            if (s->off > fend) fend = s->off;
            mem = align_up(mem, s->align) + s->size;
        } else {
            fend = s->off + s->size;
            mem = fend - lo;
        }
    }
    *off = lo;
    *filesz = fend > lo ? fend - lo : 0;
    *memsz = mem;
}

int cubin_read(const cu_u8 *buf, size_t len, struct cubin *c, char *err)
{
    int i;
    cu_u32 phnum, shnum;
    const struct cu_sec *str;

    memset(c, 0, sizeof *c);
    if (len < EHSIZE || memcmp(buf, "\177ELF", 4) != 0) {
        sprintf(err, "not an ELF file");
        return -1;
    }
    if (buf[4] != 2 || buf[5] != 1) {
        sprintf(err, "not a little-endian ELF64");
        return -1;
    }
    memcpy(c->ident, buf, 16);
    c->type = (cu_u16)g16(buf + 16);
    c->machine = (cu_u16)g16(buf + 18);
    c->version = g32(buf + 20);
    c->entry = g64(buf + 24);
    c->phoff = g64(buf + 32);
    c->shoff = g64(buf + 40);
    c->flags = g32(buf + 48);
    phnum = g16(buf + 56);
    shnum = g16(buf + 60);
    c->shstrndx = (cu_u16)g16(buf + 62);
    if (g16(buf + 52) != EHSIZE || (phnum && g16(buf + 54) != PHSIZE) ||
        g16(buf + 58) != SHSIZE) {
        sprintf(err, "unexpected header entry sizes");
        return -1;
    }
    if (c->shoff > len || shnum * (cu_u64)SHSIZE > len - c->shoff ||
        c->phoff > len || phnum * (cu_u64)PHSIZE > len - c->phoff ||
        c->shstrndx >= shnum) {
        sprintf(err, "header tables outside the file");
        return -1;
    }
    c->sec = (struct cu_sec *)calloc(shnum ? shnum : 1, sizeof *c->sec);
    c->seg = (struct cu_seg *)calloc(phnum ? phnum : 1, sizeof *c->seg);
    if (!c->sec || !c->seg) {
        sprintf(err, "out of memory");
        return -1;
    }
    c->nsec = (int)shnum;
    c->nseg = (int)phnum;
    for (i = 0; i < c->nsec; i++) {
        const cu_u8 *h = buf + c->shoff + (cu_u64)i * SHSIZE;
        struct cu_sec *s = &c->sec[i];
        s->name_off = g32(h);
        s->type = g32(h + 4);
        s->flags = g64(h + 8);
        s->addr = g64(h + 16);
        s->off = g64(h + 24);
        s->size = g64(h + 32);
        s->link = g32(h + 40);
        s->info = g32(h + 44);
        s->align = g64(h + 48);
        s->entsize = g64(h + 56);
        if (s->type != CU_SHT_NOBITS && s->type != CU_SHT_NULL && s->size) {
            if (s->off > len || s->size > len - s->off) {
                sprintf(err, "section %d outside the file", i);
                cubin_free(c);
                return -1;
            }
            s->data = (cu_u8 *)malloc(s->size);
            if (!s->data) {
                sprintf(err, "out of memory");
                cubin_free(c);
                return -1;
            }
            memcpy(s->data, buf + s->off, s->size);
        }
    }
    {
        cu_u64 end = EHSIZE;
        for (i = 1; i < c->nsec; i++) {
            struct cu_sec *s = &c->sec[i];
            cu_u64 want = s->align > 1 ? (end + s->align - 1) / s->align * s->align : end;
            int j;
            if ((s->flags & CU_SHF_MERC) && s->type != CU_SHT_NOBITS && s->off < end) {
                for (j = 1; j < i; j++)
                    if (c->sec[j].type != CU_SHT_NOBITS && c->sec[j].off == s->off &&
                        c->sec[j].size == s->size &&
                        (!s->size || memcmp(c->sec[j].data, s->data, s->size) == 0))
                        break;
                if (j < i) {
                    s->alias = j;
                    continue;
                }
            }
            if (s->off < want) {
                sprintf(err, "section %d overlaps its predecessor", i);
                cubin_free(c);
                return -1;
            }
            s->pad = (cu_u32)(s->off - want);
            for (j = 0; j < (int)s->pad; j++)
                if (buf[want + j]) {
                    sprintf(err, "non-zero bytes in the gap before section %d", i);
                    cubin_free(c);
                    return -1;
                }
            end = s->off;
            if (s->type != CU_SHT_NOBITS) end += s->size;
        }
    }
    str = &c->sec[c->shstrndx];
    for (i = 0; i < c->nsec; i++) {
        struct cu_sec *s = &c->sec[i];
        if (s->name_off >= str->size || !str->data ||
            !memchr(str->data + s->name_off, 0, str->size - s->name_off)) {
            sprintf(err, "section %d has a bad name", i);
            cubin_free(c);
            return -1;
        }
        s->name = (const char *)str->data + s->name_off;
    }
    for (i = 0; i < c->nseg; i++) {
        const cu_u8 *h = buf + c->phoff + (cu_u64)i * PHSIZE;
        struct cu_seg *g = &c->seg[i];
        g->type = g32(h);
        g->flags = g32(h + 4);
        g->off = g64(h + 8);
        g->vaddr = g64(h + 16);
        g->paddr = g64(h + 24);
        g->filesz = g64(h + 32);
        g->memsz = g64(h + 40);
        g->align = g64(h + 48);
        g->first = g->last = 0;
        if (g->off == c->phoff) {
            g->first = g->last = -1;
        } else {
            /* the allocated sections inside it: all of them (the driver's
             * linker puts constants and code in one segment), or those of
             * its own protection (ptxas: one segment a class), or all that
             * have file bytes, whichever gives the segment back */
            cu_u64 span = g->filesz > g->memsz ? g->filesz : g->memsz;
            int pass, k;
            for (pass = 0; pass < 3; pass++) {
                cu_u64 o, fs, ms;
                g->first = g->last = 0;
                for (k = 1; k < c->nsec; k++) {
                    const struct cu_sec *s = &c->sec[k];
                    cu_u64 sz = s->type == CU_SHT_NOBITS ? 0 : s->size;
                    cu_u32 cl = sec_class(s);
                    if (!cl || (pass == 1 && cl != g->flags) || (pass == 2 && s->type == CU_SHT_NOBITS)) continue;
                    if (s->off < g->off || s->off + sz > g->off + span) continue;
                    if (!g->first) g->first = k;
                    g->last = k;
                }
                if (!g->first) continue;
                seg_span(c, g, pass, &o, &fs, &ms);
                if (o == g->off && fs == g->filesz && ms == g->memsz) break;
                g->first = g->last = 0;
            }
            g->own = pass;
        }
    }
    return 0;
}

int cubin_find(const struct cubin *c, const char *name)
{
    int i;
    for (i = 1; i < c->nsec; i++)
        if (strcmp(c->sec[i].name, name) == 0) return i;
    return -1;
}

/* Which loadable segment a section belongs to: 0 none, else the p_flags
 * of the segment (5 = R+X code, 6 = R+W data, 4 = read-only data). */
int cubin_layout(struct cubin *c, char *err)
{
    cu_u64 off = EHSIZE;
    int i, j;
    int seen4 = 0;

    for (i = 1; i < c->nsec; i++) {
        struct cu_sec *s = &c->sec[i];
        if (s->alias > 0) {
            s->off = c->sec[s->alias].off;
            continue;
        }
        off = align_up(off, s->align) + s->pad;
        s->off = off;
        if (s->type != CU_SHT_NOBITS) off += s->size;
    }
    c->shoff = align_up(off, 8);
    c->phoff = c->nseg ? c->shoff + (cu_u64)c->nsec * SHSIZE : 0;

    /* Segments: PT_PHDR (6) and the first PT_LOAD cover the program header
     * table; each further PT_LOAD covers the next run of consecutive
     * allocated sections of one class (read-only, code, writable). */
    i = 1;
    for (j = 0; j < c->nseg; j++) {
        struct cu_seg *g = &c->seg[j];
        cu_u64 lo, fend = 0, mem = 0;
        if (g->first < 0 || (!g->first && (g->type == 6 || (g->type == 1 && !seen4)))) {
            if (g->type == 1) seen4 = 1;
            g->off = c->phoff;
            g->filesz = g->memsz = (cu_u64)c->nseg * PHSIZE;
            continue;
        }
        if (g->type != 1) {
            sprintf(err, "segment %d: type %u not handled", j, g->type);
            return -1;
        }
        if (g->first > 0) {
            seg_span(c, g, g->own, &g->off, &g->filesz, &g->memsz);
            continue;
        }
        while (i < c->nsec && sec_class(&c->sec[i]) == 0) i++;
        if (i >= c->nsec || sec_class(&c->sec[i]) != g->flags) {
            sprintf(err, "segment %d: no run of sections for flags %u", j, g->flags);
            return -1;
        }
        lo = c->sec[i].off;
        for (; i < c->nsec && sec_class(&c->sec[i]) == g->flags; i++) {
            struct cu_sec *s = &c->sec[i];
            if (s->type == CU_SHT_NOBITS) {
                if (s->off > lo && s->off - lo > mem) mem = s->off - lo;
                if (s->off > fend) fend = s->off;
                mem = align_up(mem, s->align) + s->size;
            } else {
                fend = s->off + s->size;
                mem = fend - lo;
            }
        }
        g->off = lo;
        g->filesz = fend > lo ? fend - lo : 0;
        g->memsz = mem;
    }
    return 0;
}

size_t cubin_write(const struct cubin *c, cu_u8 **out)
{
    size_t len = EHSIZE;
    cu_u8 *b;
    int i;

    for (i = 1; i < c->nsec; i++) {
        const struct cu_sec *s = &c->sec[i];
        if (s->data && s->off + s->size > len) len = s->off + s->size;
    }
    if (c->shoff + (cu_u64)c->nsec * SHSIZE > len) len = c->shoff + (cu_u64)c->nsec * SHSIZE;
    if (c->nseg && c->phoff + (cu_u64)c->nseg * PHSIZE > len)
        len = c->phoff + (cu_u64)c->nseg * PHSIZE;
    b = (cu_u8 *)calloc(len ? len : 1, 1);
    *out = b;
    if (!b) return 0;

    memcpy(b, c->ident, 16);
    p16(b + 16, c->type);
    p16(b + 18, c->machine);
    p32(b + 20, c->version);
    p64(b + 24, c->entry);
    p64(b + 32, c->phoff);
    p64(b + 40, c->shoff);
    p32(b + 48, c->flags);
    p16(b + 52, EHSIZE);
    p16(b + 54, c->nseg ? PHSIZE : 0);
    p16(b + 56, (cu_u32)c->nseg);
    p16(b + 58, SHSIZE);
    p16(b + 60, (cu_u32)c->nsec);
    p16(b + 62, c->shstrndx);
    for (i = 0; i < c->nsec; i++) {
        const struct cu_sec *s = &c->sec[i];
        cu_u8 *h = b + c->shoff + (cu_u64)i * SHSIZE;
        if (s->data) memcpy(b + s->off, s->data, s->size);
        p32(h, s->name_off);
        p32(h + 4, s->type);
        p64(h + 8, s->flags);
        p64(h + 16, s->addr);
        p64(h + 24, s->off);
        p64(h + 32, s->size);
        p32(h + 40, s->link);
        p32(h + 44, s->info);
        p64(h + 48, s->align);
        p64(h + 56, s->entsize);
    }
    for (i = 0; i < c->nseg; i++) {
        const struct cu_seg *g = &c->seg[i];
        cu_u8 *h = b + c->phoff + (cu_u64)i * PHSIZE;
        p32(h, g->type);
        p32(h + 4, g->flags);
        p64(h + 8, g->off);
        p64(h + 16, g->vaddr);
        p64(h + 24, g->paddr);
        p64(h + 32, g->filesz);
        p64(h + 40, g->memsz);
        p64(h + 48, g->align);
    }
    return len;
}

int cubin_syms(const struct cubin *c, int symtab, struct cu_sym *out, int max)
{
    const struct cu_sec *s, *str;
    cu_u64 i, n;
    if (symtab < 0 || symtab >= c->nsec) return -1;
    s = &c->sec[symtab];
    if (s->link >= (cu_u32)c->nsec || s->size % 24) return -1;
    str = &c->sec[s->link];
    n = s->size / 24;
    for (i = 0; i < n && (int)i < max; i++) {
        const cu_u8 *p = s->data + i * 24;
        struct cu_sym *y = &out[i];
        y->name_off = g32(p);
        y->info = p[4];
        y->other = p[5];
        y->shndx = (cu_u16)g16(p + 6);
        y->value = g64(p + 8);
        y->size = g64(p + 16);
        if (y->name_off >= str->size) return -1;
        y->name = (const char *)str->data + y->name_off;
    }
    return (int)i;
}

void cubin_put_sym(cu_u8 *dst, const struct cu_sym *s)
{
    p32(dst, s->name_off);
    dst[4] = s->info;
    dst[5] = s->other;
    p16(dst + 6, s->shndx);
    p64(dst + 8, s->value);
    p64(dst + 16, s->size);
}

int cubin_relas(const struct cu_sec *s, struct cu_rela *out, int max)
{
    cu_u64 i, n;
    if (s->size % 24) return -1;
    n = s->size / 24;
    for (i = 0; i < n && (int)i < max; i++) {
        const cu_u8 *p = s->data + i * 24;
        out[i].off = g64(p);
        out[i].type = g32(p + 8);
        out[i].sym = g32(p + 12);
        out[i].addend = (long)g64(p + 16);
    }
    return (int)i;
}

void cubin_put_rela(cu_u8 *dst, const struct cu_rela *r)
{
    p64(dst, r->off);
    p32(dst + 8, r->type);
    p32(dst + 12, r->sym);
    p64(dst + 16, (cu_u64)r->addend);
}

int cubin_attrs(const struct cu_sec *s, struct cu_attr *out, int max)
{
    cu_u64 o = 0;
    int n = 0;
    while (o + 4 <= s->size) {
        struct cu_attr a;
        a.fmt = s->data[o];
        a.attr = s->data[o + 1];
        a.val = (cu_u16)g16(s->data + o + 2);
        a.payload = 0;
        a.off = (cu_u32)o;
        o += 4;
        if (a.fmt == 4) {
            if (a.val > s->size - o) return -1;
            a.payload = s->data + o;
            o += a.val;
            /* payloads are multiples of 4 in everything seen; be strict */
            if (a.val & 3) return -1;
        } else if (a.fmt < 1 || a.fmt > 3) {
            return -1;
        }
        if (n < max) out[n] = a;
        n++;
    }
    if (o != s->size) return -1;
    return n;
}

size_t cubin_put_attrs(cu_u8 *dst, const struct cu_attr *a, int n)
{
    size_t o = 0;
    int i;
    for (i = 0; i < n; i++) {
        if (dst) {
            dst[o] = a[i].fmt;
            dst[o + 1] = a[i].attr;
            p16(dst + o + 2, a[i].val);
            if (a[i].fmt == 4) memcpy(dst + o + 4, a[i].payload, a[i].val);
        }
        o += 4;
        if (a[i].fmt == 4) o += a[i].val;
    }
    return o;
}

/* Names as nvdisasm 13.3 prints them for the records found in the corpus. */
static const struct {
    int attr;
    const char *name;
} attr_names[] = {
#include "eiattr.h"
    {-1, 0}
};

const char *cubin_attr_name(int attr)
{
    int i;
    for (i = 0; attr_names[i].name; i++)
        if (attr_names[i].attr == attr) return attr_names[i].name;
    return "EIATTR_?";
}

void cubin_flags_str(cu_u32 flags, char *out)
{
    sprintf(out, "sm_%u, low byte 0x%02x, bits 16..31 0x%04x", (flags >> 8) & 0xff, flags & 0xff,
            flags >> 16);
}
