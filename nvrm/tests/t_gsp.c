/* tests/t_gsp.c: the start of a card's firmware (gsp.c) against a card that is not there (fakecard.c), and its memory (t_gsp_mem.c); no GPU, no driver,
   no firmware of NVIDIA's needed (make test).
     t_gsp                     everything below, with made-up firmware
     t_gsp firmware DIR [VER]  only makes that firmware
     t_gsp log DIR             what the card was told by gsp.c, with the firmware in DIR (NVIDIA's own, too)
     t_gsp golden DIR          only what its firmware was told by gsp_chan.c, until there is a golden image
     t_gsp compare OURS THEIRS two such logs, the second one tinygrad's (tests/gsp_tinygrad.py): the only differences may
                               be the ones listed here
   tests/gsp_tinygrad.txt and gsp_golden.txt are tinygrad's with the made-up firmware. */
#include "fakecard.h"
#include "fakefw.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef gsp_u8 u8;
typedef gsp_u32 u32;
typedef gsp_u64 u64;
static int bad;
#define CHECK(c, ...) do { if (!(c)) printf("FAIL %s:%d: ", __FILE__, __LINE__), printf(__VA_ARGS__), printf("\n"), bad++; } while (0)
enum { ROOT = 0xc1e00004, DEV = 0xcf000001, SUB = 0xcf000002, SPACE = 0xcf000003 };
int memory(const char *dir), channels(const char *dir), told_golden(const char *dir, const char *log);

static int objects(struct gsp *g)
{
    struct root r = {0};
    struct device d = {0};
    u32 s = 0;
    static u32 info[3212 / 4];
    d.share = ROOT;
    long e = gsp_rm_alloc(g, ROOT, 0, 0xcf000000, 0, &r, sizeof r);
    if (!e) e = gsp_rm_alloc(g, ROOT, ROOT, DEV, 0x80, &d, sizeof d);
    if (!e) e = gsp_rm_alloc(g, ROOT, DEV, SUB, 0x2080, &s, sizeof s);
    memset(info, 0, sizeof info);
    if (!e) e = gsp_rm_control(g, ROOT, SUB, 0x20801112, info, sizeof info);
    CHECK(!e, "objects: 0x%lx, %s", e, gsp_why(g));
    CHECK(info[1] == 6 && !strcmp((char *)(info + 28) + 84, "graphics"), "the engines: %u", info[1]);
    return e != 0;
}
/* The firmware's address space, and pages of all sizes that tinygrad knows (not 64 KB), in the card's memory and the
   computer's; the same as in gsp_tinygrad.py */
