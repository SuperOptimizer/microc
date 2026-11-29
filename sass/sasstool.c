/* sasstool.c - command line front end of the sm_120(a) cubin / SASS code.
 *
 *   sasstool rt FILE...      round trip: read the cubin, decode and re-encode
 *                            every instruction, re-lay-out and re-write the
 *                            file, compare bytes; print coverage totals
 *   sasstool dis FILE        disassemble the code sections
 *   sasstool info FILE       sections, segments, symbols, .nv.info records
 *   sasstool pass NAME [-o OUT] FILE...   run an edit pass (pass.h)
 *   sasstool px OUT CUBIN PTX...          the cubin with our own code for the kernels of the PTX (pxpass.c)
 *   sasstool check DB        DB lines are "hi lo pc count text" (hex words,
 *                            nvdisasm raw-mode text): decode, re-encode and
 *                            print each; report every difference
 */
#include "cubin.h"
#include "pass.h"
#include "sched.h"
#include "roles.h"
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

/* live FILE... : the check of roles.c.  In a kernel nothing may be read
 * that no path has written, and a register that is written is wanted by
 * something.  Counts per class of both kinds of exception. */
static int do_live(int argc, char **argv, int verbose)
{
    unsigned long *ubd = (unsigned long *)calloc((size_t)sass_nclasses, sizeof *ubd);
    unsigned long *dead = (unsigned long *)calloc((size_t)sass_nclasses, sizeof *dead);
    unsigned long *tot = (unsigned long *)calloc((size_t)sass_nclasses, sizeof *tot);
    unsigned long nins = 0, nubd = 0, ndead = 0, nuns = 0, nfun = 0, nskip = 0, nkern = 0, shown = 0;
    int i, j, k;
    for (i = 0; i < argc; i++) {
        size_t len;
        cu_u8 *buf = slurp(argv[i], &len);
        struct cubin c;
        char err[256];
        struct cu_sym *sy = 0;
        int nsy = 0, st;
        if (!buf || cubin_read(buf, len, &c, err)) continue;
        st = cubin_find(&c, ".symtab");
        if (st > 0) {
            nsy = (int)(c.sec[st].size / 24);
            sy = (struct cu_sym *)malloc((size_t)(nsy + 1) * sizeof *sy);
            cubin_syms(&c, st, sy, nsy);
        }
        for (j = 1; j < c.nsec; j++) {
            struct sp_func f;
            struct sf_flow w;
            int kern = 0;
            if (!is_text(&c.sec[j]) || !c.sec[j].size) continue;
            nfun++;
            if (sp_lift(&c, j, &f, err)) {
                nskip++;
                sp_free(&f);
                continue;
            }
            for (k = 0; k < nsy; k++)
                if (sy[k].shndx == j && (sy[k].info & 15) == 2 && (sy[k].other & 0x10) && sy[k].value == 0) kern = 1;
            sf_build(&w, &f);
            nkern += (unsigned long)kern;
            nuns += (unsigned long)w.unsure;
            for (k = 0; k < f.n; k++) {
                const struct sass_ru *ru = &w.ru[k];
                int q, bad = 0, isdead;
                if (f.v[k].in.cls < 0 || (ru->flags & SASS_RU_UNSURE)) continue;
                nins++;
                tot[f.v[k].in.cls]++;
                if (kern)
                    for (q = 0; q < ru->nu; q++)
                        if (!sf_hasall(&w.def_in[k], &ru->use[q])) bad = 1;
                isdead = ru->nd > 0;
                for (q = 0; q < ru->nd; q++)
                    if (sf_has(&w.live_out[k], &ru->def[q])) isdead = 0;
                if (bad) {
                    ubd[f.v[k].in.cls]++;
                    nubd++;
                }
                if (isdead) {
                    dead[f.v[k].in.cls]++;
                    ndead++;
                }
                if ((bad || (isdead && verbose > 1)) && shown < (unsigned long)verbose * 6) {
                    char text[256];
                    sass_print(&f.v[k].in, (sass_u64)k * 16, text);
                    printf("%s %s+0x%x: %s\n", bad ? "UBD " : "DEAD", c.sec[j].name, k * 16, text);
                    shown++;
                    if (bad && getenv("SASS_WHY")) {
                        /* the first place after the register's last write above where it is not known
                         * written, and the instructions that lead there without it */
                        int m, pr, x;
                        for (q = 0; q < ru->nu; q++)
                            if (!sf_hasall(&w.def_in[k], &ru->use[q])) break;
                        for (m = k; m > 0 && !sf_hasall(&w.def_in[m - 1], &ru->use[q]); m--) {
                        }
                        for (; m <= k; m++) {
                            if (sf_hasall(&w.def_in[m], &ru->use[q])) continue;
                            for (pr = 0; pr < f.n; pr++) {
                                int is = w.succ[2 * pr] == m || w.succ[2 * pr + 1] == m;
                                for (x = 0; x < w.nbs; x++) is |= w.bsync_to[2 * x] == pr && w.bsync_to[2 * x + 1] == m;
                                if (!is || pr == m - 1) continue;
                                sass_print(&f.v[pr].in, (sass_u64)pr * 16, text);
                                printf("     at 0x%x from 0x%x (%s)%s\n", m * 16, pr * 16, text,
                                       sf_hasall(&w.def_in[pr], &ru->use[q]) ? "" : " which lacks it");
                            }
                            break;
                        }
                    }
                }
            }
            sf_free(&w);
            sp_free(&f);
        }
        free(sy);
        cubin_free(&c);
        free(buf);
    }
    printf("code sections %lu (not lifted %lu), kernels %lu\n", nfun, nskip, nkern);
    printf("instructions with roles %lu, without %lu\n", nins, nuns);
    printf("reads of a register no path has written (kernels) %lu\n", nubd);
    printf("writes nothing wants %lu\n", ndead);
    for (i = 0; i < sass_nclasses; i++)
        if (ubd[i] || (dead[i] && dead[i] * 20 > tot[i]))
            printf("  %-24s total %8lu  unwritten reads %6lu  unwanted writes %6lu\n", sass_classes[i].name, tot[i], ubd[i], dead[i]);
    free(ubd);
    free(dead);
    free(tot);
    return 0;
}

