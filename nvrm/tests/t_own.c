/* tests/t_own.c: nvrm.h on a card that nvrm started itself (own.c), the one that is not there (fakecard.c): what a program
   sees must be as with the kernel's driver. No GPU, no driver. */
#include "../nvrm.h"
#include "../own.h"
#include "fakevfio.h"
#include "fakefw.h"
#include "vadd_cubin.h"
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
/* (not <pthread.h>: sassy, whose directory is searched, has a file of the name that it asks for) */
int pthread_create(unsigned long *t, const void *how, void *(*f)(void *), void *at), pthread_join(unsigned long t, void **r);

typedef nvrm_u64 u64;
typedef gsp_u32 u32;
static int bad;
#define CHECK(c, ...) ((c) ? (void)0 : (void)(printf("FAIL %s:%d: ", __FILE__, __LINE__), printf(__VA_ARGS__), printf("\n"), bad++))
static char why[256];
static unsigned window = 256;
static const char *setting;
static unsigned value;
static void fresh(struct fake *f, int n) { (void)n, fake_set(f, "window", window); if (setting) fake_set(f, setting, value); }
static int card(const char *what) { return fake_get(fakevfio_card[0], what); }

static struct nvrm_dev *dev(int n)
{
    struct nvrm_dev *d = 0;
    why[0] = 0;
    CHECK(!nvrm_open(n, &d, why) && d, "open %d: %s", n, why);
    return d;
}
static void shut(struct nvrm_dev *d)
{
    if (!d) return;
    nvrm_close(d);
    CHECK(!fakevfio_left, "%d pages of the computer's memory are still the card's", fakevfio_left);
    bad += fakevfio_bad, fakevfio_bad = 0;
}
static struct nvrm_kernel *kernel(struct nvrm_dev *d, const char *name)
{
    struct nvrm_kernel *k = nvrm_load(d, vadd_cubin, sizeof vadd_cubin, name, why);
    CHECK(k, "%s: %s", name, why);
    return k;
}
struct args { u64 a, b, c; int n; };
static int vadd(struct nvrm_dev *d, struct nvrm_kernel *k, u64 a, u64 b, u64 c, int n)
{
    struct args p = {a, b, c, n};
    unsigned grid[3] = {(unsigned)(n + 127) / 128, 1, 1}, block[3] = {128, 1, 1};
    if (n == 1) grid[0] = block[0] = 1;
    return nvrm_launch(d, k, grid, block, &p, 28);
}
static void fill(float *a, float *b, float *c, int n, int by) { for (int i = 0; i < n; i++) a[i] = (float)i, b[i] = (float)(2 * i + by), c[i] = -1; }
static int wrong(const float *c, int n, int by) { int w = 0; for (int i = 0; i < n; i++) w += c[i] != (float)(3 * i + by); return w; }

