/* sasstool.c - command line front end of the sm_120(a) cubin / SASS code.
 *
 *   sasstool rt FILE...      round trip: read the cubin, decode and re-encode
 *                            every instruction, re-lay-out and re-write the
 *                            file, compare bytes; print coverage totals
 *   sasstool dis FILE        disassemble the code sections
 *   sasstool info FILE       sections, segments, symbols, .nv.info records
 *   sasstool pass NAME [-o OUT] FILE...   run an edit pass (pass.h)
 *   sasstool check DB        DB lines are "hi lo pc count text" (hex words,
 *                            nvdisasm raw-mode text): decode, re-encode and
 *                            print each; report every difference
 */
#include "cubin.h"
#include "pass.h"
#include "sass.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cu_u8 *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    cu_u8 *b;
    long n;
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (cu_u8 *)malloc(n > 0 ? (size_t)n : 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = 0;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static sass_u64 rd64(const cu_u8 *p)
{
    sass_u64 v = 0;
    int i;
    for (i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static int is_text(const struct cu_sec *s)
{
    return s->type == CU_SHT_PROGBITS && (s->flags & CU_SHF_EXEC) && !(s->flags & CU_SHF_MERC);
}

/* per-class counters */
static unsigned long *cls_count;
static unsigned long n_insn, n_unknown, n_stray, n_encdiff;

static void count_init(void)
{
    if (!cls_count) cls_count = (unsigned long *)calloc((size_t)sass_nclasses + 1, sizeof *cls_count);
}

static void count_report(void)
{
    int i, seen = 0;
    for (i = 0; i < sass_nclasses; i++)
        if (cls_count[i]) seen++;
    printf("instructions        %lu\n", n_insn);
    printf("classes in table    %d\n", sass_nclasses);
    printf("classes seen        %d\n", seen);
    printf("no class (opaque)   %lu\n", n_unknown);
    printf("stray bits          %lu\n", n_stray);
    printf("re-encode differs   %lu\n", n_encdiff);
}

static int do_rt(int argc, char **argv)
{
    int i, bad = 0, nfiles = 0;
    unsigned long nsec = 0;
    count_init();
    for (i = 0; i < argc; i++) {
        size_t len, olen;
        cu_u8 *buf = slurp(argv[i], &len), *out;
        struct cubin c;
        char err[256];
        int j, filebad = 0;
        if (!buf) {
            printf("%s: cannot read\n", argv[i]);
            bad++;
            continue;
        }
        nfiles++;
        if (cubin_read(buf, len, &c, err)) {
            printf("%s: %s\n", argv[i], err);
            bad++;
            free(buf);
            continue;
        }
        for (j = 1; j < c.nsec; j++) {
            struct cu_sec *s = &c.sec[j];
            cu_u64 o;
            if (!is_text(s)) continue;
            nsec++;
            if (s->size % 16) {
                printf("%s: %s: size not a multiple of 16\n", argv[i], s->name);
                filebad = 1;
            }
            for (o = 0; o + 16 <= s->size; o += 16) {
                struct sass_insn in;
                sass_u64 lo = rd64(s->data + o), hi = rd64(s->data + o + 8), lo2, hi2;
                int r = sass_decode(lo, hi, &in), k;
                n_insn++;
                if (r == SASS_E_UNKNOWN)
                    n_unknown++;
                else {
                    cls_count[in.cls]++;
                    if (r == SASS_E_STRAY) n_stray++;
                }
                sass_encode(&in, &lo2, &hi2);
                if (lo2 != lo || hi2 != hi) n_encdiff++;
                /* write the re-encoded words back so the file comparison
                 * below is of our encoder's bytes, not the input's */
                for (k = 0; k < 8; k++) {
                    s->data[o + (cu_u64)k] = (cu_u8)(lo2 >> (8 * k));
                    s->data[o + 8 + (cu_u64)k] = (cu_u8)(hi2 >> (8 * k));
                }
            }
        }
        /* the records of every .nv.info section, parsed and written back */
        for (j = 1; j < c.nsec; j++) {
            struct cu_sec *s = &c.sec[j];
            struct cu_attr *a;
            cu_u8 *t;
            int n;
            if (s->type != CU_SHT_CUDA_INFO && s->type != CU_SHT_CUDA_MERC_INFO) continue;
            if (!s->size) continue;
            a = (struct cu_attr *)malloc((size_t)(s->size / 4 + 1) * sizeof *a);
            n = cubin_attrs(s, a, (int)(s->size / 4 + 1));
            if (n < 0) {
                printf("%s: %s: malformed records\n", argv[i], s->name);
                filebad = 1;
            } else {
                t = (cu_u8 *)malloc(s->size);
                if (cubin_put_attrs(t, a, n) != s->size || memcmp(t, s->data, s->size)) {
                    printf("%s: %s: records do not re-serialise\n", argv[i], s->name);
                    filebad = 1;
                }
                memcpy(s->data, t, s->size);
                free(t);
            }
            free(a);
        }
        /* symbols and relocations likewise */
        for (j = 1; j < c.nsec; j++) {
            struct cu_sec *s = &c.sec[j];
            if ((s->type == CU_SHT_SYMTAB || s->type == CU_SHT_CUDA_MERC_SYMTAB) && s->size) {
                int n = (int)(s->size / 24), k;
                struct cu_sym *y = (struct cu_sym *)malloc((size_t)n * sizeof *y);
                if (cubin_syms(&c, j, y, n) != n) {
                    printf("%s: %s: malformed symbols\n", argv[i], s->name);
                    filebad = 1;
                } else
                    for (k = 0; k < n; k++) cubin_put_sym(s->data + (cu_u64)k * 24, &y[k]);
                free(y);
            }
            if ((s->type == CU_SHT_RELA || s->type == CU_SHT_CUDA_MERC_RELA) && s->size) {
                int n = (int)(s->size / 24), k;
                struct cu_rela *r = (struct cu_rela *)malloc((size_t)n * sizeof *r);
                if (cubin_relas(s, r, n) != n) {
                    printf("%s: %s: malformed relocations\n", argv[i], s->name);
                    filebad = 1;
                } else
                    for (k = 0; k < n; k++) cubin_put_rela(s->data + (cu_u64)k * 24, &r[k]);
                free(r);
            }
        }
        if (cubin_layout(&c, err)) {
            printf("%s: layout: %s\n", argv[i], err);
            filebad = 1;
        }
        olen = cubin_write(&c, &out);
        if (olen != len || memcmp(out, buf, len)) {
            printf("%s: rewritten file differs\n", argv[i]);
            filebad = 1;
        }
        bad += filebad;
        free(out);
        free(buf);
        cubin_free(&c);
    }
    printf("files               %d\n", nfiles);
    printf("files not identical %d\n", bad);
    printf("code sections       %lu\n", nsec);
    count_report();
    return bad || n_encdiff;
}

static int do_dis(const char *path)
{
    size_t len;
    cu_u8 *buf = slurp(path, &len);
    struct cubin c;
    char err[256], text[512], ctl[64];
    int j;
    if (!buf || cubin_read(buf, len, &c, err)) {
        printf("%s: cannot read\n", path);
        return 1;
    }
    for (j = 1; j < c.nsec; j++) {
        const struct cu_sec *s = &c.sec[j];
        cu_u64 o;
        if (!is_text(s)) continue;
        printf("%s:\n", s->name);
        for (o = 0; o + 16 <= s->size; o += 16) {
            struct sass_insn in;
            sass_u64 lo = rd64(s->data + o), hi = rd64(s->data + o + 8);
            int r = sass_decode(lo, hi, &in);
            sass_print(&in, o, text);
            sass_print_ctl(&in, ctl);
            printf("  /*%04lx*/ %s %-56s /* %016lx %016lx%s */\n", o, ctl, text, hi, lo,
                   r == SASS_E_STRAY ? " STRAY" : r == SASS_E_UNKNOWN ? " UNKNOWN" : "");
        }
    }
    cubin_free(&c);
    free(buf);
    return 0;
}

static int do_info(const char *path)
{
    size_t len;
    cu_u8 *buf = slurp(path, &len);
    struct cubin c;
    char err[256];
    int j, k;
    if (!buf || cubin_read(buf, len, &c, err)) {
        printf("%s: cannot read\n", path);
        return 1;
    }
    cubin_flags_str(c.flags, err);
    printf("ident osabi %u abiversion %u, type %u, machine %u, e_flags 0x%x (%s)\n", c.ident[7],
           c.ident[8], c.type, c.machine, c.flags, err);
    printf("sections (%d), header table at 0x%lx:\n", c.nsec, c.shoff);
    for (j = 0; j < c.nsec; j++) {
        const struct cu_sec *s = &c.sec[j];
        printf("  [%2d] %-40s type %08x flags %08lx off %06lx size %06lx link %u info %u align %lu "
               "entsize %lu",
               j, s->name, s->type, s->flags, s->off, s->size, s->link, s->info, s->align,
               s->entsize);
        if (s->pad) printf(" pad %u", s->pad);
        if (s->alias) printf(" alias-of %d", s->alias);
        printf("\n");
    }
    printf("segments (%d), table at 0x%lx:\n", c.nseg, c.phoff);
    for (j = 0; j < c.nseg; j++) {
        const struct cu_seg *g = &c.seg[j];
        printf("  type %u flags %u off %06lx filesz %06lx memsz %06lx align %lu\n", g->type, g->flags,
               g->off, g->filesz, g->memsz, g->align);
    }
    for (j = 1; j < c.nsec; j++) {
        const struct cu_sec *s = &c.sec[j];
        if (s->type == CU_SHT_SYMTAB || s->type == CU_SHT_CUDA_MERC_SYMTAB) {
            int n = (int)(s->size / 24);
            struct cu_sym *y = (struct cu_sym *)malloc((size_t)(n + 1) * sizeof *y);
            printf("%s:\n", s->name);
            n = cubin_syms(&c, j, y, n);
            for (k = 0; k < n; k++)
                printf("  [%2d] value %06lx size %06lx info %02x other %02x shndx %u %s\n", k,
                       y[k].value, y[k].size, y[k].info, y[k].other, y[k].shndx, y[k].name);
            free(y);
        } else if (s->type == CU_SHT_CUDA_INFO || s->type == CU_SHT_CUDA_MERC_INFO) {
            int n = (int)(s->size / 4);
            struct cu_attr *a = (struct cu_attr *)malloc((size_t)(n + 1) * sizeof *a);
            printf("%s:\n", s->name);
            n = cubin_attrs(s, a, n);
            for (k = 0; k < n; k++) {
                printf("  %04x fmt %u %-36s", a[k].off, a[k].fmt, cubin_attr_name(a[k].attr));
                if (a[k].fmt == 4) {
                    int m;
                    printf(" [%u]", a[k].val);
                    for (m = 0; m + 4 <= a[k].val && m < 64; m += 4)
                        printf(" %08x", (cu_u32)rd64(a[k].payload + m) & 0xffffffffu);
                    if (m < a[k].val) printf(" ...");
                } else if (a[k].fmt != 1) {
                    printf(" 0x%x", a[k].val);
                }
                printf("\n");
            }
            free(a);
        } else if (s->type == CU_SHT_RELA || s->type == CU_SHT_CUDA_MERC_RELA) {
            int n = (int)(s->size / 24);
            struct cu_rela *r = (struct cu_rela *)malloc((size_t)(n + 1) * sizeof *r);
            printf("%s:\n", s->name);
            n = cubin_relas(s, r, n);
            for (k = 0; k < n; k++)
                printf("  off %06lx type %u sym %u addend %ld\n", r[k].off, r[k].type, r[k].sym,
                       r[k].addend);
            free(r);
        }
    }
    cubin_free(&c);
    free(buf);
    return 0;
}

static int do_check(const char *path, int verbose)
{
    FILE *f = fopen(path, "r");
    static char line[1024];
    char text[512];
    unsigned long nline = 0, ntext = 0, ntextw = 0;
    unsigned long *bad_by_cls;
    int i;
    if (!f) {
        printf("%s: cannot read\n", path);
        return 1;
    }
    count_init();
    bad_by_cls = (unsigned long *)calloc((size_t)sass_nclasses + 1, sizeof *bad_by_cls);
    while (fgets(line, sizeof line, f)) {
        sass_u64 hi, lo, pc, lo2, hi2;
        unsigned long cnt;
        int off = 0, r;
        struct sass_insn in;
        char *want;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == ' ')) line[--n] = 0;
        if (sscanf(line, "%lx %lx %lx %lu %n", &hi, &lo, &pc, &cnt, &off) < 4) continue;
        want = line + off;
        nline++;
        n_insn += cnt;
        r = sass_decode(lo, hi, &in);
        if (r == SASS_E_UNKNOWN) {
            n_unknown += cnt;
            if (verbose >= 1000) printf("UNKNOWN %016lx %016lx %s\n", hi, lo, want);
            continue;
        }
        cls_count[in.cls] += cnt;
        if (r == SASS_E_STRAY) {
            n_stray += cnt;
            if (bad_by_cls[in.cls]++ < (unsigned long)verbose)
                printf("STRAY %s %016lx %016lx %s  (stray %016lx %016lx)\n", sass_classes[in.cls].name,
                       hi, lo, want, hi & ~(sass_classes[in.cls].use_hi | 0x1ffffec000000000UL),
                       lo & ~(sass_classes[in.cls].use_lo | 0xf000UL));
        }
        sass_encode(&in, &lo2, &hi2);
        if (lo2 != lo || hi2 != hi) {
            n_encdiff += cnt;
            if (bad_by_cls[in.cls]++ < (unsigned long)verbose)
                printf("ENCODE %s %016lx %016lx -> %016lx %016lx\n", sass_classes[in.cls].name, hi, lo,
                   hi2, lo2);
        }
        sass_print(&in, pc, text);
        /* the text in the DB lost its trailing blanks ("-QNAN ") */
        {
            size_t tl = strlen(text);
            while (tl && text[tl - 1] == ' ') text[--tl] = 0;
        }
        if (strcmp(text, want)) {
            ntext++;
            ntextw += cnt;
            if (bad_by_cls[in.cls]++ < (unsigned long)verbose)
                printf("TEXT %s %016lx %016lx\n  want %s\n  got  %s\n", sass_classes[in.cls].name, hi,
                       lo, want, text);
        }
    }
    fclose(f);
    printf("distinct words      %lu\n", nline);
    count_report();
    printf("text differs        %lu (distinct words %lu)\n", ntextw, ntext);
    if (verbose) {
        for (i = 0; i < sass_nclasses; i++)
            if (bad_by_cls[i]) printf("  %-28s %lu bad\n", sass_classes[i].name, bad_by_cls[i]);
    }
    free(bad_by_cls);
    return 0;
}

/* pass NAME IN... : run a pass (pass.h) over each cubin; with -o OUT after
 * NAME, write the one result there; otherwise only say what happened */
static int do_pass(int argc, char **argv)
{
    const char *name = argv[0], *outfn = 0;
    int i = 1, bad = 0, n = 0;
    if (argc > 2 && strcmp(argv[1], "-o") == 0) {
        outfn = argv[2];
        i = 3;
    }
    for (; i < argc; i++) {
        size_t len, olen;
        cu_u8 *buf = slurp(argv[i], &len), *out;
        char why[256];
        if (!buf) {
            fprintf(stderr, "%s: cannot read\n", argv[i]);
            return 1;
        }
        n++;
        why[0] = 0;
        if (sp_run(name, buf, len, &out, &olen, why)) {
            printf("%s: %s\n", argv[i], why);
            bad++;
        } else {
            if (outfn) {
                FILE *f = fopen(outfn, "wb");
                if (!f || fwrite(out, 1, olen, f) != olen) {
                    fprintf(stderr, "%s: cannot write\n", outfn);
                    return 1;
                }
                fclose(f);
            }
            free(out);
        }
        free(buf);
    }
    printf("pass %s: %d files, %d refused\n", name, n, bad);
    return bad != 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && strcmp(argv[1], "pass") == 0) return do_pass(argc - 2, argv + 2);
    if (argc >= 3 && strcmp(argv[1], "rt") == 0) return do_rt(argc - 2, argv + 2);
    if (argc == 3 && strcmp(argv[1], "dis") == 0) return do_dis(argv[2]);
    if (argc == 3 && strcmp(argv[1], "info") == 0) return do_info(argv[2]);
    if (argc >= 3 && strcmp(argv[1], "check") == 0)
        return do_check(argv[2], argc > 3 ? atoi(argv[3]) : 3);
    fprintf(stderr, "usage: sasstool rt FILE... | dis FILE | info FILE | check DB [N] | pass NAME [-o OUT] FILE...\n");
    return 2;
}
