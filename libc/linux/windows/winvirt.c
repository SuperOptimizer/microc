/* winvirt.c - files that Linux programs read and Windows has not: what of /proc, /etc and /dev is asked for, made
   when it is opened. */
#include "win.h"

struct text { char *p; long n, cap; };
static void grow(struct text *t, long k)
{
    if (t->n + k + 1 <= t->cap) return;
    const long c = (t->n + k) * 2 + 4096;
    char *q = __w_alloc((size_t)c);
    if (!q) return;
    if (t->p) memcpy(q, t->p, (size_t)t->n);
    __w_free(t->p);
    t->p = q; t->cap = c;
}
static void put(struct text *t, const char *s, long n) { grow(t, n); if (t->n + n < t->cap) memcpy(t->p + t->n, s, (size_t)n), t->n += n; }
static void str(struct text *t, const char *s) { put(t, s, L(strlen(s))); }
static void num(struct text *t, U8 v, int base, int width)
{
    char b[32];
    int k = 32;
    do b[--k] = "0123456789abcdef"[v % (U8)base]; while ((v /= (U8)base) != 0);
    while (32 - k < width) b[--k] = base == 16 ? '0' : ' ';
    put(t, b + k, 32 - k);
}
static void kb(struct text *t, const char *name, U8 bytes) { str(t, name); str(t, ":"); num(t, bytes >> 10, 10, 9); str(t, " kB\n"); }

struct mem { U4 cb, faults; U8 peakws, ws, r[4], commit, peakcommit; };
struct minfo { char *base, *abase; U4 aprot, p0; U8 size; U4 state, prot, type, p1; };
static void status(struct text *t)
{
    struct mem m = {.cb = 72};
    W w[PATHW];
    char b[PATHW];
    K(K32GetProcessMemoryInfo, -1, L(&m), 72);
    K(GetModuleFileNameW, 0, L(w), PATHW);
    if (__w_utf8(w, b, sizeof b) < 0) b[0] = 0;
    const char *s = strrchr(b, '/');
    str(t, "Name:\t"); str(t, s ? s + 1 : b);
    str(t, "\nState:\tR (running)\nTgid:\t"); num(t, (U8)K0(GetCurrentProcessId), 10, 0);
    str(t, "\nPid:\t"); num(t, (U8)K0(GetCurrentProcessId), 10, 0);
    str(t, "\nPPid:\t"); num(t, (U8)__syscall(110, 0, 0, 0, 0, 0, 0), 10, 0);
    str(t, "\nTracerPid:\t0\nUid:\t1000\t1000\t1000\t1000\nGid:\t1000\t1000\t1000\t1000\n");
    kb(t, "VmPeak", m.peakcommit); kb(t, "VmSize", m.commit); kb(t, "VmHWM", m.peakws); kb(t, "VmRSS", m.ws);
    kb(t, "VmData", m.commit); kb(t, "VmSwap", 0);
}
static void statm(struct text *t)
{
    struct mem m = {.cb = 72};
    K(K32GetProcessMemoryInfo, -1, L(&m), 72);
    num(t, m.commit >> 12, 10, 0); str(t, " "); num(t, m.ws >> 12, 10, 0); str(t, " 0 0 0 "); num(t, m.commit >> 12, 10, 0); str(t, " 0\n");
}
static void self_stat(struct text *t)
{
    struct mem m = {.cb = 72};
    U8 tm[4];
    K(K32GetProcessMemoryInfo, -1, L(&m), 72);
    K(GetProcessTimes, -1, L(&tm[0]), L(&tm[1]), L(&tm[2]), L(&tm[3]));
    num(t, (U8)K0(GetCurrentProcessId), 10, 0); str(t, " (self) R "); num(t, (U8)__syscall(110, 0, 0, 0, 0, 0, 0), 10, 0);
    str(t, " 0 0 0 0 0 "); num(t, m.faults, 10, 0); str(t, " 0 0 0 "); num(t, tm[3] / 100000, 10, 0); str(t, " "); num(t, tm[2] / 100000, 10, 0);
    str(t, " 0 0 20 0 1 0 0 "); num(t, m.commit, 10, 0); str(t, " "); num(t, m.ws >> 12, 10, 0);
    for (int i = 25; i <= 52; i++) str(t, " 0");
    str(t, "\n");
}
static void maps(struct text *t)
{
    struct minfo m;
    for (char *a = 0; K(VirtualQuery, L(a), L(&m), sizeof m); a = m.base + m.size) {
        if (m.state != 0x1000) { if (m.base + m.size < a) break; continue; }
        const U4 p = m.prot & 255;
        num(t, (U8)m.base, 16, 8); str(t, "-"); num(t, (U8)m.base + m.size, 16, 8);
        str(t, p == 1 ? " ---" : p == 2 ? " r--" : p == 4 || p == 8 ? " rw-" : p == 0x10 ? " --x" : p == 0x20 ? " r-x" : " rwx");
        str(t, m.type == 0x40000 ? "s" : "p"); str(t, " 00000000 00:00 0");
        if (m.type != 0x20000) {
            W w[PATHW];
            char b[PATHW];
            const long n = m.type == 0x1000000 ? K(GetModuleFileNameW, L(m.abase), L(w), PATHW - 1) : 0;
            if (n && __w_utf8(w, b, sizeof b) > 0) {
                str(t, "                   "); str(t, b);
                if (strstr(b, "nvcuda.dll")) str(t, " (libcuda.so.1)"); /* what programs look for */
            }
        }
        str(t, "\n");
    }
}
static void meminfo(struct text *t)
{
    struct { U4 len, load; U8 total, avail, totalpf, availpf, x[3]; } m = {.len = 64};
    K(GlobalMemoryStatusEx, L(&m));
    kb(t, "MemTotal", m.total); kb(t, "MemFree", m.avail); kb(t, "MemAvailable", m.avail);
    kb(t, "Buffers", 0); kb(t, "Cached", 0);
    kb(t, "SwapTotal", m.totalpf > m.total ? m.totalpf - m.total : 0); kb(t, "SwapFree", m.availpf > m.avail ? m.availpf - m.avail : 0);
    kb(t, "CommitLimit", m.totalpf); kb(t, "Committed_AS", m.totalpf - m.availpf);
}