static void put_regs(const struct sass_reg *r, int n)
{
    static const char *const kn[] = {"R", "UR", "P", "UP"};
    int i;
    for (i = 0; i < n; i++) {
        printf(" %s%d", kn[r[i].kind], r[i].n);
        if (r[i].w > 1) printf("..%d", r[i].n + r[i].w - 1);
    }
}

/* roles FILE : every instruction with what it writes and reads, and the registers wanted after it */
static int do_roles(const char *path)
{
    size_t len;
    cu_u8 *buf = slurp(path, &len);
    struct cubin c;
    char err[256], text[256];
    int j, k, q;
    if (!buf || cubin_read(buf, len, &c, err)) return 1;
    for (j = 1; j < c.nsec; j++) {
        struct sp_func f;
        struct sf_flow w;
        if (!is_text(&c.sec[j]) || !c.sec[j].size) continue;
        printf("%s:\n", c.sec[j].name);
        if (sp_lift(&c, j, &f, err)) {
            printf("  not lifted: %s\n", err);
            sp_free(&f);
            continue;
        }
        sf_build(&w, &f);
        for (k = 0; k < f.n; k++) {
            const struct sass_ru *ru = &w.ru[k];
            int nl = 0;
            sass_print(&f.v[k].in, (sass_u64)k * 16, text);
            printf("  /*%04x*/ %-50s ;%s", k * 16, text, (ru->flags & SASS_RU_UNSURE) ? " ?" : "");
            if (ru->nd) {
                printf(" w");
                put_regs(ru->def, ru->nd);
            }
            if (ru->nu) {
                printf(" r");
                put_regs(ru->use, ru->nu);
            }
            for (q = 0; q < 256; q++) nl += (int)((w.live_out[k].r[q >> 6] >> (q & 63)) & 1);
            printf("  [%d R live; next %d %d]\n", nl, w.succ[2 * k], w.succ[2 * k + 1]);
        }
        sf_free(&w);
        sp_free(&f);
    }
    cubin_free(&c);
    free(buf);
    return 0;
}

/* spill FILE... : where functions keep values in their frame inside
 * innermost loops, and which registers sit unused through those loops. */
