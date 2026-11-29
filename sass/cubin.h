/* cubin.h - reader and writer for the ELF container ptxas produces ("cubin")
 * for sm_120 / sm_120a.  See docs/sass-sm120.md for the section layouts and
 * for what is confirmed and what is guessed. */
#ifndef SASS_CUBIN_H
#define SASS_CUBIN_H

#include <stddef.h>

typedef unsigned char cu_u8;
typedef unsigned short cu_u16;
typedef unsigned int cu_u32;
typedef unsigned long cu_u64; /* LP64, like the rest of the tree */

/* section types (sh_type) seen in sm_120a cubins */
#define CU_SHT_NULL 0
#define CU_SHT_PROGBITS 1
#define CU_SHT_SYMTAB 2
#define CU_SHT_STRTAB 3
#define CU_SHT_RELA 4
#define CU_SHT_NOTE 7
#define CU_SHT_NOBITS 8
#define CU_SHT_REL 9
#define CU_SHT_CUDA_INFO 0x70000000u
#define CU_SHT_CUDA_CALLGRAPH 0x70000001u
#define CU_SHT_CUDA_GLOBAL_INIT 0x70000008u /* .nv.merc.nv.global.init */
#define CU_SHT_CUDA_MERC_SHARED 0x70000015u /* .nv.merc.nv.shared.reserved.N */
#define CU_SHT_CUDA_CAPMERC 0x70000016u     /* .nv.capmerc.text.<fn> */
#define CU_SHT_CUDA_MERC_CONST_USER 0x7000007cu
#define CU_SHT_CUDA_MERC_CONST_PIC 0x7000007du
#define CU_SHT_CUDA_MERC_RELA 0x70000082u
#define CU_SHT_CUDA_MERC_INFO 0x70000083u
#define CU_SHT_CUDA_MERC_CONST_OPT 0x70000084u
#define CU_SHT_CUDA_MERC_SYMTAB 0x70000085u
#define CU_SHT_CUDA_COMPAT_INFO 0x70000086u

#define CU_SHF_WRITE 1
#define CU_SHF_ALLOC 2
#define CU_SHF_EXEC 4
#define CU_SHF_INFO_LINK 0x40
#define CU_SHF_MERC 0x10000000u

struct cu_sec {
    const char *name; /* points into the section-name string table's data */
    cu_u32 name_off;
    cu_u32 type;
    cu_u64 flags;
    cu_u64 addr;
    cu_u64 off;
    cu_u64 size;
    cu_u32 link;
    cu_u32 info;
    cu_u64 align;
    cu_u64 entsize;
    cu_u8 *data; /* size bytes, owned; NULL for NOBITS and empty sections */
    cu_u32 pad;  /* zero bytes before the section beyond what its alignment asks for */
    int alias;   /* > 0: shares the file bytes of that section (the .nv.merc copies of data) */
};

struct cu_seg {
    cu_u32 type;
    cu_u32 flags;
    cu_u64 off;
    cu_u64 vaddr;
    cu_u64 paddr;
    cu_u64 filesz;
    cu_u64 memsz;
    cu_u64 align;
    int first, last; /* the sections it covers; first -1: the program header table; 0: not known */
    int own;         /* of first..last: 0 all, 1 those of its own protection, 2 those with file bytes */
};

struct cu_sym {
    const char *name;
    cu_u32 name_off;
    cu_u8 info;
    cu_u8 other;
    cu_u16 shndx;
    cu_u64 value;
    cu_u64 size;
};

struct cu_rela {
    cu_u64 off;
    cu_u32 sym;
    cu_u32 type;
    long addend;
};

/* one record of a .nv.info section */
struct cu_attr {
    cu_u8 fmt;     /* 1 = no value, 2 = byte value, 3 = 16 bit value, 4 = sized payload */
    cu_u8 attr;    /* EIATTR_* */
    cu_u16 val;    /* fmt 2/3: the value; fmt 4: payload size in bytes */
    const cu_u8 *payload; /* fmt 4: val bytes inside the section */
    cu_u32 off;    /* offset of the record in the section */
};

struct cubin {
    cu_u8 ident[16];
    cu_u16 type;
    cu_u16 machine;
    cu_u32 version;
    cu_u64 entry;
    cu_u64 phoff;
    cu_u64 shoff;
    cu_u32 flags;
    cu_u16 shstrndx;
    int nsec;
    struct cu_sec *sec;
    int nseg;
    struct cu_seg *seg;
};

/* Parse an image.  Returns 0, or -1 with a message in err (at least 128 bytes). */
int cubin_read(const cu_u8 *buf, size_t len, struct cubin *c, char *err);
void cubin_free(struct cubin *c);

/* Recompute every file offset (sections, section header table, program
 * header table, segment extents) from the sections' sizes and alignments by
 * the rules ptxas follows.  Returns 0, or -1 if a segment cannot be placed. */
int cubin_layout(struct cubin *c, char *err);

/* Serialise.  Uses the offsets stored in the structure (call cubin_layout
 * first after changing a size).  Returns the length; *out is malloc'd. */
size_t cubin_write(const struct cubin *c, cu_u8 **out);

int cubin_find(const struct cubin *c, const char *name);

/* Tables inside sections.  Each returns the number of entries written to
 * out (at most max), or -1 on a malformed section. */
int cubin_syms(const struct cubin *c, int symtab, struct cu_sym *out, int max);
void cubin_put_sym(cu_u8 *dst, const struct cu_sym *s);
int cubin_relas(const struct cu_sec *s, struct cu_rela *out, int max);
void cubin_put_rela(cu_u8 *dst, const struct cu_rela *r);
int cubin_attrs(const struct cu_sec *s, struct cu_attr *out, int max);
/* Serialise attribute records; returns bytes written (dst may be NULL to size). */
size_t cubin_put_attrs(cu_u8 *dst, const struct cu_attr *a, int n);
const char *cubin_attr_name(int attr);

/* Describe e_flags: the SM number is in bits 8..15 (120 = 0x78). */
void cubin_flags_str(cu_u32 flags, char *out);

#endif
