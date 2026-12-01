/* kill and free: processes and memory, as a container sees them. */
#include "box.h"

/* --- kill ---------------------------------------------------------------------------------------------- */

static const struct { const char *name; int sig; } sigtab[] = {
    {"HUP", SIGHUP}, {"INT", SIGINT}, {"QUIT", SIGQUIT}, {"ILL", SIGILL}, {"TRAP", SIGTRAP}, {"ABRT", SIGABRT},
    {"BUS", SIGBUS}, {"FPE", SIGFPE}, {"KILL", SIGKILL}, {"USR1", SIGUSR1}, {"SEGV", SIGSEGV}, {"USR2", SIGUSR2},
    {"PIPE", SIGPIPE}, {"ALRM", SIGALRM}, {"TERM", SIGTERM}, {"CHLD", SIGCHLD}, {"CONT", SIGCONT}, {"STOP", SIGSTOP},
    {"TSTP", SIGTSTP}, {"TTIN", SIGTTIN}, {"TTOU", SIGTTOU}, {"URG", SIGURG}, {"XCPU", SIGXCPU}, {"XFSZ", SIGXFSZ},
    {"VTALRM", SIGVTALRM}, {"PROF", SIGPROF}, {"WINCH", SIGWINCH}, {"SYS", SIGSYS}, {0, 0}};

static int signum(const char *s)
{
    int i;
    if (isdigit((unsigned char)*s))
        return atoi(s);
    if (!strncmp(s, "SIG", 3))
        s += 3;
    for (i = 0; sigtab[i].name; i++)
        if (!strcmp(s, sigtab[i].name))
            return sigtab[i].sig;
    return -1;
}

/* kill [-s SIG | -SIG | -n NUM] PID...   kill -l [STATUS]: the names (of the signal that ended STATUS) */
int kill_main(int argc, char **argv)
{
    int sig = SIGTERM, i = 1, st = 0;
    if (i < argc && !strcmp(argv[i], "-l")) {
        if (i + 1 < argc) {
            int n = atoi(argv[i + 1]) & 127, k;
            for (k = 0; sigtab[k].name; k++)
                if (sigtab[k].sig == n) { printf("%s\n", sigtab[k].name); return 0; }
            die("%s: no such signal", argv[i + 1]);
        }
        for (i = 0; sigtab[i].name; i++)
            printf("%2d %s\n", sigtab[i].sig, sigtab[i].name);
        return 0;
    }
    if (i < argc && (!strcmp(argv[i], "-s") || !strcmp(argv[i], "-n"))) {
        if (i + 1 >= argc || (sig = signum(argv[i + 1])) < 0)
            die("bad signal %s", i + 1 < argc ? argv[i + 1] : "");
        i += 2;
    } else if (i < argc && argv[i][0] == '-' && argv[i][1] && strcmp(argv[i], "--") && !isdigit((unsigned char)argv[i][1]) ) {
        if ((sig = signum(argv[i] + 1)) < 0)
            die("bad signal %s", argv[i] + 1);
        i++;
    } else if (i < argc && argv[i][0] == '-' && isdigit((unsigned char)argv[i][1]) && i + 1 < argc) {
        sig = atoi(argv[i] + 1);   /* kill -9 PID */
        i++;
    }
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    if (i >= argc)
        die("usage: kill [-s SIG | -SIG] PID...   kill -l");
    for (; i < argc; i++) {
        char *e;
        long pid = strtol(argv[i], &e, 10);
        if (*e || e == argv[i]) {
            warn("%s: not a process id", argv[i]);
            st = 1;
        } else if (kill((pid_t)pid, sig) < 0) {
            warn("(%ld): %s", pid, strerror(errno));
            st = 1;
        }
    }
    return st;
}

/* --- free ---------------------------------------------------------------------------------------------- */

static long long meminfo(const char *key)   /* bytes; -1 when absent */
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[256];
    size_t n = strlen(key);
    long long v = -1;
    if (!f)
        return -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, key, n) && line[n] == ':') {
            v = atoll(line + n + 1) * 1024;
            break;
        }
    fclose(f);
    return v;
}
static long long cgval(const char *file)   /* a number from the cgroup (v2, else v1); -1 when absent or "max" */
{
    char p[256], s[64] = "";
    FILE *f;
    long long v = -1;
    snprintf(p, sizeof p, "/sys/fs/cgroup/%s", file);
    if (!(f = fopen(p, "r")))
        return -1;
    if (fscanf(f, "%63s", s) == 1 && isdigit((unsigned char)s[0]))
        v = atoll(s);
    fclose(f);
    return v < (1LL << 60) ? v : -1;   /* (v1 says "no limit" with a huge number) */
}

/* free [-b|-k|-m|-g|-h] [-t] [-w]: the machine's memory and swap as procps' free shows them (/proc/meminfo, which in a container
   is the host's), and after them, in a container, a row "Cgroup:" of what this container may use (its limit, its use, what is left). */