static int do_spill(int argc, char **argv)
{
    int i, j, k;
    unsigned long nloops = 0, nloops_acc = 0, nacc = 0, nfreeable = 0, nthru = 0;
    for (i = 0; i < argc; i++) {
        size_t len;
        cu_u8 *buf = slurp(argv[i], &len);
        struct cubin c;
        char err[256];
        if (!buf || cubin_read(buf, len, &c, err)) continue;
        for (j = 1; j < c.nsec; j++) {
            struct sp_func f;
            struct sf_flow w;
            int maxreg = 0, total_acc = 0, said = 0;
            if (!is_text(&c.sec[j]) || !c.sec[j].size) continue;
            if (sp_lift(&c, j, &f, err)) {
                sp_free(&f);
                continue;
            }
            sf_build(&w, &f);
            for (k = 0; k < f.n; k++) {
                int q;
                long off;
                int reg, wd;
                for (q = 0; q < w.ru[k].nd; q++)
                    if (w.ru[k].def[q].kind == SASS_RK_R && w.ru[k].def[q].n + w.ru[k].def[q].w - 1 > maxreg)
                        maxreg = w.ru[k].def[q].n + w.ru[k].def[q].w - 1;
                total_acc += sp_frame_access(&f.v[k].in, &off, &reg, &wd) != 0;
            }
            for (k = 0; k < f.n; k++) {
                int t = w.succ[2 * k + 1], a, inner = 1, entered = 0, acc = 0, nfree = 0, thru = 0, q, x;
                struct sf_set touched, livein;
                const struct sass_ru *ru;
                if (t < 0 || t > k) continue; /* a back edge k -> t: the loop is [t, k] */
                for (a = t; a <= k && inner; a++) {
                    int t2 = w.succ[2 * a + 1];
                    if (a != k && t2 >= t && t2 <= a) inner = 0; /* another loop inside */
                }
                if (!inner) continue;
                for (a = 0; a < f.n; a++)
                    if ((a < t || a > k) && w.succ[2 * a + 1] > t && w.succ[2 * a + 1] <= k) entered = 1;
                nloops++;
                memset(&touched, 0, sizeof touched);
                for (a = t; a <= k; a++) {
                    long off;
                    int reg, wd;
                    ru = &w.ru[a];
                    if (ru->flags & (SASS_RU_UNSURE | SASS_RU_CALL)) memset(&touched, 0xff, sizeof touched);
                    for (q = 0; q < ru->nd; q++) sf_add(&touched, &ru->def[q]);
                    for (q = 0; q < ru->nu; q++) sf_add(&touched, &ru->use[q]);
                    acc += sp_frame_access(&f.v[a].in, &off, &reg, &wd) != 0;
                }
                /* wanted on entry to the header */
                livein = w.live_out[t];
                ru = &w.ru[t];
                if (ru->flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET)) memset(&livein, 0xff, sizeof livein);
                else {
                    for (q = 0; q < ru->nu; q++) sf_add(&livein, &ru->use[q]);
                }
                for (x = 0; x <= maxreg; x++) {
                    int tch = (int)((touched.r[x >> 6] >> (x & 63)) & 1), lv = (int)((livein.r[x >> 6] >> (x & 63)) & 1);
                    if (x == 1 || tch) continue;
                    if (lv) thru++;
                    else nfree++;
                }
                if (acc) {
                    nloops_acc++;
                    nacc += (unsigned long)acc;
                    nfreeable += (unsigned long)(nfree > 0);
                    nthru += (unsigned long)(thru > 0);
                    if (!said) printf("%s %s: registers to R%d, %d frame accesses in all\n", argv[i], c.sec[j].name, maxreg, total_acc);
                    said = 1;
                    printf("  loop 0x%x..0x%x (%d instructions%s): %d frame accesses; registers unused in it: %d free, %d holding a value\n",
                           t * 16, k * 16, k - t + 1, entered ? ", entered sideways" : "", acc, nfree, thru);
                }
            }
            sf_free(&w);
            sp_free(&f);
        }
        cubin_free(&c);
        free(buf);
    }
    printf("innermost loops %lu, with frame accesses %lu (%lu accesses); of those, with a free register %lu, with an idle live one %lu\n",
           nloops, nloops_acc, nacc, nfreeable, nthru);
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

