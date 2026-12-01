/* readelf: what an ELF file holds, in the words and columns of GNU readelf's wide form (-W, which is the only form here: a row is one line).
     readelf [-h] [-l] [-S] [-s] [--dyn-syms] [-d] [-r] [-n] [-a] [-x SECTION] [-p SECTION] [-W] FILE...
   64-bit little-endian files (x86-64, AArch64): what microc makes and what a pod runs. */
#include "box.h"

typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} REhdr;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} RPhdr;
typedef struct {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
} RShdr;
typedef struct {
    uint32_t name;
    unsigned char info, other;
    uint16_t shndx;
    uint64_t value, size;
} RSym;
typedef struct {
    uint64_t offset, info;
    int64_t addend;
} RRela;
typedef struct {
    int64_t tag;
    uint64_t val;
} RDyn;

static unsigned char *re_file;
static size_t re_len;
static const char *re_name;
static REhdr *re_eh;
static RPhdr *re_ph;
static RShdr *re_sh;
static unsigned re_nph, re_nsh;
static const char *re_shstr;
static size_t re_shstrlen;
static int re_bad;

static void re_err(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "readelf: Error: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    re_bad = 1;
}
/* n bytes of the file at off, or 0 */
static void *re_at(uint64_t off, uint64_t n)
{
    if (off > re_len || n > re_len - off)
        return 0;
    return re_file + off;
}
static const char *re_str(const char *tab, size_t tablen, uint64_t off)
{
    if (!tab || off >= tablen || !memchr(tab + off, 0, tablen - off))
        return "<corrupt>";
    return tab + off;
}
static const char *re_secname(unsigned i) { return i < re_nsh ? re_str(re_shstr, re_shstrlen, re_sh[i].name) : "<corrupt>"; }
/* the string table section i is */
static const char *re_strtab(unsigned i, size_t *len)
{
    const char *p;
    *len = 0;
    if (i >= re_nsh || re_sh[i].type == 8)
        return 0;
    p = re_at(re_sh[i].offset, re_sh[i].size);
    if (p)
        *len = re_sh[i].size;
    return p;
}
static uint64_t re_vaddr_off(uint64_t va, int *ok)
{
    unsigned i;
    for (i = 0; i < re_nph; i++)
        if (re_ph[i].type == 1 && va >= re_ph[i].vaddr && va - re_ph[i].vaddr < re_ph[i].filesz) {
            *ok = 1;
            return va - re_ph[i].vaddr + re_ph[i].offset;
        }
    *ok = 0;
    return 0;
}

/* ---- the dynamic section */
static RDyn *re_dyn;
static unsigned re_ndyn;
static uint64_t re_dynoff;
static const char *re_dynstr;
static size_t re_dynstrlen;

static void re_find_dynamic(void)
{
    unsigned i, n;
    uint64_t off = 0, size = 0, strva = 0, strsz = 0;
    int have = 0, ok;
    re_dyn = 0, re_ndyn = 0, re_dynstr = 0, re_dynstrlen = 0;
    for (i = 0; i < re_nph; i++)
        if (re_ph[i].type == 2)
            off = re_ph[i].offset, size = re_ph[i].filesz, have = 1;
    if (!have)
        for (i = 0; i < re_nsh; i++)
            if (re_sh[i].type == 6)
                off = re_sh[i].offset, size = re_sh[i].size, have = 1;
    if (!have || !re_at(off, size))
        return;
    re_dyn = (RDyn *)(re_file + off);
    re_dynoff = off;
    n = (unsigned)(size / sizeof(RDyn));
    for (i = 0; i < n; i++) {
        if (re_dyn[i].tag == 5)
            strva = re_dyn[i].val;
        if (re_dyn[i].tag == 10)
            strsz = re_dyn[i].val;
        if (re_dyn[i].tag == 0) {
            i++;
            break;
        }
    }
    re_ndyn = i;
    if (strva) {
        off = re_vaddr_off(strva, &ok);
        if (!ok)
            off = strva; /* (an object not laid out yet) */
        if (re_at(off, strsz))
            re_dynstr = (const char *)re_file + off, re_dynstrlen = strsz;
    }
    if (!re_dynstr)
        for (i = 0; i < re_nsh; i++)
            if (re_sh[i].type == 6)
                re_dynstr = re_strtab(re_sh[i].link, &re_dynstrlen);
}
static uint64_t re_dynval(int64_t tag, int *have)
{
    unsigned i;
    *have = 0;
    for (i = 0; i < re_ndyn; i++)
        if (re_dyn[i].tag == tag) {
            *have = 1;
            return re_dyn[i].val;
        }
    return 0;
}

/* ---- the header */
static const char *re_type_name(void)
{
    static char b[64];
    int have;
    switch (re_eh->type) {
    case 0: return "NONE (None)";
    case 1: return "REL (Relocatable file)";
    case 2: return "EXEC (Executable file)";
    case 3: return re_dynval(0x6ffffffb, &have) & 0x08000000 ? "DYN (Position-Independent Executable file)" : "DYN (Shared object file)";
    case 4: return "CORE (Core file)";
    }
    snprintf(b, sizeof b, "<unknown>: %x", re_eh->type);
    return b;
}
static const char *re_machine_name(void)
{
    static char b[64];
    switch (re_eh->machine) {
    case 0: return "None";
    case 3: return "Intel 80386";
    case 40: return "ARM";
    case 62: return "Advanced Micro Devices X86-64";
    case 183: return "AArch64";
    case 243: return "RISC-V";
    case 247: return "Linux BPF";
    }
    snprintf(b, sizeof b, "<unknown>: 0x%x", re_eh->machine);
    return b;
}
static void re_header(void)
{
    int i;
    static char abi[48];
    const unsigned char *id = re_eh->ident;
    printf("ELF Header:\n  Magic:   ");
    for (i = 0; i < 16; i++)
        printf("%2.2x ", id[i]);
    printf("\n");
    printf("  Class:                             ELF64\n");
    printf("  Data:                              2's complement, little endian\n");
    printf("  Version:                           %d%s\n", id[6], id[6] == 1 ? " (current)" : id[6] ? " <unknown>" : "");
    if (id[7] == 0)
        strcpy(abi, "UNIX - System V");
    else if (id[7] == 3)
        strcpy(abi, "UNIX - GNU");
    else if (id[7] == 9)
        strcpy(abi, "UNIX - FreeBSD");
    else
        snprintf(abi, sizeof abi, "<unknown: %x>", id[7]);
    printf("  OS/ABI:                            %s\n", abi);
    printf("  ABI Version:                       %d\n", id[8]);
    printf("  Type:                              %s\n", re_type_name());
    printf("  Machine:                           %s\n", re_machine_name());
    printf("  Version:                           0x%x\n", re_eh->version);
    printf("  Entry point address:               0x%llx\n", (unsigned long long)re_eh->entry);
    printf("  Start of program headers:          %llu (bytes into file)\n", (unsigned long long)re_eh->phoff);
    printf("  Start of section headers:          %llu (bytes into file)\n", (unsigned long long)re_eh->shoff);
    printf("  Flags:                             0x%x\n", re_eh->flags);
    printf("  Size of this header:               %u (bytes)\n", re_eh->ehsize);
    printf("  Size of program headers:           %u (bytes)\n", re_eh->phentsize);
    printf("  Number of program headers:         %u\n", re_eh->phnum);
    printf("  Size of section headers:           %u (bytes)\n", re_eh->shentsize);
    printf("  Number of section headers:         %u\n", re_eh->shnum);
    printf("  Section header string table index: %u\n", re_eh->shstrndx);
}

