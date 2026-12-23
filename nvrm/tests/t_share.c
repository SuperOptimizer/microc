/* tests/t_share.c: one card for many processes at once (serve.c, own.c), the one that is not there (fakecard.c): each has
   its own addresses, channels and errors, and nothing of one that ends, however it does, is left. No GPU, no driver. */
#include "../nvrm.h"
#include "../share.h"
#include "fakevfio.h"
#include "fakefw.h"
#include "vadd_cubin.h"
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef nvrm_u64 u64;
static int bad;
#define CHECK(c, ...) ((c) ? (void)0 : (void)(printf("FAIL %s:%d: ", __FILE__, __LINE__), printf(__VA_ARGS__), printf("\n"), bad++))
static char why[256];
static unsigned window = 256, size = 16384;
static volatile int *flag; /* for all processes */
static void fresh(struct fake *f, int n) { (void)n, fake_set(f, "window", window), fake_set(f, "vram", size); }
static u64 ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000;
}
static int until(volatile int *f, int v) { for (u64 t = ms(); *f != v; usleep(200)) if (ms() - t > 20000) return -1; return 0; }

/* ---- the server, a process ---- */
static volatile int end;
static void ended(int s) { (void)s, end = 1; }
static pid_t server;
static void start(void)
{
    char path[200];
    share_path("#0", path, sizeof path), unlink(path);
    fflush(stdout), flag[0] = 0;
    if (!(server = fork())) {
        bad = 0;
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        signal(SIGTERM, ended);
        int r = serve("#0", getenv("NVRM_FW"), &end, 0, why);
        CHECK(!r, "the server: %s", why);
        CHECK(!fakevfio_left, "%d pages of the computer's memory are still the card's", fakevfio_left);
        fflush(stdout), _exit(bad || fakevfio_bad);
    }
    for (u64 t = ms(); access(path, F_OK) && ms() - t < 20000;) usleep(1000);
}
static void stop(int how)
{
    int s = -1;
    kill(server, how), waitpid(server, &s, 0);
    CHECK(how == SIGKILL ? WIFSIGNALED(s) : !s, "the server ended with 0x%x", s);
}
static pid_t run(int (*f)(int), int n) /* in a process of its own */
{
    fflush(stdout);
    pid_t p = fork();
    if (!p) { bad = 0, prctl(PR_SET_PDEATHSIG, SIGKILL); int r = f(n); fflush(stdout); exit(r || bad); }
    return p;
}
static void ends(pid_t p, int how)
{
    int s = -1;
    waitpid(p, &s, 0);
    CHECK(how ? WIFSIGNALED(s) && WTERMSIG(s) == how : !s, "a program ended with 0x%x", s);
}

/* ---- the clients ---- */
struct args { u64 a, b, c; int n; };
static int vadd(struct nvrm_dev *d, struct nvrm_kernel *k, u64 a, u64 b, u64 c, int n)
{
    struct args p = {a, b, c, n};
    unsigned grid[3] = {(unsigned)(n + 127) / 128, 1, 1}, block[3] = {128, 1, 1};
    return nvrm_launch(d, k, grid, block, &p, 28);
}
static struct nvrm_dev *dev(struct nvrm_kernel **k)
{
    struct nvrm_dev *d = 0;
    *k = 0;
    if (nvrm_open(0, &d, why) || !d || !(*k = nvrm_load(d, vadd_cubin, sizeof vadd_cubin, "vadd", why))) { CHECK(0, "open: %s", why); exit(1); }
    return d;
}
enum { N = 1000, B = N * 4 };
static void fill(float *a, float *b, float *c, int by) { for (int i = 0; i < N; i++) a[i] = (float)i, b[i] = (float)(2 * i + by), c[i] = -1; }
static int wrong(const float *c, int by) { int w = 0; for (int i = 0; i < N; i++) w += c[i] != (float)(3 * i + by); return w; }