static void cpuid(unsigned leaf, unsigned sub, unsigned *r)
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "0"(leaf), "2"(sub));
}
static void cpuinfo(struct text *t)
{
    static const struct { unsigned leaf; unsigned char sub, reg, bit; char os; const char *name; } fl[] = {
        /* os: 1 needs the ymm registers saved, 2 the zmm ones, 3 the tiles */
        {1, 0, 3, 0, 0, "fpu"}, {1, 0, 3, 4, 0, "tsc"}, {1, 0, 3, 8, 0, "cx8"}, {1, 0, 3, 15, 0, "cmov"}, {1, 0, 3, 23, 0, "mmx"},
        {1, 0, 3, 24, 0, "fxsr"}, {1, 0, 3, 25, 0, "sse"}, {1, 0, 3, 26, 0, "sse2"}, {1, 0, 3, 28, 0, "ht"},
        {0x80000001, 0, 3, 27, 0, "rdtscp"}, {0x80000001, 0, 3, 29, 0, "lm"},
        {1, 0, 2, 0, 0, "pni"}, {1, 0, 2, 1, 0, "pclmulqdq"}, {1, 0, 2, 9, 0, "ssse3"}, {1, 0, 2, 12, 1, "fma"}, {1, 0, 2, 13, 0, "cx16"},
        {1, 0, 2, 19, 0, "sse4_1"}, {1, 0, 2, 20, 0, "sse4_2"}, {1, 0, 2, 22, 0, "movbe"}, {1, 0, 2, 23, 0, "popcnt"}, {1, 0, 2, 25, 0, "aes"},
        {1, 0, 2, 26, 0, "xsave"}, {1, 0, 2, 28, 1, "avx"}, {1, 0, 2, 29, 1, "f16c"}, {1, 0, 2, 30, 0, "rdrand"}, {1, 0, 2, 31, 0, "hypervisor"},
        {0x80000001, 0, 2, 0, 0, "lahf_lm"}, {0x80000001, 0, 2, 5, 0, "abm"}, {0x80000001, 0, 2, 6, 0, "sse4a"}, {0x80000001, 0, 2, 8, 0, "3dnowprefetch"},
        {7, 0, 1, 0, 0, "fsgsbase"}, {7, 0, 1, 3, 0, "bmi1"}, {7, 0, 1, 5, 1, "avx2"}, {7, 0, 1, 8, 0, "bmi2"}, {7, 0, 1, 9, 0, "erms"},
        {7, 0, 1, 16, 2, "avx512f"}, {7, 0, 1, 17, 2, "avx512dq"}, {7, 0, 1, 18, 0, "rdseed"}, {7, 0, 1, 19, 0, "adx"},
        {7, 0, 1, 21, 2, "avx512ifma"}, {7, 0, 1, 23, 0, "clflushopt"}, {7, 0, 1, 24, 0, "clwb"}, {7, 0, 1, 28, 2, "avx512cd"},
        {7, 0, 1, 29, 0, "sha_ni"}, {7, 0, 1, 30, 2, "avx512bw"}, {7, 0, 1, 31, 2, "avx512vl"}, {7, 1, 0, 4, 1, "avx_vnni"}, {7, 1, 0, 5, 2, "avx512_bf16"},
        {7, 0, 2, 1, 2, "avx512vbmi"}, {7, 0, 2, 6, 2, "avx512_vbmi2"}, {7, 0, 2, 8, 0, "gfni"}, {7, 0, 2, 9, 1, "vaes"}, {7, 0, 2, 10, 1, "vpclmulqdq"},
        {7, 0, 2, 11, 2, "avx512_vnni"}, {7, 0, 2, 12, 2, "avx512_bitalg"}, {7, 0, 2, 14, 2, "avx512_vpopcntdq"}, {7, 0, 3, 14, 0, "serialize"},
        {7, 0, 3, 22, 3, "amx_bf16"}, {7, 0, 3, 23, 2, "avx512_fp16"}, {7, 0, 3, 24, 3, "amx_tile"}, {7, 0, 3, 25, 3, "amx_int8"},
        {7, 1, 0, 21, 3, "amx_fp16"}, {7, 1, 0, 23, 1, "avx_ifma"}, {7, 1, 3, 4, 1, "avx_vnni_int8"}, {7, 1, 3, 5, 1, "avx_ne_convert"}, {7, 1, 3, 10, 1, "avx_vnni_int16"}};
    unsigned r[4], sig[4], xcr = 0, hi, top;
    char vendor[13] = {0}, brand[49] = {0}, flags[1200];
    int fn = 0;
    cpuid(0, 0, r);
    top = r[0];
    memcpy(vendor, &r[1], 4); memcpy(vendor + 4, &r[3], 4); memcpy(vendor + 8, &r[2], 4);
    cpuid(0x80000000, 0, r);
    if (r[0] >= 0x80000004) for (unsigned i = 0; i < 3; i++) { cpuid(0x80000002 + i, 0, r); memcpy(brand + 16 * i, r, 16); }
    cpuid(1, 0, sig);
    if (sig[2] >> 27 & 1) __asm__ volatile("xgetbv" : "=a"(xcr), "=d"(hi) : "c"(0));
    const int os = (xcr & 6) == 6 ? (xcr & 0xe0) == 0xe0 ? 2 : 1 : 0, tiles = (xcr & 0x60000) == 0x60000;
    for (int i = 0; i < ARRAY(fl); i++) {
        if (fl[i].leaf < 0x80000000 && fl[i].leaf > top) continue;
        if (fl[i].leaf == 7 && fl[i].sub) { cpuid(7, 0, r); if (r[0] < fl[i].sub) continue; }
        cpuid(fl[i].leaf, fl[i].sub, r);
        if (!(r[fl[i].reg] >> fl[i].bit & 1) || (fl[i].os == 3 ? !tiles : fl[i].os > os)) continue;
        const int k = (int)strlen(fl[i].name);
        if (fn) flags[fn++] = ' ';
        memcpy(flags + fn, fl[i].name, (size_t)k); fn += k;
    }
    flags[fn] = 0;
    const unsigned fam = (sig[0] >> 8 & 15) + ((sig[0] >> 8 & 15) == 15 ? sig[0] >> 20 & 255 : 0);
    const unsigned model = (sig[0] >> 4 & 15) | (((sig[0] >> 8 & 15) == 6 || (sig[0] >> 8 & 15) == 15) ? sig[0] >> 12 & 0xf0 : 0);
    unsigned mhz = 0;
    if (top >= 0x16) { cpuid(0x16, 0, r); mhz = r[0] & 0xffff; }
    /* cores: groups of processors that share one (SYSTEM_LOGICAL_PROCESSOR_INFORMATION) */
    static struct { U8 mask; U4 rel, p; U8 u[2]; } li[1024];
    U4 len = sizeof li;
    const long ncpu = K(GetActiveProcessorCount, 0xffff);
    int core[256] = {0}, ncore = 0;
    U8 cache = 0;
    if ((int)K(GetLogicalProcessorInformation, L(li), L(&len)))
        for (U4 i = 0; i < len / sizeof li[0]; i++) {
            if (li[i].rel == 0) { for (int b = 0; b < 64; b++) if (li[i].mask >> b & 1) core[b] = ncore; ncore++; }
            if (li[i].rel == 2 && (li[i].u[0] & 255) == 3) cache = li[i].u[0] >> 32;
        }
    if (!ncore) ncore = (int)ncpu;
    const char *bn = brand;
    while (*bn == ' ') bn++;
    for (long i = 0; i < ncpu; i++) {
        str(t, "processor\t: "); num(t, (U8)i, 10, 0);
        str(t, "\nvendor_id\t: "); str(t, vendor);
        str(t, "\ncpu family\t: "); num(t, fam, 10, 0);
        str(t, "\nmodel\t\t: "); num(t, model, 10, 0);
        str(t, "\nmodel name\t: "); str(t, bn);
        str(t, "\nstepping\t: "); num(t, sig[0] & 15, 10, 0);
        if (mhz) { str(t, "\ncpu MHz\t\t: "); num(t, mhz, 10, 0); str(t, ".000"); }
        if (cache) { str(t, "\ncache size\t: "); num(t, cache >> 10, 10, 0); str(t, " KB"); }
        str(t, "\nphysical id\t: 0\nsiblings\t: "); num(t, (U8)ncpu, 10, 0);
        str(t, "\ncore id\t\t: "); num(t, (U8)(i < 256 ? core[i] : i), 10, 0);
        str(t, "\ncpu cores\t: "); num(t, (U8)ncore, 10, 0);
        str(t, "\nflags\t\t: "); str(t, flags); str(t, "\n\n");
    }
}
static void stat_(struct text *t)
{
    U8 idle = 0, kern = 0, user = 0;
    K(GetSystemTimes, L(&idle), L(&kern), L(&user));
    str(t, "cpu  "); num(t, user / 100000, 10, 0); str(t, " 0 "); num(t, (kern - idle) / 100000, 10, 0); str(t, " "); num(t, idle / 100000, 10, 0);
    str(t, " 0 0 0 0 0 0\nbtime ");
    struct timespec now;
    __w_clock(0, &now);
    num(t, (U8)now.tv_sec - (U8)K0(GetTickCount64) / 1000, 10, 0); str(t, "\n");
}
static void resolv(struct text *t)
{
    /* FIXED_INFO: the name servers are a chain of IP_ADDR_STRING from byte 272 */
    U4 len = 0;
    KD("iphlpapi.dll", GetNetworkParams, 0, L(&len));
    char *b = __w_alloc(len + 4096);
    len += 4096;
    if (b && !(U4)KD("iphlpapi.dll", GetNetworkParams, L(b), L(&len)))
        for (const char *s = b + 272; s; s = *(const char *const *)s) if (s[8]) { str(t, "nameserver "); str(t, s + 8); str(t, "\n"); }
    __w_free(b);
}
static void users(struct text *t, int group)
{
    char b[256] = "user", h[PATHW] = "/";
    W w[PATHW];
    U4 n = 250;
    if ((int)KD("advapi32.dll", GetUserNameW, L(w), L(&n))) __w_utf8(w, b, sizeof b);
    n = (U4)K(GetEnvironmentVariableW, L(((const W[]){'U', 'S', 'E', 'R', 'P', 'R', 'O', 'F', 'I', 'L', 'E', 0})), L(w), PATHW);
    if (n && n < PATHW) __w_utf8(w, h, sizeof h);
    str(t, group ? "root:x:0:\n" : "root:x:0:0:root:/:/bin/sh\n");
    str(t, b); str(t, ":x:1000:");
    if (!group) {
        str(t, "1000::");
        if (h[1] == ':') { char d[2] = {(char)(h[0] | 32), 0}; str(t, "/mnt/"); str(t, d); str(t, h + 2); } else str(t, h); /* (no colon in a field) */
        str(t, ":/bin/sh");
    }
    str(t, "\n");
}
/* the zone, as a TZif file that has only the rule at its end */
struct sysdate { unsigned short y, m, wd, d, h, mi, s, ms; };
static void zone_name(struct text *t, const W *name)
{
    char a[8];
    int k = 0;
    for (int i = 0; name[i] && i < 32 && k < 6; i++) if (name[i] < 128 && (i == 0 || name[i - 1] == ' ') && ((name[i] | 32) >= 'a' && (name[i] | 32) <= 'z')) a[k++] = (char)name[i];
    if (k < 3) k = 3, memcpy(a, "LOC", 3);
    put(t, a, k);
}
static void zone_off(struct text *t, int min) { if (min < 0) str(t, "-"), min = -min; num(t, (U8)min / 60, 10, 0); if (min % 60) { str(t, ":"); if (min % 60 < 10) str(t, "0"); num(t, (U8)min % 60, 10, 0); } }
static void zone_rule(struct text *t, const struct sysdate *d)
{
    str(t, ",M"); num(t, d->m, 10, 0); str(t, "."); num(t, d->d, 10, 0); str(t, "."); num(t, d->wd, 10, 0);
    str(t, "/"); zone_off(t, d->h * 60 + d->mi);
}
static void localtime_(struct text *t)
{
    struct { int bias; W std[32]; struct sysdate sd; int sb; W dl[32]; struct sysdate dd; int db; } z;
    memset(&z, 0, sizeof z);
    K(GetTimeZoneInformation, L(&z));
    const int off = -(z.bias + z.sb) * 60;
    for (int v = 0; v < 2; v++) { /* version 1's part, then version 2's: one type, no transitions */
        char h[44] = "TZif2";
        h[39] = 1; h[43] = 4; /* typecnt, charcnt */
        put(t, h, 44);
        const char ty[6] = {(char)(off >> 24), (char)(off >> 16), (char)(off >> 8), (char)off, 0, 0};
        put(t, ty, 6); put(t, "LOC\0", 4);
    }
    str(t, "\n");
    zone_name(t, z.std); zone_off(t, z.bias + z.sb);
    if (z.dd.m && z.sd.m) { zone_name(t, z.dl); zone_off(t, z.bias + z.db); zone_rule(t, &z.dd); zone_rule(t, &z.sd); }
    str(t, "\n");
}