static int free_human, free_si;
static double free_unit;
static void free_num(long long bytes, int width)
{
    char b[32];
    if (bytes < 0)
        bytes = 0;
    if (free_human) {
        static const char u[] = "BKMGTPE";
        double v = (double)bytes, base = free_si ? 1000 : 1024;
        int k = 0;
        while (v >= base && k < 6)
            v /= base, k++;
        if (!k)
            snprintf(b, sizeof b, "%lldB", bytes);
        else {
            snprintf(b, sizeof b, "%.1f", v);
            if (strlen(b) > 3) /* (9.96 and more: whole numbers, cut and not rounded, as procps) */
                snprintf(b, sizeof b, "%lld", (long long)v);
            snprintf(b + strlen(b), sizeof b - strlen(b), free_si ? "%c" : "%ci", u[k]);
        }
    } else
        snprintf(b, sizeof b, "%lld", (long long)((double)bytes / free_unit));
    if (width > 11)
        putchar(' '), width = 11; /* (always a blank between two numbers) */
    printf("%*s", width, b);
}
int free_main(int argc, char **argv)
{
    int i, total = 0, wide = 0;
    long long lim, cur, tot = meminfo("MemTotal"), avail = meminfo("MemAvailable"), fr = meminfo("MemFree"), st = meminfo("SwapTotal"), sf = meminfo("SwapFree"),
                        buffers = meminfo("Buffers"), cached = meminfo("Cached"), srecl = meminfo("SReclaimable"), shared = meminfo("Shmem"), used, cache;
    free_unit = 1024, free_human = 0, free_si = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--bytes")) free_unit = 1;
        else if (!strcmp(a, "--kibi")) free_unit = 1024;
        else if (!strcmp(a, "--mebi")) free_unit = 1024 * 1024;
        else if (!strcmp(a, "--gibi")) free_unit = 1024.0 * 1024 * 1024;
        else if (!strcmp(a, "--kilo")) free_unit = 1000;
        else if (!strcmp(a, "--mega")) free_unit = 1000 * 1000;
        else if (!strcmp(a, "--giga")) free_unit = 1000.0 * 1000 * 1000;
        else if (!strcmp(a, "--human")) free_human = 1;
        else if (!strcmp(a, "--si")) free_si = 1;
        else if (!strcmp(a, "--total")) total = 1;
        else if (!strcmp(a, "--wide")) wide = 1;
        else if (a[0] == '-' && a[1] && a[1] != '-') {
            for (a++; *a; a++)
                switch (*a) {
                case 'b': free_unit = 1; break;
                case 'k': free_unit = 1024; break;
                case 'm': free_unit = 1024 * 1024; break;
                case 'g': free_unit = 1024.0 * 1024 * 1024; break;
                case 'h': free_human = 1; break;
                case 't': total = 1; break;
                case 'w': wide = 1; break;
                default: die("usage: free [-b|-k|-m|-g|-h] [-t] [-w] [--si]");
                }
        } else
            die("usage: free [-b|-k|-m|-g|-h] [-t] [-w] [--si]");
    }
    if (free_si && !free_human && free_unit != 1)
        free_unit = free_unit == 1024 ? 1000 : free_unit == 1024 * 1024 ? 1000 * 1000 : free_unit == 1024.0 * 1024 * 1024 ? 1000.0 * 1000 * 1000 : free_unit;
    if (tot < 0) tot = 0;
    if (fr < 0) fr = 0;
    if (buffers < 0) buffers = 0;
    if (cached < 0) cached = 0;
    if (srecl < 0) srecl = 0;
    if (shared < 0) shared = 0;
    if (st < 0) st = 0;
    if (sf < 0) sf = 0;
    cache = cached + srecl;
    if (avail < 0)
        avail = fr + buffers + cache;
    used = tot - avail;
    lim = cgval("memory.max");
    if (lim < 0) lim = cgval("memory/memory.limit_in_bytes");
    cur = cgval("memory.current");
    if (cur < 0) cur = cgval("memory/memory.usage_in_bytes");
    if (wide)
        printf("%-9s%11s %11s %11s %11s %11s %11s %11s\n", "", "total", "used", "free", "shared", "buffers", "cache", "available");
    else
        printf("%-9s%11s %11s %11s %11s %11s %11s\n", "", "total", "used", "free", "shared", "buff/cache", "available");
    printf("%-9s", "Mem:");
    free_num(tot, 11), free_num(used, 12), free_num(fr, 12), free_num(shared, 12);
    if (wide)
        free_num(buffers, 12), free_num(cache, 12);
    else
        free_num(buffers + cache, 12);
    free_num(avail, 12);
    printf("\n%-9s", "Swap:");
    free_num(st, 11), free_num(st - sf, 12), free_num(sf, 12);
    printf("\n");
    if (total) {
        printf("%-9s", "Total:");
        free_num(tot + st, 11), free_num(used + st - sf, 12), free_num(fr + sf, 12);
        printf("\n");
    }
    if (lim >= 0 || cur >= 0) {
        long long t = lim >= 0 ? lim : tot;
        printf("%-9s", "Cgroup:");
        free_num(t, 11), free_num(cur, 12), free_num(cur >= 0 ? t - cur : t, 12);
        printf("   %s\n", lim >= 0 ? "(this container's limit)" : "(this container; no limit)");
    }
    return 0;
}