/* ---- sections */
static const char *re_shtype(uint32_t t)
{
    static char b[40];
    static const char *const low[] = { "NULL", "PROGBITS", "SYMTAB", "STRTAB", "RELA", "HASH", "DYNAMIC", "NOTE", "NOBITS", "REL", "SHLIB", "DYNSYM", 0, 0, "INIT_ARRAY",
                                       "FINI_ARRAY", "PREINIT_ARRAY", "GROUP", "SYMTAB SECTION INDICES", "RELR" };
    if (t < sizeof low / sizeof *low && low[t])
        return low[t];
    switch (t) {
    case 0x6ffffff5: return "GNU_ATTRIBUTES";
    case 0x6ffffff6: return "GNU_HASH";
    case 0x6ffffff7: return "GNU_LIBLIST";
    case 0x6ffffffd: return "VERDEF";
    case 0x6ffffffe: return "VERNEED";
    case 0x6fffffff: return "VERSYM";
    case 0x6fff4700: return "GNU_INCREMENTAL_INPUTS";
    case 0x6fff4c00: return "LLVM_ODRTAB";
    case 0x70000001: return re_eh->machine == 62 ? "X86_64_UNWIND" : "LOPROC+0x1";
    case 0x70000003: return re_eh->machine == 183 ? "AARCH64_ATTRIBUTES" : "LOPROC+0x3";
    }
    if (t >= 0x70000000 && t <= 0x7fffffff)
        snprintf(b, sizeof b, "LOPROC+0x%x", t - 0x70000000);
    else if (t >= 0x60000000 && t <= 0x6fffffff)
        snprintf(b, sizeof b, "LOOS+0x%x", t - 0x60000000);
    else if (t >= 0x80000000)
        snprintf(b, sizeof b, "LOUSER+0x%x", t - 0x80000000);
    else
        snprintf(b, sizeof b, "%08x: <unknown>", t);
    return b;
}
static const char *re_shflags(uint64_t f)
{
    static char b[40];
    char *p = b;
    int bit;
    for (bit = 0; bit < 64; bit++) {
        uint64_t m = (uint64_t)1 << bit;
        if (!(f & m))
            continue;
        switch (bit) {
        case 0: *p++ = 'W'; break;
        case 1: *p++ = 'A'; break;
        case 2: *p++ = 'X'; break;
        case 4: *p++ = 'M'; break;
        case 5: *p++ = 'S'; break;
        case 6: *p++ = 'I'; break;
        case 7: *p++ = 'L'; break;
        case 8: *p++ = 'O'; break;
        case 9: *p++ = 'G'; break;
        case 10: *p++ = 'T'; break;
        case 11: *p++ = 'C'; break;
        case 21: *p++ = 'R'; break;
        case 24: *p++ = 'D'; break;
        case 31: *p++ = 'E'; break;
        default:
            if (bit == 28 && re_eh->machine == 62)
                *p++ = 'l';
            else if (bit >= 20 && bit < 28)
                *p++ = 'o';
            else if (bit >= 28 && bit < 32)
                *p++ = 'p';
            else
                *p++ = 'x';
        }
    }
    *p = 0;
    return b;
}
static void re_sections(int with_head)
{
    unsigned i;
    if (!re_nsh) {
        printf("\nThere are no sections in this file.\n");
        return;
    }
    if (with_head)
        printf("There are %u section headers, starting at offset 0x%llx:\n", re_nsh, (unsigned long long)re_eh->shoff);
    printf("\nSection Header%s:\n", re_nsh > 1 ? "s" : "");
    printf("  [Nr] Name              Type            Address          Off    Size   ES Flg Lk Inf Al\n");
    for (i = 0; i < re_nsh; i++) {
        RShdr *s = &re_sh[i];
        printf("  [%2u] %-17s %-15.15s %016llx %06llx %06llx %02llx %3s %2u %3u %2llu\n", i, re_secname(i), re_shtype(s->type), (unsigned long long)s->addr,
               (unsigned long long)s->offset, (unsigned long long)s->size, (unsigned long long)s->entsize, re_shflags(s->flags), s->link, s->info,
               (unsigned long long)s->addralign);
    }
    printf("Key to Flags:\n  W (write), A (alloc), X (execute), M (merge), S (strings), I (info),\n  L (link order), O (extra OS processing required), G (group), T (TLS),\n"
           "  C (compressed), x (unknown), o (OS specific), E (exclude),\n  ");
    if (re_eh->ident[7] == 3)
        printf("R (retain), ");
    if (re_eh->machine == 62)
        printf("D (mbind), l (large), p (processor specific)\n");
    else if (re_eh->machine == 40)
        printf("D (mbind), y (purecode), p (processor specific)\n");
    else
        printf("D (mbind), p (processor specific)\n");
}