/* what there is, before anything is asked of it */
static void facts(void)
{
    struct nvrm_dev *d = 0, *e;
    char t[256] = "";
    unsigned char id[16];
    int v[6], a, b;
    u64 total, left;
    fakevfio_count = 2;
    CHECK(nvrm_driver_ok(t, 256) == 1 && nvrm_count() == 2, "%d cards: %s", nvrm_count(), t);
    CHECK(nvrm_ident(2, &d, why) == -1 && !d && strstr(why, "GPU 2 without the kernel's driver: there is no card #2"), "card 2: %s", why);
    CHECK(!nvrm_ident(1, &d, why), "card 1: %s", why);
    CHECK(nvrm_ident(1, &e, why) == -1 && strstr(why, "somebody has it"), "twice: %s", why);
    if (d) {
        nvrm_props(d, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]), nvrm_uuid(d, id), nvrm_cc(d, &a, &b);
        CHECK(v[0] == 26 && v[1] == 1 && v[2] == 1 && !v[3] && v[4] == 128 && v[5] == 6 << 20, "%d SMs, at %d:%d:%d, %d bits, %d bytes", v[0], v[3], v[1], v[2], v[4], v[5]);
        CHECK(!strcmp(nvrm_name(d), "a card that is not there") && id[0] == 0xa0 && id[15] == 0xaf && a == 12 && !b && nvrm_pstate(d) == 2, "%s, %x, %d.%d, P%d", nvrm_name(d), id[0], a, b, nvrm_pstate(d));
        CHECK(strstr(nvrm_desc(d), "sm_version 0xa04, 3 GPCs x 5 TPCs x 2 SMs, 24 warps/SM; compute 0xcec0") && strstr(nvrm_desc(d), "firmware 570.190"), "%s", nvrm_desc(d));
        CHECK(!nvrm_mem_info(d, &total, &left) && total > 15ull << 30 && left > 15ull << 30 && left <= total, "%llu of %llu", left, total);
        CHECK(!nvrm_fault(d) && !nvrm_busy(d) && !nvrm_done(d), "it does something");
        shut(d);
    }
    fakevfio_count = 0, setenv("NVRM_GSP", "1", 1);
    CHECK(!nvrm_driver_ok(t, 256) && strstr(t, "vfio has no NVIDIA GPU") && !nvrm_count(), "without a card: %s", t);
    fakevfio_count = 1, setenv("NVRM_GSP", "0", 1);
    CHECK(!nvrm_driver_ok(t, 256) == !!access("/sys/module/nvidia/version", F_OK), "the kernel's driver: %s", t);
    if (access("/dev/nvidiactl", F_OK)) {
        CHECK(!nvrm_count(), "%d cards of the kernel's driver", nvrm_count());
        unsetenv("NVRM_GSP");
        CHECK(nvrm_driver_ok(t, 256) && nvrm_count() == 1, "by itself: %s", t);
    }
    setenv("NVRM_GSP", "1", 1);
    char *fw = strdup(getenv("NVRM_FW"));
    setenv("NVRM_FW", "/nowhere", 1);
    CHECK(nvrm_open(0, &d, why) == -1 && strstr(why, "/nowhere"), "without firmware: %s", why);
    setenv("NVRM_FW", fw, 1), free(fw);
    for (value = 2, setting = "full"; value < 1500; value += value < 40 ? 7 : 400) { /* the computer's memory ends somewhere */
        if (!nvrm_ident(0, &d, why)) {
            CHECK(nvrm_start(d, why) == -1 && strstr(why, "of the computer's memory"), "%u pages: %s", value, why);
            shut(d);
        } else CHECK(strstr(why, "none"), "%u pages: %s", value, why);
        bad += fakevfio_bad, fakevfio_bad = 0;
    }
    setting = 0;
}
/* the card has at va what the CPU has at p */
static int same(u64 va, const void *p, u64 n)
{
    for (u64 o = 0, page; o < n; o += page - ((va + o) & (page - 1))) {
        int host;
        u64 at = fake_look(fakevfio_card[0], va + o, &host, &page);
        const char *q = at == ~0ull ? 0 : host ? fake_at(fakevfio_card[0], at) : (char *)fake_window(fakevfio_card[0]) + at;
        if (host && page > 4096) page = 4096;
        if (!q || memcmp(q, (const char *)p + o, 16)) return 0;
    }
    return 1;
}
static void memory(void)
{
    static const size_t size[] = {1, 4096, 5000, 65536, 100000, 1 << 20, 3 << 20, (8 << 20) + 1, 20 << 20};
    struct nvrm_dev *d = dev(0), *of;
    u64 total, left, now, va, base, n;
    int kind, objects;
    if (!d) return;
    CHECK(!nvrm_start(d, why), "start: %s", why);
    nvrm_mem_info(d, &total, &left), objects = card("objects");
    for (int k = 0; k < 3; k++) for (size_t i = 0; i < sizeof size / sizeof *size; i++) {
        char *p = nvrm_alloc(d, size[i], k, &va), t[16];
        CHECK(va && (k == NVRM_VRAM ? !p : p == (char *)(size_t)va), "kind %d, %zu bytes at 0x%llx", k, size[i], va);
        if (!va) continue;
        CHECK(va % (size[i] >= 2 << 20 ? 2 << 20 : 65536) == 0 && (k == NVRM_VRAM) == (va >= 0x140000000000ull), "kind %d, %zu bytes at 0x%llx", k, size[i], va);
        if (p) {
            memset(t, 'a' + (int)i, sizeof t);
            for (size_t o = 0; o + 16 <= size[i]; o += 4096) memcpy(p + o, t, 16);
            if (size[i] >= 4096) CHECK(same(va, p, size[i] & ~4095ull), "kind %d, %zu bytes: not the same for the card", k, size[i]);
        }
        CHECK(!nvrm_range(va + size[i] - 1, &base, &n, &kind, &of) && base == va && n >= size[i] && kind == k && of == d && nvrm_mapped(d, va, size[i]), "range");
        nvrm_mem_info(d, &total, &now);
        CHECK(k == NVRM_HOST ? now == left : now + size[i] <= left && now + size[i] + (4 << 20) > left, "kind %d, %zu bytes took %llu", k, size[i], left - now);
        CHECK(!nvrm_free(d, va) && nvrm_range(va, 0, 0, 0, 0) == -1 && nvrm_free(d, va) == -1, "free");
        if (p) { /* (nothing is there for the CPU, either) */
            void *q = mmap(p, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | 0x100000, -1, 0);
            CHECK(q == p, "it is still there");
            if (q != MAP_FAILED) munmap(q, 4096);
            q = mmap(p + n - 4096, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | 0x100000, -1, 0);
            CHECK(q == p + n - 4096, "its end is still there");
            if (q != MAP_FAILED) munmap(q, 4096);
        }
        nvrm_mem_info(d, &total, &now);
        CHECK(now == left, "kind %d, %zu bytes: %llu are gone", k, size[i], left - now);
    }
    time_t t0 = time(0);
    CHECK(!nvrm_alloc(d, 100ull << 30, NVRM_VRAM, &va) && !va && time(0) - t0 < 5, "100 GB, after %d s", (int)(time(0) - t0));
    CHECK(!nvrm_alloc(d, left + (64 << 20), NVRM_VRAM, &va) && !va && time(0) - t0 < 5, "more than there is, after %d s", (int)(time(0) - t0)); /* (nobody will give some back) */
    void *p = nvrm_alloc_host_at(d, NVRM_PRINTF_VA, NVRM_PRINTF_SIZE);
    CHECK(p == (void *)NVRM_PRINTF_VA && !nvrm_alloc_host_at(d, NVRM_PRINTF_VA, 4096) && !nvrm_free(d, NVRM_PRINTF_VA), "at an address: %p", p);
    /* more than the CPU's window holds goes to the computer's memory */
    if (window < 1000) {
        p = nvrm_alloc(d, (size_t)window << 20, NVRM_VRAM_MAPPED, &va);
        CHECK(p && !nvrm_range(va, 0, 0, &kind, 0) && kind == NVRM_HOST && !nvrm_free(d, va), "more than the window");
    }
    CHECK(card("objects") == objects, "%d objects more", card("objects") - objects);
    /* the program's own */
    char *m = malloc(3 << 20), *q = m + 100;
    CHECK(!nvrm_host_register(d, q, 2 << 20), "register");
    memset(q, 0x77, 2 << 20);
    CHECK(same(((size_t)q + 4095) & ~4095ull, (char *)(((size_t)q + 4095) & ~4095ull), (2 << 20) - 8192), "registered, but elsewhere");
    CHECK(nvrm_host_register(d, q, 4096) == -1, "registered twice");
    CHECK(!nvrm_host_unregister(d, q) && nvrm_host_unregister(d, q) == -1, "unregister");
    CHECK(!nvrm_host_register(d, q, 2 << 20) && !nvrm_host_unregister(d, q), "and again");
    memset(m, 0, 3 << 20), free(m);
    nvrm_alloc(d, 5 << 20, NVRM_VRAM, &va), nvrm_alloc(d, 5 << 20, NVRM_HOST, &va), nvrm_alloc(d, 5000, NVRM_VRAM_MAPPED, &va); /* (left for the end) */
    shut(d);
    CHECK(nvrm_range(va, 0, 0, 0, 0) == -1, "memory of a card that is closed");
}