static void pages(struct gsp *g)
{
    struct { u32 index, flags; u64 size, start, limit; u32 big, pad; u64 base; } p = {0};
    static struct gsp_seg apart[30];
    static const struct { u64 va; struct gsp_seg s; int host; } t[] = {
        {0x2000000000, {0x40000000, 0x60000000}, 0}, {0x2080200000, {0x80200000, 6 << 20}, 0}, {0x20c0001000, {0x90005000, 3 << 20}, 0},
        {0x2100000000, {0x300000000, 4 << 20}, 1}, {0x3fffff8000, {0xa0001000, 16 << 12}, 0}, {0xf0000123456000, {0xb0001000, 1 << 12}, 0}
    };
    struct gsp_mem *m = gsp_mem_open(g);
    CHECK(m, "memory: %s", gsp_why(g));
    if (!m) return;
    long e = gsp_rm_alloc(g, ROOT, DEV, SPACE, 0x90f1, &p, sizeof p);
    if (!e) e = gsp_mem_share(m, ROOT, SPACE);
    for (size_t i = 0; i < sizeof t / sizeof *t && !e; i++) e = gsp_map(m, t[i].va, &t[i].s, 1, t[i].host);
    for (int i = 0; i < 30; i++) apart[i].at = 0x500123000 + (u64)i * 0x2000, apart[i].size = 0x1000;
    if (!e) e = gsp_map(m, 0x2200000000, apart, 30, 1);
    if (!e) e = gsp_mem_attach(m, ROOT, DEV, SPACE);
    CHECK(!e, "pages: 0x%lx, %s", e, gsp_why(g));
    gsp_mem_close(m);
}
static int told(const char *dir, const char *log)
{
    char why[256] = "";
    struct gsp_bus b;
    struct fake *f = fake_new();
    fake_log(f, log), fake_bus(f, &b);
    struct gsp *g = gsp_start(&b, dir, why);
    CHECK(g, "%s: %s", dir, why);
    if (g) { objects(g); pages(g); CHECK(!gsp_stop(g, why), "stop: %s", why); }
    CHECK(!fake_get(f, "master"), "it may still reach memory");
    bad += fake_get(f, "bad");
    fake_del(f);
    return bad;
}
/* Where we do as NVIDIA's own driver does and tinygrad does not; and at the end the card is kept from memory. 0: a line that only one of the two has. */
static const struct { const char *ours, *theirs, *why; int golden; } apart[] = {
    {"system info, 936 bytes", "system info, 928 bytes", "it takes 570.144's layout for 570.190 (with 570.144 they are the same)", 0},
    {"system+0x398 = 0x1000", 0, "hostPageSize", 0},
    {"wpr+0x68 = 0x220000", "wpr+0x68 = 0x230000", "nonWprHeapSize (570.144's; in 570.190 they are the same)", 0},
    {"region LOGINIT lists 16 of its pages", "region LOGINIT lists 0 of its pages", "a log starts with the list of its pages", 0},
    {"region LOGINTR lists 16 of its pages", "region LOGINTR lists 0 of its pages", "", 0},
    {"region LOGRM lists 16 of its pages", "region LOGRM lists 0 of its pages", "", 0},
    {"region LOGMNOC lists 16 of its pages", "region LOGMNOC lists 0 of its pages", "", 0},
    {"region LOGKRNL lists 16 of its pages", "region LOGKRNL lists 0 of its pages", "", 0},
    {"fsp packet of 217 words, 0xc0000000 0x1410de7e", "fsp packet of 218 words, 0xc0000000 0x1410de7e", "a word of nothing more", 0},
    {"register 0x8f2c04 = 0x360", "register 0x8f2c04 = 0x364", "", 0},
    {"register 0x110c00 = 0x0", 0, "the static information is asked for", 0},
    {"static info, 1656 bytes", 0, "", 0},
    {"levels+0x10 = 0x100000000", "levels+0x10 = 0x1000000000", "the firmware's own addresses are elsewhere", 0},
    {"levels+0x18 = 0x11fffffff", "levels+0x18 = 0x101fffffff", "", 0},
    {"levels+0x20 = 0x4", "levels+0x20 = 0x3", "a level more than older cards have", 0},
    {"register 0xb830b0 = 0x800000c3", "register 0xb830b0 = 0x80000043", "it is not waited for all engines", 0},
    {"register 0xb830b0 = 0x800000c3", 0, "", 0},
    {"bus master off", 0, "it is left as it is", 0},
    /* the golden image */
    {"levels+0x10 = 0x100000000", "levels+0x10 = 0x1000000000", "the firmware's own addresses are elsewhere", 1},
    {"levels+0x18 = 0x11fffffff", "levels+0x18 = 0x101fffffff", "", 1},
    {"levels+0x20 = 0x4", "levels+0x20 = 0x3", "a level more than older cards have", 1},
    {"alloc client 0xc1e00004 parent 0x0 object 0xc1e00004 class 0x0 flags 0x0, 120 bytes", "alloc client 0xc1e00004 parent 0x0 object 0xcf000000 class 0x0 flags 0x0, 120 bytes", "a client's number is its own", 1},
    {"control client 0xc1e00004 object 0xcf000002 cmd 0x20800a2a flags 0x0, 3712 bytes", 0, "how much state there is, is asked for first", 1},
    {"control client 0xc1e00004 object 0xcf000002 cmd 0x20800a32 flags 0x0, 1664 bytes", 0, "", 1},
    {"control client 0xc1e00004 object 0xcf000002 cmd 0x20802a08 flags 0x0, 4 bytes", 0, "its 0x5000 is written down", 1},
    {"channel+0xb0 = 0x200", "channel+0xb0 = 0x20", "all of USERD", 1},
    {"channel+0xf0 = 0x1600000000", "channel+0xf0 = 0x1a00000000", "that there is no notifier for errors is said so", 1},
    {0, "control client 0xc1e00004 object 0xcf000002 cmd 0x20800a32 flags 0x0, 1664 bytes", "", 1},
    {"free client 0xc1e00004 parent 0x0 object 0xc1e00004", 0, "the image is there: the channel goes, as NVIDIA's own does", 1}
};
static char *line(FILE *f, char *t, int n)
{
    if (!fgets(t, n, f)) return strcpy(t, "(the end)");
    t[strcspn(t, "\n")] = 0;
    return t;
}
static int compare(const char *ours, const char *theirs, int show)
{
    char a[600], b[600];
    int n = 0, used = 0, same = 0, golden = 0;
    FILE *f = fopen(ours, "r"), *g = fopen(theirs, "r");
    if (!f || !g) return printf("FAIL cannot read %s and %s\n", ours, theirs), 1;
    line(f, a, sizeof a), line(g, b, sizeof b), golden = !strncmp(b, "alloc ", 6);
    while (strcmp(a, "(the end)") || strcmp(b, "(the end)")) {
        size_t i = 0;
        if (!strcmp(a, b)) { same++, line(f, a, sizeof a), line(g, b, sizeof b); continue; }
        while (i < sizeof apart / sizeof *apart && (apart[i].golden != golden || (apart[i].ours && strcmp(a, apart[i].ours)) || (apart[i].theirs && strcmp(b, apart[i].theirs)))) i++;
        if (i == sizeof apart / sizeof *apart) {
            printf("FAIL after %d lines of %s:\n   ours     %s\n   tinygrad %s\n", same, theirs, a, b), n = 1;
            break;
        }
        if (show && apart[i].why[0]) printf("   ours: %s; tinygrad's: %s (%s)\n", apart[i].ours ? a : "none", apart[i].theirs ? b : "none", apart[i].why);
        used++;
        if (apart[i].ours) line(f, a, sizeof a);
        if (apart[i].theirs) line(g, b, sizeof b);
    }
    fclose(f), fclose(g);
    int all = golden ? 11 : 23;
    if (!n && used != all) printf("FAIL %d of the %d known differences\n", used, all), n = 1; /* (12 at the start, each there with either version; 3 levels; 8 changes of the tables) */
    if (same < (golden ? 30 : 60)) printf("FAIL only %d lines are the same\n", same), n = 1;
    if (!n) printf("ok t_gsp: %s: %d lines as tinygrad's, %d known differences\n", golden ? "the golden image" : "the start and page tables", same, used);
    return n;
}