/* ---- segments */
static const char *re_phtype(uint32_t t)
{
    static char b[40];
    static const char *const low[] = { "NULL", "LOAD", "DYNAMIC", "INTERP", "NOTE", "SHLIB", "PHDR", "TLS" };
    if (t < 8)
        return low[t];
    switch (t) {
    case 0x6474e550: return "GNU_EH_FRAME";
    case 0x6474e551: return "GNU_STACK";
    case 0x6474e552: return "GNU_RELRO";
    case 0x6474e553: return "GNU_PROPERTY";
    case 0x6474e554: return "GNU_SFRAME";
    }
    if (t >= 0x60000000 && t <= 0x6fffffff)
        snprintf(b, sizeof b, "LOOS+0x%x", t - 0x60000000);
    else if (t >= 0x70000000 && t <= 0x7fffffff)
        snprintf(b, sizeof b, "LOPROC+0x%x", t - 0x70000000);
    else
        snprintf(b, sizeof b, "<unknown>: %x", t);
    return b;
}
static int re_in_segment(const RShdr *s, const RPhdr *p)
{
    int tls = (s->flags & 0x400) != 0, alloc = (s->flags & 2) != 0, nobits = s->type == 8;
    uint64_t size = tls && nobits && p->type != 7 ? 0 : s->size;
    if (tls && nobits && p->type != 7)
        return 0;
    if (tls ? !(p->type == 7 || p->type == 0x6474e552 || p->type == 1) : (p->type == 7 || p->type == 6))
        return 0;
    if (!alloc && (p->type == 1 || p->type == 2 || p->type == 0x6474e550 || p->type == 0x6474e551 || p->type == 0x6474e552 || p->type == 0x6474e554))
        return 0;
    if (!nobits && !(s->offset >= p->offset && s->offset - p->offset <= p->filesz - 1 && s->offset - p->offset + size <= p->filesz))
        return 0;
    if (alloc && !(s->addr >= p->vaddr && s->addr - p->vaddr <= p->memsz - 1 && s->addr - p->vaddr + size <= p->memsz))
        return 0;
    if (p->type == 2 && s->size == 0 && p->memsz != 0 &&
        !((nobits || (s->offset > p->offset && s->offset - p->offset < p->filesz)) && (!alloc || (s->addr > p->vaddr && s->addr - p->vaddr < p->memsz))))
        return 0;
    return 1;
}
static void re_segments(int with_head)
{
    unsigned i, j;
    if (!re_nph) {
        printf("\nThere are no program headers in this file.\n");
        return;
    }
    if (with_head) {
        printf("\nElf file type is %s\n", re_type_name());
        printf("Entry point 0x%llx\n", (unsigned long long)re_eh->entry);
        printf("There %s %u program header%s, starting at offset %llu\n", re_nph == 1 ? "is" : "are", re_nph, re_nph == 1 ? "" : "s", (unsigned long long)re_eh->phoff);
    }
    printf("\nProgram Header%s:\n", re_nph > 1 ? "s" : "");
    printf("  Type           Offset   VirtAddr           PhysAddr           FileSiz  MemSiz   Flg Align\n");
    for (i = 0; i < re_nph; i++) {
        RPhdr *p = &re_ph[i];
        printf("  %-14s 0x%6.6llx 0x%16.16llx 0x%16.16llx 0x%6.6llx 0x%6.6llx %c%c%c %#llx\n", re_phtype(p->type), (unsigned long long)p->offset, (unsigned long long)p->vaddr,
               (unsigned long long)p->paddr, (unsigned long long)p->filesz, (unsigned long long)p->memsz, p->flags & 4 ? 'R' : ' ', p->flags & 2 ? 'W' : ' ',
               p->flags & 1 ? 'E' : ' ', (unsigned long long)p->align);
        if (p->type == 3) {
            const char *s = re_at(p->offset, p->filesz);
            if (s && p->filesz && memchr(s, 0, p->filesz))
                printf("      [Requesting program interpreter: %s]\n", s);
        }
    }
    if (!re_nsh)
        return;
    printf("\n Section to Segment mapping:\n  Segment Sections...\n");
    for (i = 0; i < re_nph; i++) {
        printf("   %2.2u     ", i);
        for (j = 1; j < re_nsh; j++)
            if (re_in_segment(&re_sh[j], &re_ph[i]))
                printf("%s ", re_secname(j));
        printf("\n");
    }
}

/* ---- dynamic */
static const char *re_dtag(int64_t t)
{
    static char b[40];
    static const char *const low[] = { "NULL", "NEEDED", "PLTRELSZ", "PLTGOT", "HASH", "STRTAB", "SYMTAB", "RELA", "RELASZ", "RELAENT", "STRSZ", "SYMENT", "INIT", "FINI",
                                       "SONAME", "RPATH", "SYMBOLIC", "REL", "RELSZ", "RELENT", "PLTREL", "DEBUG", "TEXTREL", "JMPREL", "BIND_NOW", "INIT_ARRAY",
                                       "FINI_ARRAY", "INIT_ARRAYSZ", "FINI_ARRAYSZ", "RUNPATH", "FLAGS", 0, "PREINIT_ARRAY", "PREINIT_ARRAYSZ", "SYMTAB_SHNDX", "RELRSZ",
                                       "RELR", "RELRENT" };
    if (t >= 0 && t < (int64_t)(sizeof low / sizeof *low) && low[t])
        return low[t];
    switch (t) {
    case 0x6ffffef5: return "GNU_HASH";
    case 0x6ffffff0: return "VERSYM";
    case 0x6ffffff9: return "RELACOUNT";
    case 0x6ffffffa: return "RELCOUNT";
    case 0x6ffffffb: return "FLAGS_1";
    case 0x6ffffffc: return "VERDEF";
    case 0x6ffffffd: return "VERDEFNUM";
    case 0x6ffffffe: return "VERNEED";
    case 0x6fffffff: return "VERNEEDNUM";
    case 0x6ffffef6: return "TLSDESC_PLT";
    case 0x6ffffef7: return "TLSDESC_GOT";
    case 0x6ffffdf5: return "GNU_PRELINKED";
    case 0x6ffffdf8: return "CHECKSUM";
    case 0x7ffffffd: return "AUXILIARY";
    case 0x7fffffff: return "FILTER";
    }
    snprintf(b, sizeof b, "<unknown>: %llx", (unsigned long long)t);
    return b;
}
static void re_dynamic(void)
{
    unsigned i;
    if (!re_dyn) {
        printf("\nThere is no dynamic section in this file.\n");
        return;
    }
    printf("\nDynamic section at offset 0x%llx contains %u entr%s:\n", (unsigned long long)re_dynoff, re_ndyn, re_ndyn == 1 ? "y" : "ies");
    printf("  Tag        Type                         Name/Value\n");
    for (i = 0; i < re_ndyn; i++) {
        int64_t t = re_dyn[i].tag;
        uint64_t v = re_dyn[i].val;
        const char *n = re_dtag(t);
        int pad = 19 - (int)strlen(n);
        printf(" 0x%016llx (%s)%*s", (unsigned long long)t, n, pad > 0 ? pad : 1, "");
        switch (t) {
        case 1: printf("Shared library: [%s]", re_str(re_dynstr, re_dynstrlen, v)); break;
        case 14: printf("Library soname: [%s]", re_str(re_dynstr, re_dynstrlen, v)); break;
        case 15: printf("Library rpath: [%s]", re_str(re_dynstr, re_dynstrlen, v)); break;
        case 29: printf("Library runpath: [%s]", re_str(re_dynstr, re_dynstrlen, v)); break;
        case 0x7ffffffd: printf("Auxiliary library: [%s]", re_str(re_dynstr, re_dynstrlen, v)); break;
        case 0x7fffffff: printf("Filter library: [%s]", re_str(re_dynstr, re_dynstrlen, v)); break;
        case 2: case 8: case 9: case 10: case 11: case 18: case 19: case 27: case 28: case 33: case 35: case 37:
            printf("%llu (bytes)", (unsigned long long)v);
            break;
        case 0x6ffffffd: case 0x6fffffff: case 0x6ffffff9: case 0x6ffffffa:
            printf("%llu", (unsigned long long)v);
            break;
        case 20: printf("%s", v == 7 ? "RELA" : v == 17 ? "REL" : "<unknown>"); break;
        case 30: {
            static const char *const f[] = { "ORIGIN", "SYMBOLIC", "TEXTREL", "BIND_NOW", "STATIC_TLS" };
            int k, first = 1;
            for (k = 0; k < 5; k++)
                if (v & ((uint64_t)1 << k)) {
                    printf("%s%s", first ? "" : " ", f[k]);
                    first = 0;
                }
            break;
        }
        case 0x6ffffffb: {
            static const char *const f[] = { "NOW", "GLOBAL", "GROUP", "NODELETE", "LOADFLTR", "INITFIRST", "NOOPEN", "ORIGIN", "DIRECT", "TRANS", "INTERPOSE", "NODEFLIB",
                                             "NODUMP", "CONFALT", "ENDFILTEE", "DISPRELDNE", "DISPRELPND", "NODIRECT", "IGNMULDEF", "NOKSYMS", "NOHDR", "EDITED",
                                             "NORELOC", "SYMINTPOSE", "GLOBAUDIT", "SINGLETON", "STUB", "PIE", "KMOD", "WEAKFILTER", "NOCOMMON" };
            int k;
            printf("Flags:");
            for (k = 0; k < (int)(sizeof f / sizeof *f); k++)
                if (v & ((uint64_t)1 << k))
                    printf(" %s", f[k]);
            break;
        }
        default: printf("0x%llx", (unsigned long long)v);
        }
        printf("\n");
    }
}