/* a kernel on memory of each kind; copies; dynamic shared memory; the module's data */
static void kernels(void)
{
    enum { N = 10000, B = N * 4 };
    struct nvrm_dev *d = dev(0);
    struct nvrm_kernel *k = d ? kernel(d, "vadd") : 0, *e = d ? kernel(d, "empty") : 0;
    u64 v[3], h[3], m[3], s;
    float *x[3], *y[3];
    if (!k || !e) { shut(d); return; }
    for (int i = 0; i < 3; i++) x[i] = nvrm_alloc(d, B, NVRM_HOST, &h[i]), y[i] = nvrm_alloc(d, B, NVRM_VRAM_MAPPED, &m[i]), nvrm_alloc(d, B, NVRM_VRAM, &v[i]);
    fill(x[0], x[1], x[2], N, 5), fill(y[0], y[1], y[2], N, 9);
    CHECK(!vadd(d, k, h[0], h[1], h[2], N) && !vadd(d, k, m[0], m[1], m[2], N), "launch: %s", why);
    CHECK(!nvrm_wait(d, nvrm_submit(d), 2000) && !wrong(x[2], N, 5) && !wrong(y[2], N, 9), "sums: %s", why);
    s = nvrm_copy(d, v[0], h[0], B), s = nvrm_copy(d, v[1], h[1], B);
    CHECK(!nvrm_copy_wait(d, s, 2000), "copy: %s", why);
    memset(x[2], 0, B);
    CHECK(!vadd(d, k, v[0], v[1], v[2], N) && !nvrm_sync(d) && !nvrm_copy_wait(d, nvrm_copy(d, h[2], v[2], B), 2000) && !wrong(x[2], N, 5), "sums in the card's memory: %s", why);
    unsigned g[3] = {2, 3, 1}, b[3] = {4, 2, 2};
    for (unsigned dyn = 0; dyn < 90000; dyn += 17000) { /* (one that writes one word) */
        ((u32 *)x[0])[1] = 0;
        CHECK(!nvrm_launch_dyn(d, e, g, b, dyn, (u64[]){h[0] + 4}, 8) && !nvrm_sync(d) && ((u32 *)x[0])[1] == 1, "%u bytes of shared memory: %s", dyn, why);
    }
    CHECK(nvrm_kernel_info(k)->nparams == 4 && nvrm_kernel_info(k)->psize == 28, "vadd's parameters");
    CHECK(!nvrm_load(d, vadd_cubin, sizeof vadd_cubin, "nothing", why), "a kernel that there is not");
    CHECK(card("launches") > 5 && !card("stops"), "%d launches", card("launches"));
    shut(d);
}
/* Many launches, each on the result of that before: chained, more than the ring of their descriptions holds; at once or together */
static void many(int eager)
{
    enum { N = 9000 };
    struct nvrm_dev *d = dev(0);
    struct nvrm_kernel *k = d ? kernel(d, "vadd") : 0;
    u64 va, t;
    if (!k) { shut(d); return; }
    float *p = nvrm_alloc(d, (N + 1) * 4, NVRM_VRAM_MAPPED, &va);
    u64 *ts = nvrm_alloc(d, 4096, NVRM_HOST, &t);
    p[0] = 1, nvrm_set_eager(d, eager);
    int e = 0, w = 0;
    nvrm_record(d, t);
    for (int i = 0; i < N && !e; i++) {
        e = vadd(d, k, va + 4 * (u64)i, va, va + 4 * (u64)i + 4, 1);
        if (i % 1000 == 999) nvrm_record(d, 0);
    }
    u64 s = nvrm_record(d, t + 16);
    CHECK(!e && !nvrm_wait(d, s, 5000) && nvrm_done(d) >= s && !nvrm_busy(d), "%d launches: %s", N, why);
    for (int i = 0; i <= N; i++) w += p[i] != (float)(i + 1);
    CHECK(!w && card("launches") == N, "%d of %d are wrong, %d launches", w, N, card("launches"));
    CHECK(ts[0] == 1 && ts[2] == 1 && ts[1] && ts[3] > ts[1], "times: %llu %llu", ts[1], ts[3]);
    shut(d);
}
/* Kernels and copies beside each other, each waiting for the other where it is told to */
static void beside(void)
{
    enum { N = 1000, B = N * 4 };
    struct nvrm_dev *d = dev(0);
    struct nvrm_kernel *k = d ? kernel(d, "vadd") : 0;
    u64 h, v, s, t;
    if (!k) { shut(d); return; }
    float *x = nvrm_alloc(d, 40 * B, NVRM_HOST, &h);
    nvrm_alloc(d, 40 * B, NVRM_VRAM, &v);
    u64 *ts = nvrm_alloc(d, 4096, NVRM_HOST, &t);
    CHECK(nvrm_async_copy(d) == 2, "%d copy engines: %s", nvrm_async_copy(d), why);
    fill(x, x + N, x + 2 * N, N, 3);
    for (int i = 1; i < NVRM_NLANES; i++) {
        u64 at = v + (u64)(4 * i) * B;
        s = nvrm_chan_copy(d, 1, at, h, 2 * B);                              /* there */
        CHECK(s && !nvrm_set_lane(d, i) && !nvrm_chan_acquire(d, i + 2, 1, s), "lane %d: %s", i, why);
        CHECK(!vadd(d, k, at, at + B, at + 2 * B, N) && !vadd(d, k, at + 2 * B, at, at + 3 * B, N), "lane %d: %s", i, why);
        s = nvrm_chan_record(d, i + 2, i % 2 ? t + 32 * (u64)i : 0);
        CHECK(s && !nvrm_set_lane(d, 0) && !nvrm_chan_acquire(d, 2, i + 2, s), "lane %d: %s", i, why);
        s = nvrm_chan_copy(d, 2, h + (u64)(3 * i) * B, at + 2 * B, 2 * B);   /* and back */
        CHECK(!nvrm_chan_wait(d, 2, s, 2000) && nvrm_chan_done(d, 2) >= s, "back: %s", why);
        CHECK(!wrong(x + 3 * i * N, N, 3), "lane %d: %d wrong", i, wrong(x + 3 * i * N, N, 3));
        int w = 0;
        for (int j = 0; j < N; j++) w += x[(3 * i + 1) * N + j] != (float)(4 * j + 3);
        CHECK(!w, "lane %d: the second: %d wrong", i, w);
        if (i % 2) CHECK(ts[4 * i] == 1 && ts[4 * i + 1], "lane %d: no time", i);
    }
    s = nvrm_chan_record(d, 1, t);
    CHECK(!nvrm_chan_wait(d, 1, s, 2000) && ts[0] == 1 && ts[1], "a copy's time");
    CHECK(nvrm_set_lane(d, NVRM_NLANES) == -1 && nvrm_chan_acquire(d, 0, 1, s) == 0 && !nvrm_sync(d) && !card("stops"), "sync: %s", why);
    shut(d);
}
static void graphs(void)
{
    enum { N = 500, B = N * 4, L = 300 };
    struct nvrm_dev *d = dev(0);
    struct nvrm_kernel *k = d ? kernel(d, "vadd") : 0;
    u64 h, v, s = 0;
    if (!k) { shut(d); return; }
    float *x = nvrm_alloc(d, 8 * B, NVRM_HOST, &h);
    nvrm_alloc(d, 8 * B, NVRM_VRAM, &v);
    struct nvrm_graph *g = nvrm_graph_begin(d, L + 1);
    int e = !g, a, b;
    if (g) { /* up; c = a + b; L times c = a + c; down */
        a = nvrm_graph_copy(d, 1, v, h, 2 * B, 0), e |= a < 0 || nvrm_graph_join(d, 1 << a);
        e |= vadd(d, k, v, v + B, v + 2 * B, N);
        for (int i = 0; i < L; i++) e |= vadd(d, k, v, v + 2 * B, v + 2 * B, N);
        b = nvrm_graph_copy(d, 2, h + 2 * B, v + 2 * B, B, 0), e |= b < 0;
        struct nvrm_graph *q = nvrm_graph_pause(d); /* (something that is not the graph's) */
        x[4 * N] = 4, x[4 * N + 1] = 5, e |= q != g || vadd(d, k, h + 4 * B, h + 4 * B + 4, h + 4 * B + 8, 1), nvrm_graph_resume(d, q);
        e |= nvrm_graph_end(d, g);
    }
    CHECK(!e, "a graph: %s", why);
    for (int r = 0; r < 4 && !e; r++) {
        fill(x, x + N, x + 2 * N, N, r);
        s = nvrm_graph_launch(d, g);
        CHECK(s && !nvrm_wait(d, s, 5000), "replay %d: %s", r, why);
        int w = 0;
        for (int i = 0; i < N; i++) w += x[2 * N + i] != (float)((L + 3) * i + r);
        CHECK(!w, "replay %d: %d wrong", r, w);
    }
    CHECK(x[4 * N + 2] == 9, "what was done in a pause: %g", x[4 * N + 2]);
    if (g) nvrm_graph_free(d, g);
    CHECK(!nvrm_sync(d), "sync: %s", why);
    shut(d);
}
/* an address without memory: what it says, which channel's it is, and that all can be had again */
static void faults(void)
{
    const u64 none = 0x2100000000ull << 8;
    for (int i = 0; i < 5; i++) {
        struct nvrm_dev *d = dev(0);
        struct nvrm_kernel *k = d ? kernel(d, "vadd") : 0;
        u64 h, s;
        char at[64];
        if (!k) { shut(d); return; }
        nvrm_alloc(d, 4096, NVRM_HOST, &h);
        CHECK(nvrm_async_copy(d) == 2 && !nvrm_set_lane(d, 3) && !nvrm_set_lane(d, 0), "channels");
        if (i == 0) vadd(d, k, h, none, h, 8), nvrm_submit(d), s = nvrm_wait(d, nvrm_record(d, 0), 2000);
        else if (i == 1) nvrm_set_lane(d, 3), vadd(d, k, none, h, h, 8), nvrm_set_lane(d, 0), s = nvrm_chan_wait(d, 5, nvrm_chan_record(d, 5, 0), 2000);
        else if (i == 2) s = nvrm_copy_wait(d, nvrm_copy(d, none, h, 64), 2000);
        else s = nvrm_chan_wait(d, i - 2, nvrm_chan_copy(d, i - 2, h, none, 64), 2000);
        snprintf(at, sizeof at, "nothing is mapped at 0x%llx", none);
        static const char *const who[] = {"(lane 0)", "(lane 3)", "(copy)", "(async copy 0)", "(async copy 1)"};
        CHECK(s == (u64)-1 && nvrm_fault(d) == 1 && strstr(why, at) && strstr(why, who[i]) && strstr(why, "error 31"), "%s: %s", who[i], why);
        CHECK(card("stops") == 1 && nvrm_fault(d) && !nvrm_free(d, h), "after it: %s", why);
        shut(d);
    }
}
/* a card that does nothing: what is said of it (once in a process), of a lane that keeps its launches and of one that does not */
static void hangs(void)
{
    char t[4096];
    struct nvrm_dev *d = dev(0);
    struct nvrm_kernel *k = d ? kernel(d, "vadd") : 0;
    FILE *f = tmpfile();
    u64 h;
    if (!k || !f) { CHECK(0, "no room"); shut(d); return; }
    nvrm_alloc(d, 4096, NVRM_HOST, &h);
    CHECK(!nvrm_set_lane(d, 3) && !nvrm_set_lane(d, 0), "lanes: %s", why);
    fake_set(fakevfio_card[0], "fault", FAKE_HANGS);
    nvrm_set_lane(d, 3), vadd(d, k, h, h + 1024, h + 2048, 8), nvrm_submit(d);
    nvrm_set_lane(d, 0), vadd(d, k, h, h + 1024, h + 2048, 8), nvrm_submit(d);
    fflush(stderr);
    int was = dup(2);
    dup2(fileno(f), 2);
    u64 s = nvrm_wait(d, nvrm_record(d, 0), 50);
    fflush(stderr), dup2(was, 2), close(was);
    ssize_t n = pread(fileno(f), t, sizeof t - 1, 0);
    t[n > 0 ? n : 0] = 0, fclose(f);
    CHECK(s == (u64)-1 && strstr(t, "hang: lane 0") && strstr(t, "hang: lane 3") && strstr(t, "launch 2 ") && strstr(t, "vadd, heads a submission"), "%s: %s", why, t);
    fake_set(fakevfio_card[0], "fault", 0);
    nvrm_close(d), bad += fakevfio_bad, fakevfio_bad = 0;
}
/* the firmware talks nonsense: that is an error, too, and stays one */
static void nonsense(void)
{
    struct nvrm_dev *d = dev(0);
    struct nvrm_kernel *k = d ? kernel(d, "vadd") : 0;
    u64 h;
    if (!k) { shut(d); return; }
    nvrm_alloc(d, 4096, NVRM_HOST, &h);
    fake_set(fakevfio_card[0], "fault", FAKE_BAD_SUM);
    vadd(d, k, h, 0x2100000000ull << 8, h, 8), nvrm_submit(d);
    CHECK(nvrm_wait(d, nvrm_record(d, 0), 2000) == (u64)-1 && nvrm_fault(d) == 1 && !strstr(why, "error 0") && !strstr(why, "stopped the channel"), "nonsense: %s", why);
    fake_set(fakevfio_card[0], "fault", 0);
    CHECK(nvrm_fault(d) == 1, "forgotten");
    nvrm_close(d), bad += fakevfio_bad, fakevfio_bad = 0; /* (all it had goes with it) */
    CHECK(msync((void *)(size_t)h, 4096, MS_ASYNC) == -1, "its memory is still there");
}
/* own.h by itself: what fails leaves nothing behind; and many threads at once */
static struct own *own;
static void *thread(void *at)
{
    int n = (int)(size_t)at;
    char w[256];
    struct gsp_rc r;
    struct own_mem *m[8] = {0};
    for (int i = 0; i < 400; i++) {
        int k = i % 8;
        u64 va = 0x4000000000ull + ((u64)n << 32) + ((u64)k << 24), all, left;
        if (m[k] && own_free(own, m[k], w)) return w[0] ? "free" : "?";
        if (!(m[k] = own_alloc(own, (int[]){GSP_VRAM, GSP_VRAM_SEEN, GSP_HOST}[(i / 8 + n) % 3], 4096u << i % 5, va, w))) return printf("FAIL %s\n", w), "alloc";
        own_left(own, &all, &left);
        if (own_stopped(own, &r, w)) return "stopped";
    }
    for (int k = 0; k < 8; k++) if (own_free(own, m[k], w)) return "free at the end";
    return 0;
}
static void alone(void)
{
    const u64 at = 0x3000000000;
    char w[256] = "";
    u64 all, left, now;
    struct own_mem *m, *n;
    unsigned long t[4];
    fakevfio_new = fresh, setting = 0;
    if (!(own = own_open(0, w))) { CHECK(0, "open: %s", w); return; }
    own_left(own, &all, &left);
    int pages = card("pages");
    for (int k = 0; k < 2; k++) { /* something is there already: the program's, then the card's */
        int kind = k ? GSP_HOST : GSP_VRAM_SEEN;
        void *p = mmap((void *)at, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        CHECK(p == (void *)at && !own_alloc(own, kind, 9000, at, w) && *w, "kind %d where something is", kind);
        own_left(own, &all, &now);
        CHECK(now == left && card("pages") == pages, "kind %d: %llu bytes and %d pages are gone", kind, left - now, card("pages") - pages);
        munmap(p, 4096);
        CHECK((m = own_alloc(own, kind, 9000, at, w)), "kind %d: %s", kind, w);
        CHECK(!own_alloc(own, GSP_VRAM, 4096, at, w) && strstr(w, "not free"), "kind %d, twice: %s", kind, w);
        memset((void *)at, 5, kind == GSP_HOST ? 12288 : 9000);
        CHECK(!own_free(own, m, w), "free: %s", w);
    }
    CHECK((m = own_alloc(own, GSP_VRAM, 4096, at, w)) && !own_alloc(own, GSP_HOST, 4096, at, w), "a card's address, for both");
    CHECK(!own_free(own, m, w) && (n = own_alloc(own, GSP_HOST, 4096, at, w)) && !own_free(own, n, w), "and then: %s", w);
    for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, thread, (void *)(size_t)i);
    for (int i = 0; i < 4; i++) { void *r; pthread_join(t[i], &r); CHECK(!r, "thread %d: %s", i, (char *)r); }
    own_left(own, &all, &now);
    CHECK(now == left && card("pages") == pages, "%llu bytes and %d pages are gone", left - now, card("pages") - pages);
    own_close(own), bad += fakevfio_bad + !!fakevfio_left, fakevfio_bad = 0;
}
/* two cards: one's memory for the other */
static void two(void)
{
    enum { N = 1000 };
    fakevfio_count = 2;
    struct nvrm_dev *d = dev(0), *e = dev(1);
    struct nvrm_kernel *k = d && e ? kernel(d, "vadd") : 0, *l = k ? kernel(e, "vadd") : 0;
    u64 h, base;
    int kind;
    if (l) {
        float *x = nvrm_alloc(d, 16 * N, NVRM_HOST, &h);
        fill(x, x + N, x + 2 * N, N, 1), x[3 * N] = 0;
        CHECK(!nvrm_host_register(e, x, 16 * N) && nvrm_mapped(e, h, 16 * N) && !nvrm_range(h, &base, 0, &kind, 0) && kind == NVRM_HOST, "for the other: %s", why);
        CHECK(!vadd(d, k, h, h + 4 * N, h + 8 * N, N) && !nvrm_sync(d) && !vadd(e, l, h, h + 8 * N, h + 12 * N, N) && !nvrm_sync(e), "both: %s", why);
        CHECK(!wrong(x + 2 * N, N, 1) && x[3 * N + 7] == 4 * 7 + 1, "sums of both");
        CHECK(!nvrm_host_unregister(e, x) && !nvrm_free(d, h), "free: %s", why);
    }
    shut(d), shut(e), fakevfio_count = 1;
}
/* A program that ends without closing the card, and one that forks: whose the card is, stops it */
static int child(int how);
static int expect; /* 1: the card must have stopped at the end; 2: must not */
static void last(void)
{
    if (!expect) return;
    int runs = fakevfio_card[0] && (card("up") || card("master"));
    if (runs != (expect == 2)) printf("FAIL t_own: at the program's end the card %s\n", runs ? "still runs" : "was stopped"), fflush(stdout), _exit(1);
    if (fakevfio_card[0] && card("bad")) _exit(1);
}
static int child(int how)
{
    struct nvrm_dev *d;
    u64 va;
    atexit(last);
    if (!(d = dev(0)) || !kernel(d, "vadd") || !nvrm_alloc(d, 1 << 20, NVRM_HOST, &va)) return 1;
    memset((void *)(size_t)va, 1, 1 << 20);
    expect = 1;
    if (!how) return bad;
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        expect = 2;
        if (how == 1) { /* (it does not touch it) */
            nvrm_forget(), nvrm_forget();
            CHECK(fakevfio_forgot == 1, "forgot %d", fakevfio_forgot);
            CHECK(msync((void *)(size_t)va, 1 << 20, MS_ASYNC) == -1, "the card's memory is the child's, too");
            CHECK(nvrm_count() == 1 && nvrm_range(va, 0, 0, 0, 0) == -1, "after a fork");
        }
        exit(bad);
    }
    int s = -1;
    waitpid(p, &s, 0);
    CHECK(!s, "the child ended with 0x%x", s);
    CHECK(((char *)(size_t)va)[5] == 1 && !nvrm_sync(d), "the parent's memory: %s", why);
    return bad;
}
/* programs that somebody else runs, who finds the card's memory where the card has it (fake_runner, fake_mirror) */
static u32 ran, its_error;
static u32 runs(void *f, const struct fake_launch *l, gsp_u64 *at)
{
    struct args p;
    memcpy(&p, l->bank + 224, 28);
    fake_mirror(f), ran++;
    CHECK(l->code && l->size >= 0x39c && l->shared >= 0x400 && l->block[0] == 128 && l->block[1] == 1 && l->grid[1] == 1 && l->grid[2] == 1, "the launch: %u bytes, %u shared, blocks of %u", l->size, l->shared, l->block[0]);
    if (its_error) return *at = 0x1234567000, its_error;
    const float *a = (float *)(size_t)p.a, *b = (float *)(size_t)p.b;
    float *c = (float *)(size_t)p.c;
    for (u32 i = 0; i < (u32)p.n && i < l->grid[0] * 128; i++) c[i] = a[i] + b[i];
    return 0;
}
static void is_strange(struct fake *f, int n) { (void)n, fake_set(f, "window", window), fake_set(f, "strange", 1), fake_runner(f, runs, f); }
static int there(u64 va) { return !msync((void *)(size_t)(va & ~4095ull), 4096, MS_ASYNC); } /* is anything at that address in this process? */
static void others(void)
{
    enum { N = 1 << 20, B = N * 4 };
    fakevfio_new = is_strange, fakevfio_count = 2;
    for (int k = 0; k < 3; k++) { /* the memory's kinds */
        struct nvrm_dev *d[2] = {dev(0), dev(1)};
        u64 va[2][4] = {{0}}, h[2], more[2];
        float *host[2];
        if (!d[0] || !d[1]) return;
        for (int i = 0; i < 2; i++) CHECK(!nvrm_start(d[i], why), "start: %s", why);
        struct nvrm_kernel *v[2] = {kernel(d[0], "vadd"), kernel(d[1], "vadd")};
        ran = 0;
        for (int r = 0; r < 6; r++) for (int i = 0; i < 2; i++) { /* the two take turns; and each time the memory is another */
            host[i] = nvrm_alloc(d[i], 3 * B, NVRM_HOST, &h[i]);
            for (int j = 0; j < 3; j++) nvrm_alloc(d[i], B + (size_t)(r * 100000), k, &va[i][j]);
            fill(host[i], host[i] + N, host[i] + 2 * N, N, r + i);
            nvrm_copy(d[i], va[i][0], h[i], B), nvrm_copy(d[i], va[i][1], h[i] + B, B);
            CHECK(!nvrm_copy_wait(d[i], nvrm_copy(d[i], va[i][2], h[i] + 2 * B, B), 2000), "copies: %s", why);
            CHECK(!vadd(d[i], v[i], va[i][0], va[i][1], va[i][2], N - r) && !nvrm_sync(d[i]), "vadd: %s", why);
            CHECK(there(va[i][2]), "the memory is not there");
            CHECK(!nvrm_copy_wait(d[i], nvrm_copy(d[i], h[i] + 2 * B, va[i][2], B), 2000), "back: %s", why);
            int w = wrong(host[i] + 2 * N, N, r + i);
            CHECK(w == r && (!r || host[i][3 * N - 1] == -1), "kind %d, round %d, card %d: %d wrong", k, r, i, w);
            for (int j = 0; j < 3; j++) nvrm_free(d[i], va[i][j]);
            nvrm_free(d[i], h[i]);
            nvrm_alloc(d[i], B, NVRM_HOST, &more[i]);
            host[i] = (float *)(size_t)more[i];
            CHECK(!vadd(d[i], v[i], more[i], more[i], more[i], 5) && !nvrm_sync(d[i]), "after that: %s", why);
            CHECK(!there(va[i][2]), "freed memory is still there");
            nvrm_free(d[i], more[i]);
        }
        CHECK(ran == 24, "%u launches", ran);
        its_error = 31;
        CHECK(!vadd(d[0], v[0], 0, 0, 0, 200) && nvrm_sync(d[0]) && nvrm_fault(d[0]) && !nvrm_fault(d[1]), "its error is not told");
        its_error = 0;
        shut(d[1]), shut(d[0]);
    }
    fakevfio_new = fresh, fakevfio_count = 1;
}
static void ends(void)
{
    char how[4];
    for (int i = 0; i < 3; i++) {
        int s = -1;
        fflush(stdout), snprintf(how, sizeof how, "%d", i);
        pid_t p = fork();
        if (!p) execl("/proc/self/exe", "t_own", "end", how, (char *)0), _exit(9);
        waitpid(p, &s, 0);
        CHECK(!s, "a program that ends (%d): 0x%x", i, s);
    }
}

