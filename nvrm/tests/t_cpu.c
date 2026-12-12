/* tests/t_cpu.c: nvrm's CPU-side checks, no GPU or driver needed (make test).
   - the GPU address layout: each process its own random bases (two processes timesliced on one GPU must not have
     different code at one address), every region's allocations aligned, apart from the others', the low region (QMDs,
     constant banks: 32-bit QMD pointers, address >> 8) under 1 TB, all below the shared and local windows;
     NVRM_VARAND=0 the fixed layout */
#include "../nvrm.c"
#include <stdio.h>
#include <stddef.h>
#include <sys/wait.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__), printf(__VA_ARGS__), printf("\n"), bad = 1; } } while (0)

/* a child's layout: the first address of each region, after a few allocations of each */
static void layout(u64 out[3])
{
    int fd[2];
    if (pipe(fd)) { perror("pipe"); exit(2); }
    pid_t p = fork();
    if (!p) { /* (a new process image: a fork would keep this one's layout) */
        char a[16];
        snprintf(a, sizeof a, "%d", fd[1]);
        execl("/proc/self/exe", "t_cpu", "layout", a, (char *)0);
        _exit(1);
    }
    close(fd[1]);
    if (read(fd[0], out, 3 * sizeof *out) != (ssize_t)(3 * sizeof *out)) { printf("FAIL: no layout from the child\n"); exit(1); }
    close(fd[0]);
    waitpid(p, 0, 0);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "layout")) {
        u64 v[3];
        for (int r = 0; r < 3; r++) v[r] = va_take(0, 4096, 4096, r);
        return write(atoi(argv[2]), v, sizeof v) != (ssize_t)sizeof v;
    }
    /* this process: aligned, increasing, in range */
    u64 last[3] = {0};
    for (int i = 0; i < 200; i++)
        for (int r = 0; r < 3; r++) {
            const u64 al = (u64)4096 << (i % 10), sz = (u64)(i * 7919 % 64 + 1) << 20;
            u64 v = va_take(0, sz, al, r);
            CHECK(!(v & (al - 1)), "region %d: 0x%llx not aligned to 0x%llx", r, v, al);
            CHECK(v >= last[r], "region %d goes back: 0x%llx after 0x%llx", r, v, last[r]);
            last[r] = v + sz;
        }
    CHECK(last[VA_LOW] < (1ull << 40), "low region past 1 TB: 0x%llx (QMD pointers are 32-bit >> 8)", last[VA_LOW]);
    CHECK(last[VA_LOW] <= 0x20000000000ull, "low reaches code: 0x%llx", last[VA_LOW]);
    CHECK(last[VA_CODE] <= 0x140000000000ull, "code reaches high: 0x%llx", last[VA_CODE]);
    CHECK(last[VA_HIGH] < 0x729300000000ull, "high reaches the shared / local windows: 0x%llx", last[VA_HIGH]);
    /* processes: different bases (random 2 MB steps), unless NVRM_VARAND=0 */
    u64 a[3], b[3], c[3];
    unsetenv("NVRM_VARAND");
    layout(a), layout(b);
    for (int r = 0; r < 3; r++) CHECK(a[r] != b[r], "region %d at the same base in two processes: 0x%llx", r, a[r]);
    setenv("NVRM_VARAND", "0", 1);
    layout(b), layout(c);
    for (int r = 0; r < 3; r++) CHECK(b[r] == c[r], "NVRM_VARAND=0: region %d differs 0x%llx 0x%llx", r, b[r], c[r]);
    CHECK(b[VA_LOW] == 0x1000000000ull && b[VA_CODE] == 0x20000000000ull && b[VA_HIGH] == 0x140000000000ull,
          "NVRM_VARAND=0: not the fixed layout");
    printf("%s t_cpu: address layout\n", bad ? "FAIL" : "ok");
    /* the drivers' parameter layouts (open-gpu-kernel-modules 580.65.06 .. 621.73.04) */
    int b0 = bad;
    CHECK(sizeof(NV_CHANNEL_ALLOC) == 368, "NV_CHANNEL_ALLOC_PARAMS is %zu bytes, 580-595's are 368", sizeof(NV_CHANNEL_ALLOC));
    CHECK(offsetof(NV_CHANNEL_ALLOC, hUserdMemory) == 32 && offsetof(NV_CHANNEL_ALLOC, userdOffset) == 64, "channel offsets");
    CHECK(sizeof(NV_CHANNEL_GROUP_ALLOC) == 32 && sizeof(NV_CTXSHARE_ALLOC) == 16, "group %zu / context share %zu: 620's are 32 / 16",
          sizeof(NV_CHANNEL_GROUP_ALLOC), sizeof(NV_CTXSHARE_ALLOC));
    {
        NV_CHANNEL_ALLOC p;
        u8 o[sizeof p + 8];
        memset(&p, 0, sizeof p);
        p.hVASpace = 0x11, p.hUserdMemory[0] = 0x22, p.userdOffset[0] = 0x33, p.tpcConfigID = 0x44, p.hObjectError = 0x55;
        CHECK(chan_params(&p, 595, o) == 368 && !memcmp(o, &p, 368), "595: the struct as it is");
        u32 w;
        u64 q;
        CHECK(chan_params(&p, 610, o) == 376, "610: 376 bytes");
        memcpy(&w, o + 28, 4); CHECK(w == 0x11, "610: hVASpace at 28");
        memcpy(&w, o + 32, 4); CHECK(w == 0, "610: hHandleVASpace 0 at 32");
        memcpy(&w, o + 36, 4); CHECK(w == 0x22, "610: hUserdMemory at 36");
        memcpy(&q, o + 72, 8); CHECK(q == 0x33, "610: userdOffset at 72");
        memcpy(&w, o + offsetof(NV_CHANNEL_ALLOC, tpcConfigID) + 8, 4); CHECK(w == 0x44, "610: tpcConfigID 8 bytes on");
        memcpy(&w, o, 4); CHECK(w == 0x55, "610: hObjectError first");
    }
    {   /* (this machine's driver, if any: only that the call answers) */
        char w[200] = "";
        int ok = nvrm_driver_ok(w, sizeof w);
        printf("   nvrm_driver_ok: %d%s%s\n", ok, w[0] ? ", " : "", w);
    }
    printf("%s t_cpu: driver layouts\n", bad && !b0 ? "FAIL" : "ok");
    return bad;
}