/* ---- symbols */
/* the version a symbol of the dynamic table has: "@NAME (n)" when it is needed of a library, "@@NAME" or "@NAME" when it is defined here */
static const char *re_version(unsigned symtab_sec, unsigned sym, int undefined, const char *symname)
{
    static char b[300];
    unsigned i;
    uint16_t idx = 0;
    int hidden, found = 0;
    b[0] = 0;
    if (re_sh[symtab_sec].type != 11)
        return b;
    for (i = 0; i < re_nsh; i++)
        if (re_sh[i].type == 0x6fffffff && re_sh[i].link == symtab_sec) {
            uint16_t *v = re_at(re_sh[i].offset, re_sh[i].size);
            if (v && sym < re_sh[i].size / 2)
                idx = v[sym], found = 1;
        }
    if (!found)
        return b;
    hidden = idx & 0x8000;
    idx &= 0x7fff;
    if (idx < 2)
        return b;
    for (i = 0; i < re_nsh; i++)
        if (re_sh[i].type == 0x6ffffffe) { /* needed versions */
            size_t sl;
            const char *st = re_strtab(re_sh[i].link, &sl);
            uint64_t off = re_sh[i].offset, end = re_sh[i].offset + re_sh[i].size;
            unsigned n;
            for (n = 0; n < re_sh[i].info && off + 16 <= end && re_at(off, 16); n++) {
                unsigned char *vn = re_file + off;
                uint16_t cnt;
                uint32_t aux, next, k;
                uint64_t ao;
                memcpy(&cnt, vn + 2, 2), memcpy(&aux, vn + 8, 4), memcpy(&next, vn + 12, 4);
                ao = off + aux;
                for (k = 0; k < cnt && ao + 16 <= end && re_at(ao, 16); k++) {
                    unsigned char *va = re_file + ao;
                    uint16_t other;
                    uint32_t name, anext;
                    memcpy(&other, va + 6, 2), memcpy(&name, va + 8, 4), memcpy(&anext, va + 12, 4);
                    if ((other & 0x7fff) == idx) {
                        snprintf(b, sizeof b, "@%s (%u)", re_str(st, sl, name), idx);
                        return b;
                    }
                    if (!anext)
                        break;
                    ao += anext;
                }
                if (!next)
                    break;
                off += next;
            }
        }
    for (i = 0; i < re_nsh; i++)
        if (re_sh[i].type == 0x6ffffffd) { /* versions defined here */
            size_t sl;
            const char *st = re_strtab(re_sh[i].link, &sl);
            uint64_t off = re_sh[i].offset, end = re_sh[i].offset + re_sh[i].size;
            unsigned n;
            for (n = 0; n < re_sh[i].info && off + 20 <= end && re_at(off, 20); n++) {
                unsigned char *vd = re_file + off;
                uint16_t ndx;
                uint32_t aux, next, name;
                memcpy(&ndx, vd + 4, 2), memcpy(&aux, vd + 12, 4), memcpy(&next, vd + 16, 4);
                if ((ndx & 0x7fff) == idx && re_at(off + aux, 8)) {
                    memcpy(&name, re_file + off + aux, 4);
                    if (strcmp(re_str(st, sl, name), symname)) /* (the symbol that stands for the version itself has none) */
                        snprintf(b, sizeof b, "%s%s", hidden || undefined ? "@" : "@@", re_str(st, sl, name));
                    return b;
                }
                if (!next)
                    break;
                off += next;
            }
        }
    return b;
}
static const char *re_symname(unsigned symtab_sec, const RSym *s, const char *str, size_t strlen_)
{
    if ((s->info & 15) == 3 && !s->name && s->shndx < re_nsh) /* a section's symbol goes by the section's name */
        return re_secname(s->shndx);
    (void)symtab_sec;
    return re_str(str, strlen_, s->name);
}
static void re_symbols(int dyn_only)
{
    unsigned i, k, any = 0;
    static const char *const types[] = { "NOTYPE", "OBJECT", "FUNC", "SECTION", "FILE", "COMMON", "TLS", "<unknown>: 7", "<unknown>: 8", "<unknown>: 9", "IFUNC",
                                         "<OS specific>: 11", "<OS specific>: 12", "<processor specific>: 13", "<processor specific>: 14", "<processor specific>: 15" };
    static const char *const binds[] = { "LOCAL", "GLOBAL", "WEAK", "<unknown>: 3", "<unknown>: 4", "<unknown>: 5", "<unknown>: 6", "<unknown>: 7", "<unknown>: 8",
                                         "<unknown>: 9", "UNIQUE", "<OS specific>: 11", "<OS specific>: 12", "<processor specific>: 13", "<processor specific>: 14",
                                         "<processor specific>: 15" };
    static const char *const vis[] = { "DEFAULT", "INTERNAL", "HIDDEN", "PROTECTED" };
    for (i = 0; i < re_nsh; i++) {
        RShdr *sh = &re_sh[i];
        RSym *sym;
        const char *str;
        size_t sl;
        unsigned n;
        if (!(sh->type == 11 || (sh->type == 2 && !dyn_only)))
            continue;
        any = 1;
        sym = re_at(sh->offset, sh->size);
        n = sym ? (unsigned)(sh->size / sizeof(RSym)) : 0;
        if (!n) {
            printf("\nSymbol table '%s' has a sh_entsize of zero!\n", re_secname(i));
            continue;
        }
        str = re_strtab(sh->link, &sl);
        printf("\nSymbol table '%s' contains %u entr%s:\n", re_secname(i), n, n == 1 ? "y" : "ies");
        printf("   Num:    Value          Size Type    Bind   Vis      Ndx Name\n");
        for (k = 0; k < n; k++) {
            RSym *s = &sym[k];
            char ndx[16];
            if (s->shndx == 0)
                strcpy(ndx, "UND");
            else if (s->shndx == 0xfff1)
                strcpy(ndx, "ABS");
            else if (s->shndx == 0xfff2)
                strcpy(ndx, "COM");
            else
                snprintf(ndx, sizeof ndx, "%3u", s->shndx);
            printf("%6u: %016llx ", k, (unsigned long long)s->value);
            if (s->size > 99999)
                printf("0x%llx", (unsigned long long)s->size);
            else
                printf("%5llu", (unsigned long long)s->size);
            printf(" %-7s %-6s %-7s %4s %s%s\n", types[s->info & 15], binds[s->info >> 4], vis[s->other & 3], ndx, re_symname(i, s, str, sl),
                   re_version(i, k, s->shndx == 0, re_symname(i, s, str, sl)));
        }
    }
    if (!any && !dyn_only)
        printf("\nDynamic symbol information is not available for displaying symbols.\n");
}