/* the certificate authorities that Windows trusts for servers, as PEM (libcurl's CURL_CA_BUNDLE) */
struct certctx { U4 enc, p0; const unsigned char *der; U4 n; };
struct usage { U4 n, p0; const char **oid; };
static int for_servers(const struct certctx *c)
{
    union { struct usage u; char b[4096]; } x;
    U4 cb = sizeof x;
    if (!(int)KD("crypt32.dll", CertGetEnhancedKeyUsage, L(c), 0, L(&x), L(&cb))) return 0;
    if (!x.u.n) return __w_last() == 0x80092004u; /* CRYPT_E_NOT_FOUND: not limited; else good for nothing */
    for (U4 i = 0; i < x.u.n; i++) if (!strcmp(x.u.oid[i], "1.3.6.1.5.5.7.3.1")) return 1;
    return 0;
}
static void authorities(struct text *t)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const long store = KD("crypt32.dll", CertOpenSystemStoreW, 0, L(((const W[]){'R', 'O', 'O', 'T', 0})));
    long c = 0;
    if (!store) return;
    while ((c = KD("crypt32.dll", CertEnumCertificatesInStore, store, c)) != 0) {
        const struct certctx *x = (const struct certctx *)c;
        if (!(x->enc & 1) || !for_servers(x)) continue;
        str(t, "-----BEGIN CERTIFICATE-----\n");
        for (U4 i = 0; i < x->n; i += 3) {
            const U4 k = x->n - i, v = (U4)x->der[i] << 16 | (k > 1 ? (U4)x->der[i + 1] << 8 : 0) | (k > 2 ? x->der[i + 2] : 0);
            const char q[4] = {b64[v >> 18], b64[v >> 12 & 63], k > 1 ? b64[v >> 6 & 63] : '=', k > 2 ? b64[v & 63] : '='};
            put(t, q, 4);
            if (i % 48 == 45 && k > 3) str(t, "\n");
        }
        str(t, "\n-----END CERTIFICATE-----\n");
    }
    KD("crypt32.dll", CertCloseStore, store, 0);
}