int main(int argc, char **argv)
{
    fakevfio_new = fresh;
    if (argc == 3 && !strcmp(argv[1], "end")) return child(atoi(argv[2])) != 0;
    char dir[] = "/tmp/t_own.XXXXXX", log[64], path[100];
    if (!mkdtemp(dir) || firmware(dir, "570.190")) return printf("FAIL t_own: no room in /tmp\n"), 1;
    setenv("NVRM_FW", dir, 1), setenv("NVRM_GSP", "1", 1), setenv("NVRM_WAIT_MS", "2000", 0); /* (what waits longer waits for ever) */
    snprintf(log, sizeof log, "%s/log", dir); /* (what nvrm says by itself: memory that is refused is meant to be) */
    int err = dup(2), f = open(log, O_RDWR | O_CREAT | O_TRUNC, 0600);
    dup2(f, 2);
#define DO(what, name) { int was = bad; what; printf("%s t_own: " name "\n", bad > was ? "FAIL" : "ok"), fflush(stdout); }
    DO(facts(), "what card it is; without one, without firmware, without memory")
    for (int i = 0; i < 2; i++) { /* the CPU sees a part of the card's memory, or all */
        window = i ? 16384 : 256;
        printf("-- the CPU sees %u MB of the card's memory\n", window);
        DO(memory(), "memory of all kinds, registered memory")
        DO(kernels(), "a kernel, copies")
        DO((many(0), many(1)), "9000 launches in a chain, together and at once")
        DO(beside(), "8 lanes and 2 copy engines, waiting for each other")
        DO(graphs(), "a graph with copies in it, 4 times")
    }
    DO(faults(), "errors: whose they are, and after them")
    DO(hangs(), "a card that does nothing")
    DO(nonsense(), "firmware that talks nonsense")
    DO(alone(), "own.h: what fails leaves nothing; 4 threads")
    DO(two(), "two cards")
    DO(others(), "programs that another runs, on two cards in turn")
    DO(ends(), "programs that end, and that fork")
    dup2(err, 2);
    char t[4096];
    ssize_t n = pread(f, t, sizeof t - 1, 0);
    t[n > 0 ? n : 0] = 0;
    int ended = 0; /* (the firmware that talked nonsense: what of it did not end) */
    for (char *q = t; (q = strstr(q, "the card's end: a broken message")); q++) ended++;
    for (char *q = t; (q = strstr(q, "the card's end")); q++) ended += !!strncmp(q, "the card's end: a broken message", 32);
    if (!strstr(t, "107374182400 bytes of device memory refused") || ended != 2 || strstr(t, "hang")) printf("FAIL t_own: it said: %s\n", t), bad++;
    static const char *const part[] = {"gsp", "fmc", "bootloader"};
    for (int i = 0; i < 3; i++) snprintf(path, sizeof path, "%s/%s-570.190.bin", dir, part[i]), unlink(path);
    unlink(log), rmdir(dir);
    return bad != 0;
}