/* ---- relocations */
static const char *re_reltype(uint32_t t)
{
    static char b[40];
    static const char *const x64[] = { "NONE", "64", "PC32", "GOT32", "PLT32", "COPY", "GLOB_DAT", "JUMP_SLOT", "RELATIVE", "GOTPCREL", "32", "32S", "16", "PC16", "8",
                                       "PC8", "DTPMOD64", "DTPOFF64", "TPOFF64", "TLSGD", "TLSLD", "DTPOFF32", "GOTTPOFF", "TPOFF32", "PC64", "GOTOFF64", "GOTPC32",
                                       "GOT64", "GOTPCREL64", "GOTPC64", "GOTPLT64", "PLTOFF64", "SIZE32", "SIZE64", "GOTPC32_TLSDESC", "TLSDESC_CALL", "TLSDESC",
                                       "IRELATIVE", "RELATIVE64", "PC32_BND", "PLT32_BND", "GOTPCRELX", "REX_GOTPCRELX" };
    if (re_eh->machine == 62 && t < sizeof x64 / sizeof *x64) {
        snprintf(b, sizeof b, "R_X86_64_%s", x64[t]);
        return b;
    }
    if (re_eh->machine == 183) {
        static const struct {
            uint32_t t;
            const char *n;
        } a64[] = { { 0, "NONE" }, { 257, "ABS64" }, { 258, "ABS32" }, { 259, "ABS16" }, { 260, "PREL64" }, { 261, "PREL32" }, { 262, "PREL16" },
                    { 274, "ADR_PREL_LO21" }, { 275, "ADR_PREL_PG_HI21" }, { 276, "ADR_PREL_PG_HI21_NC" }, { 277, "ADD_ABS_LO12_NC" }, { 278, "LDST8_ABS_LO12_NC" },
                    { 279, "TSTBR14" }, { 280, "CONDBR19" }, { 282, "JUMP26" }, { 283, "CALL26" }, { 284, "LDST16_ABS_LO12_NC" }, { 285, "LDST32_ABS_LO12_NC" },
                    { 286, "LDST64_ABS_LO12_NC" }, { 299, "LDST128_ABS_LO12_NC" }, { 311, "ADR_GOT_PAGE" }, { 312, "LD64_GOT_LO12_NC" }, { 1024, "COPY" },
                    { 1025, "GLOB_DAT" }, { 1026, "JUMP_SLOT" }, { 1027, "RELATIVE" }, { 1028, "TLS_DTPMOD" }, { 1029, "TLS_DTPREL" }, { 1030, "TLS_TPREL" },
                    { 1031, "TLSDESC" }, { 1032, "IRELATIVE" } };
        unsigned i;
        for (i = 0; i < sizeof a64 / sizeof *a64; i++)
            if (a64[i].t == t) {
                snprintf(b, sizeof b, "R_AARCH64_%s", a64[i].n);
                return b;
            }
    }
    snprintf(b, sizeof b, "unrecognized: %-7x", t);
    return b;
}
static void re_relocs(void)
{
    unsigned i, k, any = 0;
    for (i = 0; i < re_nsh; i++) {
        RShdr *sh = &re_sh[i], *symsh;
        int rela = sh->type == 4;
        unsigned n, esz = rela ? 24 : 16, nsym = 0;
        unsigned char *r;
        RSym *sym = 0;
        const char *str = 0;
        size_t sl = 0;
        if (sh->type != 4 && sh->type != 9)
            continue;
        any = 1;
        r = re_at(sh->offset, sh->size);
        n = r ? (unsigned)(sh->size / esz) : 0;
        printf("\nRelocation section '%s' at offset 0x%llx contains %u entr%s:\n", re_secname(i), (unsigned long long)sh->offset, n, n == 1 ? "y" : "ies");
        if (rela)
            printf("    Offset             Info             Type               Symbol's Value  Symbol's Name + Addend\n");
        else
            printf("    Offset             Info             Type               Symbol's Value  Symbol's Name\n");
        if (sh->link && sh->link < re_nsh) {
            symsh = &re_sh[sh->link];
            sym = re_at(symsh->offset, symsh->size);
            nsym = sym ? (unsigned)(symsh->size / sizeof(RSym)) : 0;
            str = re_strtab(symsh->link, &sl);
        }
        for (k = 0; k < n; k++) {
            RRela e;
            unsigned si;
            e.addend = 0;
            memcpy(&e, r + (size_t)k * esz, esz);
            si = (unsigned)(e.info >> 32);
            printf("%016llx  %016llx %-22.22s", (unsigned long long)e.offset, (unsigned long long)e.info, re_reltype((uint32_t)e.info));
            if (si && si < nsym) {
                RSym *s = &sym[si];
                char ver[300], *paren;
                snprintf(ver, sizeof ver, "%s", re_version(sh->link, si, s->shndx == 0, re_symname(sh->link, s, str, sl)));
                if ((paren = strstr(ver, " (")) != 0)
                    *paren = 0;
                printf(" %016llx %s%s", (unsigned long long)s->value, re_symname(sh->link, s, str, sl), ver);
                if (rela) {
                    if (e.addend < 0)
                        printf(" - %llx", (unsigned long long)-e.addend);
                    else
                        printf(" + %llx", (unsigned long long)e.addend);
                }
            } else if (rela)
                printf("%*c%llx", 20, ' ', (unsigned long long)e.addend);
            printf("\n");
        }
    }
    if (!any)
        printf("\nThere are no relocations in this file.\n");
}