long __w_virtual(const char *path)
{
    struct text t = {0, 0, 0};
    static const char *const dev[] = {"/dev/zero", "/dev/full", "/dev/urandom", "/dev/random"};
    static const signed char devk[] = {DEV_ZERO, DEV_FULL, DEV_RANDOM, DEV_RANDOM};
    long fd;
    if (!strncmp(path, "/dev/", 5)) {
        for (int i = 0; i < 4; i++) if (!strcmp(path, dev[i])) {
            fd = __w_fdnew(0, F_DEV, 2, 0);
            if (fd >= 0) { struct ofd *o = __w_fd(fd); o->pos = devk[i]; __w_drop(o); }
            return fd;
        }
        if (!strcmp(path, "/dev/stdin")) return __syscall(32, 0, 0, 0, 0, 0, 0);
        if (!strcmp(path, "/dev/stdout")) return __syscall(32, 1, 0, 0, 0, 0, 0);
        if (!strcmp(path, "/dev/stderr")) return __syscall(32, 2, 0, 0, 0, 0, 0);
        if (!strcmp(path, "/dev/tty")) {
            const long h = K(CreateFileW, L(((const W[]){'C', 'O', 'N', 'I', 'N', '$', 0})), 0xC0000000L, 3, L(__w_inherit), 3, 0, 0);
            return h == BAD ? -ENXIO : __w_fdnew(h, F_CHAR, 2, 0);
        }
        return -ENOENT;
    }
    if (!strncmp(path, "/etc/", 5)) {
        if (!strcmp(path, "/etc/resolv.conf")) resolv(&t);
        else if (!strcmp(path, "/etc/passwd")) users(&t, 0);
        else if (!strcmp(path, "/etc/group")) users(&t, 1);
        else if (!strcmp(path, "/etc/localtime")) localtime_(&t);
        else if (!strcmp(path, "/etc/ssl/certs/ca-certificates.crt")) authorities(&t);
        else return -ENOENT;
    } else if (!strncmp(path, "/proc/", 6)) {
        const char *p = path + 6;
        long pid = 0;
        const char *q = p;
        while (*q >= '0' && *q <= '9') pid = pid * 10 + *q++ - '0';
        if (!strncmp(p, "self/", 5)) p += 5;
        else if (q > p && *q == '/' && pid == K0(GetCurrentProcessId)) p = q + 1;
        else if (!strcmp(p, "meminfo")) { meminfo(&t); goto made; }
        else if (!strcmp(p, "cpuinfo")) { cpuinfo(&t); goto made; }
        else if (!strcmp(p, "stat")) { stat_(&t); goto made; }
        else if (!strcmp(p, "loadavg")) { str(&t, "0.00 0.00 0.00 1/1 1\n"); goto made; }
        else if (!strcmp(p, "uptime")) { num(&t, (U8)K0(GetTickCount64) / 1000, 10, 0); str(&t, ".00 0.00\n"); goto made; }
        else if (!strcmp(p, "version")) { str(&t, "Windows (mcc's C library)\n"); goto made; }
        else return -ENOENT;
        if (!strcmp(p, "status")) status(&t);
        else if (!strcmp(p, "statm")) statm(&t);
        else if (!strcmp(p, "stat")) self_stat(&t);
        else if (!strcmp(p, "maps")) maps(&t);
        else if (!strcmp(p, "cmdline")) {
            extern char **__w_argv;
            for (char **a = __w_argv; a && *a; a++) put(&t, *a, L(strlen(*a)) + 1);
        } else if (!strcmp(p, "comm")) { W w[PATHW]; char b[PATHW]; K(GetModuleFileNameW, 0, L(w), PATHW); __w_utf8(w, b, sizeof b); str(&t, strrchr(b, '/') + 1); str(&t, "\n"); }
        else return -ENOENT;
    } else return -ENOENT;
made:
    fd = __w_mmap(0, L(sizeof(struct memf)) + t.n, 3, 0x21, -1, 0);
    if (fd < 0 && fd > -4096) { __w_free(t.p); return fd; }
    struct memf *m = (struct memf *)fd;
    m->len = t.n;
    if (t.n) memcpy(m->b, t.p, (size_t)t.n);
    __w_free(t.p);
    fd = __w_fdnew(0, F_MEM, 0, 0);
    if (fd < 0) { __w_munmap((char *)m, L(sizeof *m) + m->len); return fd; }
    struct ofd *o = __w_fd(fd);
    o->mem = m;
    __w_drop(o);
    return fd;
}