/* memory of all kinds, at the same addresses as the others have theirs; launches, copies, both beside each other */
static int works(int me)
{
    struct nvrm_kernel *k;
    struct nvrm_dev *d = dev(&k);
    char t[256];
    CHECK(!strcmp(nvrm_name(d), "a card that is not there") && nvrm_pstate(d) == 2, "%s", nvrm_desc(d));
    char *own = malloc(3 * B + 8192), *q = own + 77 * me;
    flag[1 + me] = 1;
    for (int i = 0; i < 6; i++) until(&flag[1 + i], 1); /* (all are there at once) */
    for (int r = 0; r < 12; r++) {
        u64 v[4][3];
        float *x[3], by = (float)(1000 * me + r);
        for (int kind = 0; kind < 3; kind++) for (int i = 0; i < 3; i++) {
            void *p = nvrm_alloc(d, B + (size_t)(r * 70000), (int[]){NVRM_HOST, NVRM_VRAM_MAPPED, NVRM_VRAM}[kind], &v[kind][i]);
            CHECK(v[kind][i], "memory: %s", why);
            if (kind < 2 && !i) x[kind] = p;
        }
        CHECK(!nvrm_host_register(d, q, 3 * B + 64), "register: %s", why);
        x[2] = (float *)(((size_t)q + 63) & ~63ull), v[3][0] = (size_t)x[2];
        for (int kind = 0; kind < 3; kind++) {
            float *a = x[kind], *b = kind < 2 ? (float *)(size_t)v[kind][1] : a + N, *c = kind < 2 ? (float *)(size_t)v[kind][2] : b + N;
            fill(a, b, c, (int)by);
            u64 at = kind < 2 ? v[kind][0] : v[3][0], bt = kind < 2 ? v[kind][1] : at + B, ct = kind < 2 ? v[kind][2] : bt + B;
            nvrm_set_lane(d, r % 3);
            CHECK(!vadd(d, k, at, bt, ct, N) && !nvrm_sync(d) && !wrong(c, (int)by), "%d, round %d, kind %d: %d wrong: %s", me, r, kind, wrong(c, (int)by), why);
        }
        nvrm_set_lane(d, 0);
        fill(x[0], (float *)(size_t)v[0][1], (float *)(size_t)v[0][2], (int)by + 1);
        nvrm_copy(d, v[2][0], v[0][0], B);
        CHECK(!nvrm_copy_wait(d, nvrm_copy(d, v[2][1], v[0][1], B), 5000), "copy: %s", why);
        CHECK(!vadd(d, k, v[2][0], v[2][1], v[2][2], N) && !nvrm_sync(d) && !nvrm_copy_wait(d, nvrm_copy(d, v[0][2], v[2][2], B), 5000) && !wrong((float *)(size_t)v[0][2], (int)by + 1), "%d, round %d: the card's own memory: %s", me, r, why);
        if (nvrm_async_copy(d) == 2) {
            u64 s = nvrm_chan_copy(d, 1, v[1][2], v[2][2], B);
            CHECK(!nvrm_chan_wait(d, 1, s, 5000) && !wrong((float *)(size_t)v[1][2], (int)by + 1), "a copy engine: %s", why);
        } else CHECK(0, "no copy engines: %s", why);
        for (int kind = 0; kind < 3; kind++) for (int i = 0; i < 3; i++) CHECK(!nvrm_free(d, v[kind][i]), "free");
        if (r < 11 || me < 3) CHECK(!nvrm_host_unregister(d, q), "unregister: %s", why); /* (the others leave that to the end) */
    }
    CHECK(!nvrm_fault(d), "the end: %s", why);
    if (me < 3) memset(own, 0, 3 * B + 8192), free(own);
    if (me % 2) nvrm_close(d); /* (the others just end) */
    (void)t;
    return 0;
}
static struct own *look(u64 *left, int *objects) /* what is free of the card's memory, and what the firmware has */
{
    u64 all;
    struct own *o = own_open(0, why);
    CHECK(o, "open: %s", why);
    if (o) own_left(o, &all, left), CHECK(own_shared(o) && all > (u64)size - size / 16 - 300 << 20, "%llu bytes", all);
    usleep(5000);
    if (objects) *objects = fakevfio_look(0);
    return o;
}
static void at_once(void)
{
    u64 before, after;
    int had, have;
    pid_t p[6];
    struct own *o = look(&before, &had);
    if (!o) return;
    for (int r = 0; r < 2; r++) {
        for (int i = 0; i < 6; i++) flag[1 + i] = 0;
        for (int i = 0; i < 6; i++) p[i] = run(works, i);
        for (int i = 0; i < 6; i++) ends(p[i], 0);
    }
    own_close(o);
    if (!(o = look(&after, &have))) return;
    CHECK(before == after && had == have, "%llu bytes and %d objects are gone", before - after, have - had);
    own_close(o);
}
/* one that asks for an address that there is not: its error, and nobody else's */
static int goes_on(int me)
{
    struct nvrm_kernel *k;
    struct nvrm_dev *d = dev(&k);
    u64 h;
    float *x = nvrm_alloc(d, 3 * B, NVRM_HOST, &h);
    int n = 0;
    for (flag[1 + me] = 1; flag[0] < 5; n++) {
        fill(x, x + N, x + 2 * N, n);
        CHECK(!vadd(d, k, h, h + B, h + 2 * B, N) && !nvrm_sync(d) && !wrong(x + 2 * N, n), "round %d: %s", n, why);
        if (bad) break;
    }
    CHECK(!nvrm_fault(d), "it has another's error: %s", why);
    return 0;
}
static int faults(int i)
{
    const u64 none = 0x2100000000ull << 8;
    struct nvrm_kernel *k;
    struct nvrm_dev *d = dev(&k);
    u64 h, s, t = ms();
    char at[64];
    nvrm_alloc(d, B, NVRM_HOST, &h);
    CHECK(nvrm_async_copy(d) == 2 && !nvrm_set_lane(d, 3) && !nvrm_set_lane(d, 0), "channels: %s", why);
    if (i == 0) vadd(d, k, h, none, h, 8), nvrm_submit(d), s = nvrm_wait(d, nvrm_record(d, 0), 5000);
    else if (i == 1) nvrm_set_lane(d, 3), vadd(d, k, none, h, h, 8), nvrm_set_lane(d, 0), s = nvrm_chan_wait(d, 5, nvrm_chan_record(d, 5, 0), 5000);
    else if (i == 2) s = nvrm_copy_wait(d, nvrm_copy(d, none, h, 64), 5000);
    else s = nvrm_chan_wait(d, i - 2, nvrm_chan_copy(d, i - 2, h, none, 64), 5000);
    snprintf(at, sizeof at, "nothing is mapped at 0x%llx", none);
    static const char *const who[] = {"(lane 0)", "(lane 3)", "(copy)", "(async copy 0)", "(async copy 1)"};
    CHECK(s == (u64)-1 && nvrm_fault(d) == 1 && strstr(why, at) && strstr(why, who[i]) && strstr(why, "error 31"), "%s: %s", who[i], why);
    CHECK(ms() - t < 3000, "it took %llu ms", ms() - t);
    return 0;
}
static void errors(void)
{
    u64 before, after;
    struct own *o = look(&before, 0);
    pid_t p[2];
    if (!o) return;
    int stops = fakevfio_look(3);
    flag[0] = flag[1] = flag[2] = 0;
    for (int i = 0; i < 2; i++) p[i] = run(goes_on, i);
    for (int i = 0; i < 2; i++) CHECK(!until(&flag[1 + i], 1), "it does not start");
    for (int i = 0; i < 5; i++) ends(run(faults, i), 0), flag[0]++;
    for (int i = 0; i < 2; i++) ends(p[i], 0);
    CHECK(fakevfio_look(3) == stops + 5, "%d channels stopped", fakevfio_look(3) - stops);
    own_close(o), o = look(&after, 0);
    CHECK(before == after, "%llu bytes are gone", before - after);
    if (o) own_close(o);
}
/* one that is killed, with memory of all kinds, and work that never ends (it waits for what nobody says) */
static int killed(int how)
{
    struct nvrm_kernel *k;
    struct nvrm_dev *d = dev(&k);
    u64 h, v;
    char *own = malloc(5 << 20);
    float *x = nvrm_alloc(d, 3 * B, NVRM_HOST, &h);
    nvrm_alloc(d, 100 << 20, NVRM_VRAM, &v), nvrm_alloc(d, 1 << 20, NVRM_VRAM_MAPPED, &v);
    CHECK(!nvrm_host_register(d, own, 5 << 20), "register: %s", why);
    fill(x, x + N, x + 2 * N, 1);
    if (how) CHECK(nvrm_async_copy(d) == 2 && !nvrm_chan_acquire(d, 0, 1, 1u << 30), "acquire: %s", why);
    for (int i = 0; i < 50; i++) vadd(d, k, h, h + B, h + 2 * B, N);
    nvrm_submit(d), fflush(stdout);
    if (how == 2 && !fork()) until(&flag[2], 1), _exit(0); /* (a child has its files, too: that must not keep it alive) */
    flag[1] = 1;
    if (bad) exit(1);
    for (;;) pause();
}
static void kills(void)
{
    u64 before, after = 0;
    int had, have = 0;
    struct own *o = look(&before, &had);
    if (!o) return;
    int pages = fakevfio_look(1);
    for (int i = 0; i < 6; i++) {
        flag[1] = flag[2] = 0;
        pid_t p = run(killed, i % 3);
        CHECK(!until(&flag[1], 1), "it does not start");
        u64 all, t = ms();
        struct own_holder w[8];
        int n = own_holders(o, w, 8), k = 0;
        while (k < n && w[k].pid != (gsp_u32)p) k++;
        CHECK(n == 2 && k < n && w[k].bytes > 100 << 20, "%d have some of it; the other %llu bytes", n, k < n ? w[k].bytes : 0);
        kill(p, SIGKILL), ends(p, SIGKILL);
        do usleep(1000), own_left(o, &all, &after), have = fakevfio_look(0); while ((after != before || have != had || fakevfio_look(1) != pages) && ms() - t < 5000);
        CHECK(after == before && have == had && fakevfio_look(1) == pages, "%llu bytes, %d objects and %d pages are gone", before - after, have - had, fakevfio_look(1) - pages);
        flag[2] = 1;
    }
    own_close(o);
}
/* the card is full: who comes waits until somebody gives some back */
static int greedy(int n)
{
    struct own *o = own_open(0, why);
    u64 all, left;
    (void)n;
    if (!o) return printf("FAIL %s\n", why), 1;
    own_left(o, &all, &left);
    CHECK(own_alloc(o, GSP_VRAM, left - (16 << 20), 0x5000000000, why), "all of it: %s", why);
    CHECK(!own_alloc(o, GSP_VRAM, 1 << 30, 0x6000000000 + 0x1000000000, why) && strstr(why, "are free"), "more than all: %s", why);
    flag[1] = 1, until(&flag[2], 1), usleep(700000);
    own_close(o);
    return 0;
}
static void full(void)
{
    struct nvrm_kernel *k;
    u64 h, t;
    flag[1] = flag[2] = 0;
    pid_t p = run(greedy, 0);
    CHECK(!until(&flag[1], 1), "it does not start");
    t = ms(), flag[2] = 1;
    struct nvrm_dev *d = dev(&k); /* (its local memory needs more than that) */
    CHECK(ms() - t >= 400, "it did not wait");
    float *x = nvrm_alloc(d, 3 * B, NVRM_HOST, &h);
    fill(x, x + N, x + 2 * N, 3);
    CHECK(!vadd(d, k, h, h + B, h + 2 * B, N) && !nvrm_sync(d) && !wrong(x + 2 * N, 3), "after it: %s", why);
    ends(p, 0), nvrm_close(d);
}
/* a child of a client: it has nothing of it; and can have the card itself */
static int forks(int n)
{
    struct nvrm_kernel *k;
    struct nvrm_dev *d = dev(&k);
    u64 h;
    float *x = nvrm_alloc(d, 3 * B, NVRM_HOST, &h);
    (void)n, fill(x, x + N, x + 2 * N, 4);
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        nvrm_forget();
        CHECK(msync((void *)(size_t)h, 4096, MS_ASYNC) == -1, "the parent's memory is there");
        flag[0] = 5;
        exit(goes_on(0) || bad);
    }
    ends(p, 0);
    CHECK(!vadd(d, k, h, h + B, h + 2 * B, N) && !nvrm_sync(d) && !wrong(x + 2 * N, 4), "the parent: %s", why);
    return 0;
}
/* the card's end, and the server's, while somebody has it */
static int told(int which)
{
    struct nvrm_kernel *k;
    struct nvrm_dev *d = dev(&k);
    u64 h, t;
    nvrm_alloc(d, B, NVRM_HOST, &h);
    CHECK(!nvrm_chan_acquire(d, 0, 1, 1u << 30) || nvrm_async_copy(d), "acquire: %s", why);
    flag[1 + which] = 1, t = ms();
    u64 s = nvrm_wait(d, nvrm_record(d, 0) + 5, 20000);
    CHECK(s == (u64)-1 && nvrm_fault(d) == 1 && ms() - t < 15000 && strstr(why, flag[0] == 1 ? "came where" : flag[0] == 2 ? "was ended" : "has ended"), "what it is told: %s", why);
    CHECK(!nvrm_alloc(d, 4096, NVRM_HOST, &h) && !h, "memory after the end");
    nvrm_close(d);
    return 0;
}
static void the_end(void)
{
    pid_t p[2];
    for (int how = 1; how < 4; how++) {
        flag[0] = how, flag[1] = flag[2] = 0;
        for (int i = 0; i < 2; i++) p[i] = run(told, i);
        for (int i = 0; i < 2; i++) CHECK(!until(&flag[1 + i], 1), "it does not start");
        usleep(20000);
        if (how == 1) {
            struct own *o = own_open(0, why);
            u64 all, left;
            fakevfio_trouble(FAKE_BAD_SEQ), usleep(50000);
            if (o) own_left(o, &all, &left), own_pstate(o);
            for (int i = 0; i < 2; i++) ends(p[i], 0);
            if (o) own_close(o);
            flag[0] = 5, ends(run(goes_on, 0), 0); /* (the server has started it again) */
            continue;
        }
        stop(how == 2 ? SIGTERM : SIGKILL);
        for (int i = 0; i < 2; i++) ends(p[i], 0);
        if (how == 2) start();
    }
    struct own *o = own_open(0, why); /* a socket is there, but nobody: then it is ours alone */
    CHECK(o && !own_shared(o), "without the server: %s", why);
    if (o) own_close(o);
}
static void talk(void) /* who asks nonsense is told so, or thrown out */
{
    struct own_mem *m;
    struct own *o = own_open(0, why);
    if (!o) { CHECK(0, "%s", why); return; }
    CHECK(!own_alloc(o, 7, 4096, 0x5000000000, why) && !own_alloc(o, GSP_HOST, 0, 0x5000000000, why) && !own_alloc(o, GSP_VRAM, 4096, GSP_VA_ITS, why), "memory");
    CHECK((m = own_alloc(o, GSP_VRAM_SEEN, 4096, 0x5000000000, why)) && !own_alloc(o, GSP_HOST, 4096, 0x5000000000, why) && strstr(why, "not free"), "twice: %s", why);
    memset((void *)0x5000000000, 1, 4096);
    CHECK(!own_free(o, m, why) && own_alloc(o, GSP_HOST, 4096, 0x5000000000, why), "and again: %s", why);
    void *p = mmap((void *)0x5100000000, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    for (int kind = GSP_VRAM_SEEN; kind <= GSP_HOST; kind++) CHECK(p == (void *)0x5100000000 && !own_alloc(o, kind, 4096, 0x5100000000, why) && strstr(why, "something is there") + !!strstr(why, "File exists"), "where something is: %s", why);
    munmap(p, 4096);
    CHECK((m = own_alloc(o, GSP_HOST, 4096, 0x5100000000, why)) && !own_free(o, m, why), "and then: %s", why);
    struct gsp_ring r;
    CHECK(own_ring(o, 99, &r, why) == -1 && strstr(why, "no engine 99"), "a ring: %s", why);
    own_close(o);
}

int main(int argc, char **argv) /* [MB]: the card's memory; for a system that has as much itself, if it does not leave out of a file what nobody has written */
{
    if (argc > 1) size = (unsigned)atoi(argv[1]);
    char dir[] = "/tmp/t_share.XXXXXX", path[100];
    flag = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (!mkdtemp(dir) || firmware(dir, "570.190")) return printf("FAIL t_share: no room in /tmp\n"), 1;
    setenv("NVRM_FW", dir, 1), setenv("NVRM_GSP", "1", 1), setenv("NVRM_SERVE", dir, 1);
    int err = dup(2), f = open("/dev/null", O_RDWR);
    dup2(f, 2); /* (what nvrm says by itself: memory that is refused is meant to be) */
#define DO(what, name) { int was = bad; what; printf("%s t_share: " name "\n", bad > was ? "FAIL" : "ok"), fflush(stdout); }
    for (int flat = 0; flat < 2; flat++) {
        window = flat ? 256 : size, fakevfio_new = fresh, fakevfio_share(flat);
        printf("-- %s I/O MMU, the CPU sees %u MB\n", flat ? "without an" : "with an", window);
        start();
        DO(talk(), "what is refused")
        DO(at_once(), "six programs at once")
        DO(errors(), "one's error is nobody else's")
        DO(kills(), "programs that are killed")
        DO(full(), "a full card")
        DO(ends(run(forks, 0), 0), "a program that forks")
        DO(the_end(), "the firmware's end, and the server's")
    }
    dup2(err, 2);
    static const char *const part[] = {"gsp", "fmc", "bootloader"};
    for (int i = 0; i < 3; i++) snprintf(path, sizeof path, "%s/%s-570.190.bin", dir, part[i]), unlink(path);
    snprintf(path, sizeof path, "%s/#0", dir), unlink(path), rmdir(dir);
    return bad != 0;
}