/* ---- notes */
static void re_note_block(const char *what, uint64_t off, uint64_t size, uint64_t align)
{
    unsigned char *p = re_at(off, size);
    uint64_t at = 0;
    if (!p)
        return;
    printf("\nDisplaying notes found %s\n", what);
    printf("  Owner                Data size \tDescription\n");
    if (align < 4)
        align = 4;
    while (at + 12 <= size) {
        uint32_t namesz, descsz, type;
        const char *name;
        const unsigned char *desc;
        uint64_t noff, doff, k;
        memcpy(&namesz, p + at, 4), memcpy(&descsz, p + at + 4, 4), memcpy(&type, p + at + 8, 4);
        noff = at + 12;
        doff = (noff + namesz + align - 1) & ~(align - 1);
        if (doff > size || descsz > size - doff)
            break;
        name = (const char *)p + noff;
        desc = p + doff;
        printf("  %-20.*s 0x%08x\t", (int)(namesz ? namesz - 1 : 0), namesz ? name : "", descsz);
        if (namesz == 4 && !memcmp(name, "GNU", 4)) {
            if (type == 1) {
                uint32_t w[4] = { 0, 0, 0, 0 };
                static const char *const os[] = { "Linux", "Hurd", "Solaris", "FreeBSD", "NetBSD", "Syllable", "NaCl" };
                printf("NT_GNU_ABI_TAG (ABI version tag)\t");
                if (descsz >= 16) {
                    memcpy(w, desc, 16);
                    printf("    OS: %s, ABI: %u.%u.%u", w[0] < 7 ? os[w[0]] : "Unknown", w[1], w[2], w[3]);
                }
                printf("\n");
            } else if (type == 3) {
                printf("NT_GNU_BUILD_ID (unique build ID bitstring)\t    Build ID: ");
                for (k = 0; k < descsz; k++)
                    printf("%02x", desc[k]);
                printf("\n");
            } else if (type == 4)
                printf("NT_GNU_GOLD_VERSION (gold version)\t    Version: %.*s\n", (int)descsz, (const char *)desc);
            else if (type == 5) {
                printf("NT_GNU_PROPERTY_TYPE_0\t      Properties: ");
                for (k = 0; k + 8 <= descsz;) {
                    uint32_t pt, ps, v = 0;
                    memcpy(&pt, desc + k, 4), memcpy(&ps, desc + k + 4, 4);
                    if (ps >= 4 && k + 12 <= descsz)
                        memcpy(&v, desc + k + 8, 4);
                    if (k)
                        printf(", ");
                    if (pt == 0xc0000002) {
                        const char *sep = "";
                        printf("x86 feature: ");
                        if (v & 1)
                            printf("IBT"), sep = ", ";
                        if (v & 2)
                            printf("%sSHSTK", sep);
                    } else if (pt == 0xc0008002 || pt == 0xc0010002 || pt == 0xc0010001 || pt == 0xc0008001) {
                        static const char *const lv[] = { "x86-64-baseline", "x86-64-v2", "x86-64-v3", "x86-64-v4" };
                        const char *sep = "";
                        int bit;
                        printf(pt == 0xc0008002 ? "x86 ISA needed: " : pt == 0xc0010002 ? "x86 ISA used: " : pt == 0xc0010001 ? "x86 feature used: " : "x86 feature needed: ");
                        if (pt == 0xc0008002 || pt == 0xc0010002) {
                            for (bit = 0; bit < 4; bit++)
                                if (v & (1u << bit))
                                    printf("%s%s", sep, lv[bit]), sep = ", ";
                        } else {
                            static const char *const ft[] = { "x86", "x87", "MMX", "XMM", "YMM", "ZMM", "FXSR", "XSAVE", "XSAVEOPT", "XSAVEC", "TMM", "MASK" };
                            for (bit = 0; bit < 12; bit++)
                                if (v & (1u << bit))
                                    printf("%s%s", sep, ft[bit]), sep = ", ";
                        }
                    } else if (pt == 0xc0000000) {
                        printf("AArch64 feature: ");
                        if (v & 1)
                            printf("BTI");
                        if (v & 2)
                            printf("%sPAC", v & 1 ? ", " : "");
                    } else
                        printf("<unknown type %#x data: %x>", pt, v);
                    k += 8 + ((ps + align - 1) & ~((uint32_t)align - 1));
                }
                printf("\n");
            } else
                printf("Unknown note type: (0x%08x)\n", type);
        } else if (namesz == 4 && !memcmp(name, "FDO", 4) && type == 0xcafe1a7e)
            printf("FDO_PACKAGING_METADATA\t    Packaging Metadata: %.*s\n", (int)descsz, (const char *)desc);
        else {
            printf("Unknown note type: (0x%08x)\n", type);
            if (descsz) {
                printf("   description data: ");
                for (k = 0; k < descsz; k++)
                    printf("%02x ", desc[k]);
                printf("\n");
            }
        }
        at = (doff + descsz + align - 1) & ~(align - 1);
    }
}
static void re_notes(void)
{
    unsigned i, any = 0;
    char what[400];
    for (i = 0; i < re_nsh; i++)
        if (re_sh[i].type == 7) {
            snprintf(what, sizeof what, "in: %s", re_secname(i));
            re_note_block(what, re_sh[i].offset, re_sh[i].size, re_sh[i].addralign);
            any = 1;
        }
    if (!any)
        for (i = 0; i < re_nph; i++)
            if (re_ph[i].type == 4) {
                snprintf(what, sizeof what, "at file offset 0x%08llx with length 0x%08llx:", (unsigned long long)re_ph[i].offset, (unsigned long long)re_ph[i].filesz);
                re_note_block(what, re_ph[i].offset, re_ph[i].filesz, re_ph[i].align);
            }
}