/* ---- the harder cases ---- */
static void hard(const char *dir, u32 dev, int system, int small_heap)
{
    char why[256] = "";
    struct gsp_bus b;
    struct fake *f = fake_new();
    fake_set(f, "vram", 16384), fake_set(f, "slow", 1), fake_set(f, "late", 1), fake_set(f, "scatter", 1), fake_set(f, "running", 1), fake_set(f, "dev", dev);
    fake_bus(f, &b);
    struct gsp *g = gsp_start(&b, dir, why);
    CHECK(g, "slow, late and scattered: %s", why);
    CHECK(fake_get(f, "resets") == 1, "%d resets, though firmware was running", fake_get(f, "resets"));
    if (!g) { bad += fake_get(f, "bad"), fake_del(f); return; }
    const struct gsp_static *s = gsp_info(g);
    CHECK(fake_get(f, "system") == system && fake_get(f, "small_heap") == small_heap, "%s: %d bytes, 0x%x", gsp_version(g), fake_get(f, "system"), fake_get(f, "small_heap"));
    CHECK(!strcmp(gsp_chip(g), "GB206") && gsp_vram(g) == 16384ull << 20, "the card is a %s with %llu", gsp_chip(g), gsp_vram(g));
    CHECK(s->nregions == 2 && s->region[1].reserved == 300ull << 20 && s->fb_length == 16384ull << 20 && s->bus_width == 128 && s->client == 0xc2000001
          && !strcmp(s->name, "a card that is not there"), "what it says of itself: %u regions, %s", s->nregions, s->name);
    objects(g);
    CHECK(!strcmp(fake_said(f), "Xid 31 (channel 5): a page is missing"), "it said: %s", fake_said(f));
    /* messages of all sizes: in one page, just more, a full record, many records; around the end of the queue, again and again */
    static const u32 size[] = {0, 1, 7, 8, 100, 3992, 3993, 4000, 4096, 8088, 8089, 30001, 65432, 65433, 65440, 130000, 253788 /* to the last slot */, 300003};
    static u8 p[300003];
    for (int k = 0; k < 60; k++) {
        u32 n = size[(size_t)k * 5 % (sizeof size / sizeof *size)], wrong = 0;
        for (u32 i = 0; i < n; i++) p[i] = (u8)(i * 7 + (i >> 8) + (u32)k);
        long e = gsp_rm_control(g, ROOT, SUB, 0x2080fffe, p, n);
        CHECK(!e, "a control of %u bytes: 0x%lx, %s", n, e, gsp_why(g));
        if (e) break;
        for (u32 i = 0; i < n; i++) wrong += p[i] != (u8)(i * 7 + (i >> 8) + (u32)k + 1);
        CHECK(!wrong, "a control of %u bytes: %u came back wrong", n, wrong);
        if (wrong) break;
    }
    /* what the firmware refuses is not the end */
    CHECK(gsp_rm_control(g, ROOT, SUB, 0x20800001, p, 4) == 0x56, "a control that it does not know");
    CHECK(gsp_rm_alloc(g, ROOT, 0xcf0000ff, 0xcf000003, 0x2080, p, 4) == 0x57, "a parent that is not there");
    CHECK(gsp_rm_free(g, ROOT, DEV, 0xcf0000ff) == 0x57, "an object that is not there");
    CHECK(!gsp_rm_free(g, ROOT, DEV, SUB) && fake_get(f, "objects") == 2, "free: %d objects", fake_get(f, "objects"));
    CHECK(!gsp_poll(g), "poll: %s", gsp_why(g));
    CHECK(!gsp_stop(g, why), "stop: %s", why);
    CHECK(!fake_get(f, "up") && !fake_get(f, "master") && fake_get(f, "resets") == 1, "it still runs");
    bad += fake_get(f, "bad");
    fake_del(f);
}
/* Each way to fail: the right words, and the card left without a way to memory that is no longer ours */
static void faults(const char *dir)
{
    static const struct { int fault; const char *why; int resets; } t[] = {
        {FAKE_DEAD, "the card does not answer", 1}, {FAKE_OTHER_CHIP, "the card is a AD10x: only GB20x", 1}, {FAKE_NO_BOOT, "the card's own boot does not end after a reset", 2},
        {FAKE_NO_RESET, "firmware runs on the card, and it cannot be reset", 0}, {FAKE_STUCK, "firmware runs on the card, even after a reset", 2},
        {FAKE_FSP_BUSY, "the FSP does not take messages", 1}, {FAKE_FSP_SILENT, "the FSP does not answer (0x0 0x4 0x8 0xc)", 1},
        {FAKE_FSP_REFUSES, "the FSP refuses the firmware's first program: error 0xa1", 1}, {FAKE_FSP_ODD, "the FSP's answer is none", 1},
        {FAKE_FMC_ERROR, "the firmware's first program found an error: 0x2c", 1}, {FAKE_LOCKED, "the GSP does not start (0x2400, mailbox", 1},
        {FAKE_NO_QUEUE, "the firmware does not open its queue (the GSP is halted", 1}, {FAKE_ODD_QUEUE, "the firmware's queue is of another kind", 1},
        {FAKE_NO_DONE, "the firmware's start: no answer in 30 s (the GSP is not halted", 1}, {FAKE_DONE_BAD, "the firmware could not start the card: status 0x40", 1},
        {FAKE_BAD_SUM, "a broken message from the firmware (function 0x1002", 1}, {FAKE_BAD_SEQ, "the firmware's message 2 came where 0 was due", 1},
        {FAKE_BAD_LIST, "the firmware's list of registers is broken", 1}, {FAKE_FALCON_STEP, "the firmware wants step 5 of its list done", 1},
        {FAKE_NEVER_READS, "message 65 to the firmware: no answer in 10 s", 1}, {FAKE_BAD_COUNT, "a broken message from the firmware (function 0x1002, 144 bytes, 20 pages", 1},
        {FAKE_NO_INFO, "the firmware does not say what card it is: status 0x31", 1}
    };
    char why[256];
    struct gsp_bus b;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        for (int late = 0; late < 2; late++) {
            struct fake *f = fake_new();
            fake_set(f, "fault", (u32)t[i].fault), fake_set(f, "late", (u32)late), fake_set(f, "slow", (u32)late), fake_set(f, "running", t[i].fault == FAKE_NO_RESET || t[i].fault == FAKE_STUCK);
            fake_bus(f, &b), why[0] = 0;
            struct gsp *g = gsp_start(&b, dir, why);
            CHECK(!g && !strncmp(why, t[i].why, strlen(t[i].why)), "fault %d: \"%s\", not \"%s\"", t[i].fault, g ? "it starts" : why, t[i].why);
            if (g) gsp_stop(g, why);
            CHECK(!fake_get(f, "master") && fake_get(f, "resets") == t[i].resets, "fault %d: %d resets, master %d", t[i].fault, fake_get(f, "resets"), fake_get(f, "master"));
            CHECK(!fake_get(f, "bad"), "fault %d", t[i].fault);
            fake_del(f);
        }
    static const struct { int fault; const char *why; } later[] = {
        {FAKE_CALL_SILENT, "message 103 to the firmware: no answer in 10 s"}, {FAKE_NO_UNLOAD, "message 47 to the firmware: no answer in 10 s"}, {FAKE_NO_HALT, "the firmware does not halt"}
    };
    for (int i = 0; i < 3; i++) {
        struct fake *f = fake_new();
        struct root r = {0};
        fake_set(f, "fault", (u32)later[i].fault), fake_bus(f, &b);
        struct gsp *g = gsp_start(&b, dir, why);
        CHECK(g, "fault %d: %s", later[i].fault, why);
        if (!g) { fake_del(f); continue; }
        long e = gsp_rm_alloc(g, ROOT, 0, ROOT, 0, &r, sizeof r);
        CHECK(e == (i ? 0 : -1), "fault %d: alloc says %ld", later[i].fault, e);
        gsp_u64 at = b.now(b.at);
        if (!i) CHECK(gsp_rm_free(g, ROOT, 0, ROOT) == -1 && gsp_poll(g) == -1 && b.now(b.at) == at, "after no answer it goes on");
        CHECK(gsp_stop(g, why) == -1 && !strncmp(why, later[i].why, strlen(later[i].why)), "fault %d: \"%s\", not \"%s\"", later[i].fault, why, later[i].why);
        CHECK(!fake_get(f, "master") && fake_get(f, "resets") == 1 && !fake_get(f, "bad"), "fault %d: it is not reset", later[i].fault);
        fake_del(f);
    }
}
/* Firmware that is not what it should be: a sentence, and no more than that */
static void files(const char *dir)
{
    static const struct { const char *file; long cut; long at; int byte; const char *why; } t[] = {
        {"gsp-570.190.bin", 40, -1, 0, "it ends too early"}, {"gsp-570.190.bin", 100000, -1, 0, "it ends too early"}, {"gsp-570.190.bin", -1, 0, 'X', "not an ELF file"},
        {"gsp-570.190.bin", -1, 0x3e, 200, "without names of sections"}, {"gsp-570.190.bin", -1, 64 + 700 * 4096 + 123, '4', "it is version 470.190"},
        {"fmc-570.190.bin", -1, 0x32, 0, "it has no section hash"}, {"fmc-570.190.bin", 3000, -1, 0, "it ends too early"}, {"fmc-570.190.bin", 0, -1, 0, "it ends too early"},
        {"bootloader-570.190.bin", -1, 0, 0, "not a bootloader"}, {"bootloader-570.190.bin", 5000, -1, 0, "it ends too early"}, {"bootloader-570.190.bin", -1, 24 + 43, 1, "its parts are not in it"},
        {"bootloader-570.190.bin", -2, -1, 0, "No such file"}
    };
    char why[256], path[600], tmp[600];
    struct gsp_bus b;
    static u8 all[4 << 20];
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, t[i].file), snprintf(tmp, sizeof tmp, "%s/kept", dir);
        rename(path, tmp);
        FILE *f = fopen(tmp, "rb");
        size_t n = fread(all, 1, sizeof all, f);
        fclose(f);
        if (t[i].at >= 0) all[t[i].at] = (u8)t[i].byte;
        if (t[i].cut >= 0) n = (size_t)t[i].cut;
        if (t[i].cut != -2) f = fopen(path, "wb"), fwrite(all, 1, n, f), fclose(f);
        struct fake *k = fake_new();
        fake_bus(k, &b), why[0] = 0;
        struct gsp *g = gsp_start(&b, dir, why);
        CHECK(!g && strstr(why, t[i].why), "file %zu, %s: \"%s\", not \"%s\"", i, t[i].file, why, t[i].why);
        if (g) gsp_stop(g, why);
        CHECK(!fake_get(k, "bad"), "file %zu", i);
        fake_del(k);
        rename(tmp, path);
    }
    struct fake *k = fake_new();
    fake_bus(k, &b);
    CHECK(!gsp_start(&b, "/nowhere", why) && !strcmp(why, "no firmware (gsp-570.144.bin or gsp-570.190.bin) in /nowhere"), "%s", why);
    fake_del(k);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, 0, _IOLBF, 0); /* (what a sanitizer ends does not write the rest) */
    if (argc >= 3 && !strcmp(argv[1], "firmware")) return firmware(argv[2], argc > 3 ? argv[3] : "570.190") != 0;
    if (argc == 3 && !strcmp(argv[1], "log")) return told(argv[2], "/dev/stdout") != 0;
    if (argc == 3 && !strcmp(argv[1], "golden")) return told_golden(argv[2], "/dev/stdout") != 0;
    if (argc == 4 && !strcmp(argv[1], "compare")) return compare(argv[2], argv[3], 1);
    char dir[] = "/tmp/t_gsp.XXXXXX", a[100], b[100], log[100], path[200];
    if (!mkdtemp(dir)) return perror(dir), 1;
    snprintf(a, sizeof a, "%s/190", dir), snprintf(b, sizeof b, "%s/144", dir), snprintf(log, sizeof log, "%s/log", dir);
    if (firmware(a, "570.190") || firmware(b, "570.144")) return printf("FAIL t_gsp: no room in /tmp\n"), 1;
    told(a, log);
    bad += compare(log, "tests/gsp_tinygrad.txt", 0);
    told_golden(a, log);
    bad += compare(log, "tests/gsp_golden.txt", 0);
    int was = bad;
    hard(a, 0, 936, 0x230000), hard(b, 5, 928, 0x220000);
    printf("%s t_gsp: slow and scattered, messages of all sizes\n", bad > was ? "FAIL" : "ok"), was = bad;
    bad += memory(a), bad += channels(a), was = bad;
    faults(a);
    printf("%s t_gsp: a card that fails\n", bad > was ? "FAIL" : "ok"), was = bad;
    files(a);
    printf("%s t_gsp: firmware that is broken\n", bad > was ? "FAIL" : "ok");
    static const char *const part[] = {"gsp", "fmc", "bootloader"};
    for (int i = 0; i < 6; i++) snprintf(path, sizeof path, "%s/%s-%s.bin", i < 3 ? a : b, part[i % 3], i < 3 ? "570.190" : "570.144"), unlink(path);
    unlink(log), rmdir(a), rmdir(b), rmdir(dir);
    return bad != 0;
}
