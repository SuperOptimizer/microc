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

/* free [-k|-m|-g|-h]: the memory this container may use (its cgroup: limit, use, what is left) and the machine's
   (/proc/meminfo, which in a container is the host's) */
int free_main(int argc, char **argv)
{
    double unit = 1024 * 1024;
    const char *un = "MB";
    int i, human = 0;
    long long lim, cur, tot = meminfo("MemTotal"), avail = meminfo("MemAvailable"), fr = meminfo("MemFree"),
                         st = meminfo("SwapTotal"), sf = meminfo("SwapFree");
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-k")) unit = 1024, un = "kB";
        else if (!strcmp(argv[i], "-m")) unit = 1024 * 1024, un = "MB";
        else if (!strcmp(argv[i], "-g")) unit = 1024.0 * 1024 * 1024, un = "GB";
        else if (!strcmp(argv[i], "-h")) human = 1, unit = 1024.0 * 1024 * 1024, un = "GB";
        else die("usage: free [-k|-m|-g|-h]");
    }
    lim = cgval("memory.max");
    if (lim < 0) lim = cgval("memory/memory.limit_in_bytes");
    cur = cgval("memory.current");
    if (cur < 0) cur = cgval("memory/memory.usage_in_bytes");
#define V(x) ((x) < 0 ? 0.0 : (double)(x) / unit)
    printf("%-10s %12s %12s %12s   (%s)\n", "", "total", "used", "available", un);
    if (lim >= 0 || cur >= 0) {
        long long t = lim >= 0 ? lim : tot;
        printf(human ? "%-10s %12.1f %12.1f %12.1f   %s\n" : "%-10s %12.0f %12.0f %12.0f   %s\n", "container", V(t), V(cur),
               V(cur >= 0 ? t - cur : -1), lim >= 0 ? "the cgroup's limit: what this container may use" : "the cgroup has no limit");
    }
    printf(human ? "%-10s %12.1f %12.1f %12.1f   %s\n" : "%-10s %12.0f %12.0f %12.0f   %s\n", "machine", V(tot), V(tot - fr), V(avail),
           "the machine's (in a container: the host's)");
    if (st > 0)
        printf(human ? "%-10s %12.1f %12.1f %12.1f\n" : "%-10s %12.0f %12.0f %12.0f\n", "swap", V(st), V(st - sf), V(sf));
    return 0;
}