/* ---- the bytes of a section */
static int re_find_section(const char *which)
{
    unsigned i;
    if (*which && !which[strspn(which, "0123456789")]) {
        i = (unsigned)atoi(which);
        if (i < re_nsh)
            return (int)i;
        fflush(stdout);
        fprintf(stderr, "readelf: Warning: Section %u was not dumped because it does not exist\n", i);
        return -1;
    }
    for (i = 0; i < re_nsh; i++)
        if (!strcmp(re_secname(i), which))
            return (int)i;
    fflush(stdout);
    fprintf(stderr, "readelf: Warning: Section '%s' was not dumped because it does not exist\n", which);
    return -1;
}
static void re_dump(const char *which, int strings)
{
    int i = re_find_section(which);
    RShdr *sh;
    unsigned char *p;
    uint64_t k, j, addr;
    if (i < 0)
        return;
    sh = &re_sh[i];
    p = sh->type == 8 ? 0 : re_at(sh->offset, sh->size);
    if (!p || !sh->size) {
        printf("\nSection '%s' has no data to dump.\n", re_secname((unsigned)i));
        return;
    }
    if (strings) {
        int some = 0;
        printf("\nString dump of section '%s':\n", re_secname((unsigned)i));
        for (k = 0; k < sh->size;) {
            while (k < sh->size && (p[k] < 32 || p[k] > 126)) /* a string starts at what can be printed */
                k++;
            if (k >= sh->size)
                break;
            printf("  [%6llx]  ", (unsigned long long)k);
            for (; k < sh->size && p[k]; k++) {
                if (p[k] == '\n')
                    printf("\\n");
                else if (p[k] < 32)
                    printf("^%c", p[k] + 0x40);
                else
                    putchar(p[k]);
            }
            putchar('\n');
            some = 1;
        }
        if (!some)
            printf("  No strings found in this section.");
        putchar('\n');
        return;
    }
    printf("\nHex dump of section '%s':\n", re_secname((unsigned)i));
    for (k = 0; k < re_nsh; k++)
        if ((re_sh[k].type == 4 || re_sh[k].type == 9) && re_sh[k].info == (unsigned)i && re_eh->type == 1) {
            printf(" NOTE: This section has relocations against it, but these have NOT been applied to this dump.\n");
            break;
        }
    addr = sh->addr;
    for (k = 0; k < sh->size; k += 16) {
        uint64_t n = sh->size - k < 16 ? sh->size - k : 16;
        printf("  0x%8.8llx ", (unsigned long long)(addr + k));
        for (j = 0; j < 16; j++) {
            if (j < n)
                printf("%2.2x", p[k + j]);
            else
                printf("  ");
            if ((j & 3) == 3)
                putchar(' ');
        }
        for (j = 0; j < n; j++)
            putchar(p[k + j] >= 32 && p[k + j] < 127 ? p[k + j] : '.');
        putchar('\n');
    }
    putchar('\n');
}

int readelf_main(int argc, char **argv)
{
    int i, nfiles = 0, status = 0, only = 0;
    int o_h = 0, o_l = 0, o_S = 0, o_s = 0, o_dynsyms = 0, o_d = 0, o_r = 0, o_n = 0, any = 0, ndump = 0;
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files);
    const char **dump = xmalloc((size_t)(argc + 1) * sizeof *dump);
    char *dumpkind = xmalloc((size_t)argc + 1);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *p;
        if (only || a[0] != '-' || !a[1]) {
            files[nfiles++] = argv[i];
            continue;
        }
        if (!strcmp(a, "--")) {
            only = 1;
            continue;
        }
        any = 1;
        if (a[1] == '-') {
            const char *eq = strchr(a, '=');
            if (!strcmp(a, "--file-header")) o_h = 1;
            else if (!strcmp(a, "--program-headers") || !strcmp(a, "--segments")) o_l = 1;
            else if (!strcmp(a, "--section-headers") || !strcmp(a, "--sections")) o_S = 1;
            else if (!strcmp(a, "--headers")) o_h = o_l = o_S = 1;
            else if (!strcmp(a, "--syms") || !strcmp(a, "--symbols")) o_s = 1;
            else if (!strcmp(a, "--dyn-syms")) o_dynsyms = 1;
            else if (!strcmp(a, "--dynamic")) o_d = 1;
            else if (!strcmp(a, "--relocs")) o_r = 1;
            else if (!strcmp(a, "--notes")) o_n = 1;
            else if (!strcmp(a, "--all")) o_h = o_l = o_S = o_s = o_d = o_r = o_n = 1;
            else if (!strcmp(a, "--wide")) ;
            else if (!strncmp(a, "--hex-dump", 10) || !strncmp(a, "--string-dump", 13)) {
                dumpkind[ndump] = a[2] == 's';
                dump[ndump++] = eq ? eq + 1 : i + 1 < argc ? argv[++i] : "";
            } else if (!strcmp(a, "--help")) {
                puts("usage: readelf [-h] [-l] [-S] [-s] [--dyn-syms] [-d] [-r] [-n] [-a] [-x SECTION] [-p SECTION] [-W] FILE...");
                return 0;
            } else if (!strcmp(a, "--version")) {
                puts("readelf (mbox)");
                return 0;
            } else {
                fprintf(stderr, "readelf: unrecognized option '%s'\n", a);
                return 1;
            }
            continue;
        }
        for (p = a + 1; *p; p++)
            switch (*p) {
            case 'h': o_h = 1; break;
            case 'l': o_l = 1; break;
            case 'S': o_S = 1; break;
            case 'e': o_h = o_l = o_S = 1; break;
            case 's': o_s = 1; break;
            case 'd': o_d = 1; break;
            case 'r': o_r = 1; break;
            case 'n': o_n = 1; break;
            case 'a': o_h = o_l = o_S = o_s = o_d = o_r = o_n = 1; break;
            case 'W': case 'T': case 'N': break;
            case 'x': case 'p':
                dumpkind[ndump] = *p == 'p';
                dump[ndump] = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!dump[ndump]) {
                    fprintf(stderr, "readelf: option requires an argument -- '%c'\n", *p);
                    return 1;
                }
                ndump++;
                p = "x";
                break;
            default:
                fprintf(stderr, "readelf: invalid option -- '%c'\n", *p);
                return 1;
            }
    }
    if (!any || !nfiles) {
        fprintf(stderr, any ? "readelf: Warning: Nothing to do.\n" : "readelf: Warning: Nothing to do.\n");
        fprintf(stderr, "usage: readelf [-h] [-l] [-S] [-s] [--dyn-syms] [-d] [-r] [-n] [-a] [-x SECTION] [-p SECTION] [-W] FILE...\n");
        return 1;
    }
    for (i = 0; i < nfiles; i++) {
        struct stat st;
        int k;
        re_name = files[i];
        re_bad = 0;
        if (stat(re_name, &st) < 0) {
            re_err(errno == ENOENT ? "'%s': No such file" : "'%s': cannot be read", re_name);
            status = 1;
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            re_err("'%s' is not an ordinary file", re_name);
            status = 1;
            continue;
        }
        re_file = (unsigned char *)readfile(re_name, &re_len);
        if (!re_file) {
            re_err("'%s': %s", re_name, strerror(errno));
            status = 1;
            continue;
        }
        if (nfiles > 1)
            printf("\nFile: %s\n", re_name);
        if (re_len < 64 || memcmp(re_file, "\177ELF", 4)) {
            re_err("Not an ELF file - it has the wrong magic bytes at the start");
            status = 1;
            free(re_file);
            continue;
        }
        re_eh = (REhdr *)re_file;
        if (re_eh->ident[4] != 2 || re_eh->ident[5] != 1) {
            re_err("%s: only 64-bit little-endian files are read here", re_name);
            status = 1;
            free(re_file);
            continue;
        }
        re_nph = re_eh->phnum, re_nsh = re_eh->shnum;
        re_ph = re_nph ? re_at(re_eh->phoff, (uint64_t)re_nph * sizeof(RPhdr)) : 0;
        re_sh = re_nsh ? re_at(re_eh->shoff, (uint64_t)re_nsh * sizeof(RShdr)) : 0;
        if ((re_nph && (!re_ph || re_eh->phentsize != sizeof(RPhdr))) || (re_nsh && (!re_sh || re_eh->shentsize != sizeof(RShdr)))) {
            re_err("%s: the headers lie outside the file", re_name);
            if (!re_ph || re_eh->phentsize != sizeof(RPhdr))
                re_nph = 0;
            if (!re_sh || re_eh->shentsize != sizeof(RShdr))
                re_nsh = 0;
        }
        re_shstr = 0, re_shstrlen = 0;
        if (re_eh->shstrndx < re_nsh) {
            re_shstr = re_at(re_sh[re_eh->shstrndx].offset, re_sh[re_eh->shstrndx].size);
            if (re_shstr)
                re_shstrlen = re_sh[re_eh->shstrndx].size;
        }
        re_find_dynamic();
        if (o_h)
            re_header();
        if (o_S)
            re_sections(!o_h);
        if (o_l)
            re_segments(!o_h);
        if (o_d)
            re_dynamic();
        if (o_r)
            re_relocs();
        if (o_s || o_dynsyms)
            re_symbols(!o_s);
        for (k = 0; k < ndump; k++)
            re_dump(dump[k], dumpkind[k]);
        if (o_n)
            re_notes();
        if (re_bad)
            status = 1;
        free(re_file);
    }
    return status;
}