/* lat FILE...: schedtab.c on standard output, from ptxas's cubins (sched.h) */
static int do_lat(int argc, char **argv)
{
    struct ss_stat st;
    int i, a, b, t, nfiles = 0;
    long npairs = 0, ninsn = 0;
    ss_stat_init(&st);
    for (i = 0; i < argc; i++) {
        size_t len;
        cu_u8 *buf = slurp(argv[i], &len);
        struct cubin c;
        char why[256];
        int k;
        if (!buf) continue;
        if (cubin_read(buf, len, &c, why)) {
            free(buf);
            continue;
        }
        for (k = 1; k < c.nsec; k++) {
            struct cu_sec *s = &c.sec[k];
            struct sp_func f;
            if (s->type != CU_SHT_PROGBITS || !(s->flags & CU_SHF_EXEC) || (s->flags & CU_SHF_MERC) || !s->size) continue;
            if (!sp_lift(&c, k, &f, why)) {
                ss_collect(&f, &st);
                ninsn += f.n;
            }
            sp_free(&f);
        }
        cubin_free(&c);
        free(buf);
        nfiles++;
    }
    printf("/* schedtab.c - what ptxas does between a producer and a reader, by instruction class.\n"
           " * Written by `sasstool lat` from %d cubins of ptxas (%ld instructions); see sched.h. */\n"
           "#include \"sched.h\"\n\nconst char *const ss_tab_names[] = {\n", nfiles, ninsn);
    for (a = 0; a < sass_nclasses; a++) printf("    \"%s\",\n", sass_classes[a].name);
    printf("};\nconst int ss_tab_nnames = %d;\nconst unsigned char ss_tab_pure[] = {", sass_nclasses);
    for (a = 0; a < sass_nclasses; a++)
        printf("%s%d,", a % 32 ? "" : "\n    ", st.n[a] >= 20 && st.nbar[a] == 0 && st.ndef[a] == st.n[a] && !strstr(sass_classes[a].name, "MMA"));
    printf("\n};\nconst struct ss_pair ss_tab_pairs[] = {\n");
    for (a = 0; a < sass_nclasses; a++)
        for (b = 0; b < sass_nclasses; b++)
            for (t = 0; t < SS_NT; t++) {
                size_t k = ((size_t)a * (size_t)sass_nclasses + (size_t)b) * SS_NT + (size_t)t;
                if (!st.cnt[k]) continue;
                printf("{%d,%d,%d,%d},%s", a, b, t, st.min[k], ++npairs % 8 ? "" : "\n");
            }
    printf("\n};\nconst long ss_tab_npairs = %ld;\n", npairs);
    if (getenv("SASS_V")) {
        for (a = 0; a < sass_nclasses; a++)
            for (b = 0; b < sass_nclasses; b++)
                for (t = 0; t < SS_NT; t++) {
                    size_t k = ((size_t)a * (size_t)sass_nclasses + (size_t)b) * SS_NT + (size_t)t;
                    if (st.cnt[k]) fprintf(stderr, "%s %s %d %d %u\n", sass_classes[a].name, sass_classes[b].name, t, st.min[k], st.cnt[k]);
                }
        for (a = 0; a < sass_nclasses; a++) fprintf(stderr, "class %s n %ld bar %ld def %ld\n", sass_classes[a].name, st.n[a], st.nbar[a], st.ndef[a]);
    }
    ss_stat_free(&st);
    return 0;
}

/* px OUT CUBIN PTX...: the cubin with our own code for the kernels of the PTX texts (pxpass.c) */
static int do_px(int argc, char **argv)
{
    size_t len, olen, tl;
    cu_u8 *img = slurp(argv[1], &len), *out = 0;
    const char *text[64];
    char why[256];
    int i, nt = 0, r;
    FILE *f;
    if (!img) {
        fprintf(stderr, "%s: cannot read\n", argv[1]);
        return 1;
    }
    for (i = 2; i < argc && nt < 64; i++) {
        cu_u8 *t = slurp(argv[i], &tl);
        char *z;
        if (!t) {
            fprintf(stderr, "%s: cannot read\n", argv[i]);
            return 1;
        }
        z = (char *)malloc(tl + 1);
        memcpy(z, t, tl);
        z[tl] = 0;
        free(t);
        text[nt++] = z;
    }
    why[0] = 0;
    r = sp_run_px(text, nt, img, len, &out, &olen, why);
    if (r) {
        fprintf(stderr, "%s: %s\n", argv[1], why);
        return 1;
    }
    f = fopen(argv[0], "wb");
    if (!f || fwrite(out, 1, olen, f) != olen) {
        fprintf(stderr, "%s: cannot write\n", argv[0]);
        return 1;
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 5 && strcmp(argv[1], "px") == 0) return do_px(argc - 2, argv + 2);
    if (argc >= 3 && strcmp(argv[1], "lat") == 0) return do_lat(argc - 2, argv + 2);
    if (argc >= 4 && strcmp(argv[1], "pass") == 0) return do_pass(argc - 2, argv + 2);
    if (argc == 3 && strcmp(argv[1], "roles") == 0) return do_roles(argv[2]);
    if (argc >= 3 && strcmp(argv[1], "spill") == 0) return do_spill(argc - 2, argv + 2);
    if (argc >= 3 && strcmp(argv[1], "live") == 0) return do_live(argc - 2, argv + 2, getenv("SASS_V") ? atoi(getenv("SASS_V")) : 0);
    if (argc >= 3 && strcmp(argv[1], "rt") == 0) return do_rt(argc - 2, argv + 2);
    if (argc == 3 && strcmp(argv[1], "dis") == 0) return do_dis(argv[2]);
    if (argc == 3 && strcmp(argv[1], "info") == 0) return do_info(argv[2]);
    if (argc >= 3 && strcmp(argv[1], "check") == 0)
        return do_check(argv[2], argc > 3 ? atoi(argv[3]) : 3);
    fprintf(stderr, "usage: sasstool rt FILE... | dis FILE | info FILE | check DB [N] | pass NAME [-o OUT] FILE...\n");
    return 2;
}