/* ldd FILE...: the shared objects a program is loaded with, found by microc's own loader run in its list mode (it loads nothing into
   a running program and starts nothing). A file that asks for another loader (the GNU C library's) is never run: the names it asks for
   are read from it and printed as they stand. */
static int ldd_open(const char *name)
{
    re_name = name;
    re_file = (unsigned char *)readfile(name, &re_len);
    if (!re_file) {
        fprintf(stderr, "ldd: %s: %s\n", name, strerror(errno));
        return -1;
    }
    re_nph = re_nsh = 0, re_ph = 0, re_sh = 0, re_shstr = 0, re_shstrlen = 0, re_dyn = 0, re_ndyn = 0;
    if (re_len < 64 || memcmp(re_file, "\177ELF", 4) || re_file[4] != 2 || re_file[5] != 1)
        return 0;
    re_eh = (REhdr *)re_file;
    if (re_eh->phentsize == sizeof(RPhdr) && (re_ph = re_at(re_eh->phoff, (uint64_t)re_eh->phnum * sizeof(RPhdr))) != 0)
        re_nph = re_eh->phnum;
    if (re_eh->shentsize == sizeof(RShdr) && (re_sh = re_at(re_eh->shoff, (uint64_t)re_eh->shnum * sizeof(RShdr))) != 0)
        re_nsh = re_eh->shnum;
    re_find_dynamic();
    return 0;
}
static const char *ldd_loader(void)
{
    static char beside[4096];
    const char *e = getenv("MCC_INTERP"), *slash;
    if (e && access(e, X_OK) == 0)
        return e;
    if (access("/usr/lib/ld-mcc-x86_64.so.1", X_OK) == 0)
        return "/usr/lib/ld-mcc-x86_64.so.1";
    if (access("/lib/ld-mcc-x86_64.so.1", X_OK) == 0)
        return "/lib/ld-mcc-x86_64.so.1";
    /* (a build tree: the loader of the compiler this mbox lies beside) */
    if (box_self && (slash = strrchr(box_self, '/')) != 0) {
        snprintf(beside, sizeof beside, "%.*s/linux-x64/lib/ld-mcc-x86_64.so.1", (int)(slash - box_self), box_self);
        if (access(beside, X_OK) == 0)
            return beside;
    }
    return 0;
}
int ldd_main(int argc, char **argv)
{
    int i, status = 0, first = 1;
    while (argc > 1 && argv[1][0] == '-' && argv[1][1]) {
        if (!strcmp(argv[1], "--help")) {
            puts("usage: ldd FILE...");
            return 0;
        }
        if (!strcmp(argv[1], "--version")) {
            puts("ldd (mbox)");
            return 0;
        }
        if (strcmp(argv[1], "-v") && strcmp(argv[1], "--verbose") && strcmp(argv[1], "-r") && strcmp(argv[1], "-d") && strcmp(argv[1], "--")) {
            fprintf(stderr, "ldd: unrecognized option '%s'\n", argv[1]);
            return 1;
        }
        first = strcmp(argv[1], "--") != 0;
        argv++, argc--;
        if (!first)
            break;
    }
    if (argc < 2) {
        fprintf(stderr, "ldd: missing file arguments\n");
        return 1;
    }
    for (i = 1; i < argc; i++) {
        const char *interp = 0, *base, *loader;
        unsigned k;
        int ours;
        if (ldd_open(argv[i]) < 0) {
            status = 1;
            continue;
        }
        if (argc > 2)
            printf("%s:\n", argv[i]);
        for (k = 0; k < re_nph; k++)
            if (re_ph[k].type == 3) {
                const char *s = re_at(re_ph[k].offset, re_ph[k].filesz);
                if (s && re_ph[k].filesz && memchr(s, 0, re_ph[k].filesz))
                    interp = s;
            }
        if (!re_dyn || (!interp && re_eh->type != 3)) {
            printf("\tnot a dynamic executable\n");
            status = 1;
            free(re_file);
            continue;
        }
        base = interp ? (strrchr(interp, '/') ? strrchr(interp, '/') + 1 : interp) : "";
        ours = !interp || !strncmp(base, "ld-mcc", 6);
        if (!ours) {
            /* the GNU C library's own loader would be run to answer this: not here */
            for (k = 0; k < re_ndyn; k++)
                if (re_dyn[k].tag == 1 && strstr(re_str(re_dynstr, re_dynstrlen, re_dyn[k].val), "ld-mcc"))
                    ours = 1;
        }
        loader = ours ? (interp && access(interp, X_OK) == 0 ? interp : ldd_loader()) : 0;
        if (!loader) {
            if (ours)
                printf("\t(microc's loader is not on this machine: the names the file asks for)\n");
            else
                printf("\t(its loader is %s, not microc's, and is not run: the names the file asks for)\n", interp);
            for (k = 0; k < re_ndyn; k++)
                if (re_dyn[k].tag == 1)
                    printf("\t%s\n", re_str(re_dynstr, re_dynstrlen, re_dyn[k].val));
            free(re_file);
            continue;
        }
        free(re_file);
        fflush(stdout);
        {
            pid_t pid = fork();
            int st = 0;
            if (pid == 0) {
                char path[4096];
                snprintf(path, sizeof path, strchr(argv[i], '/') ? "%s" : "./%s", argv[i]);
                execl(loader, loader, "--list", path, (char *)0);
                fprintf(stderr, "ldd: %s: %s\n", loader, strerror(errno));
                _exit(127);
            }
            if (pid < 0 || waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st))
                status = 1;
        }
    }
    return status;
}
