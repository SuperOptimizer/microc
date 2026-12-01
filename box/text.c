/* Text and miscellaneous tools: head tail wc basename dirname sleep env uname whoami
   id hostname getconf seq which nproc date expr tr cut sort uniq od xargs sha1sum sha256sum
   pwd true false. */
#include "box.h"
#include <sys/utsname.h>

static const char *optarg_of(int argc, char **argv, int *i, int skip)
{
    if (argv[*i][skip])
        return argv[*i] + skip;
    if (*i + 1 >= argc)
        die("option %s needs an argument", argv[*i]);
    return argv[++*i];
}

int true_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 0;
}

int false_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 1;
}

int pwd_main(int argc, char **argv)
{
    char buf[4096];
    (void)argc;
    (void)argv;
    if (!getcwd(buf, sizeof buf))
        return 1;
    puts(buf);
    return 0;
}

int head_main(int argc, char **argv)
{
    long n = 10, k;
    int i, bytes = 0, st = 0, c, many;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (argv[i][1] == 'n')
            n = atol(optarg_of(argc, argv, &i, 2));
        else if (argv[i][1] == 'c') {
            bytes = 1;
            n = atol(optarg_of(argc, argv, &i, 2));
        } else if (isdigit((unsigned char)argv[i][1]))
            n = atol(argv[i] + 1);
        else if (argv[i][1] != 'q')
            die("bad option %s", argv[i]);
    }
    many = argc - i > 1;
    do {
        FILE *f = i < argc ? (strcmp(argv[i], "-") ? fopen(argv[i], "r") : stdin) : stdin;
        if (!f) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
            continue;
        }
        if (many)
            printf("==> %s <==\n", argv[i]);
        for (k = 0; k < n && (c = getc(f)) != EOF;) {
            putchar(c);
            if (bytes || c == '\n')
                k++;
        }
        if (f != stdin)
            fclose(f);
    } while (++i < argc);
    return st;
}

int tail_main(int argc, char **argv)
{
    long n = 10;
    int i, bytes = 0, from = 0, st = 0;
    for (i = 1; i < argc && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i][1]; i++) {
        const char *a = argv[i], *v;
        if (a[0] == '+') {
            from = 1;
            n = atol(a + 1);
        } else if (a[1] == 'n' || a[1] == 'c') {
            bytes = a[1] == 'c';
            v = optarg_of(argc, argv, &i, 2);
            if (*v == '+')
                from = 1;
            n = atol(*v == '+' || *v == '-' ? v + 1 : v);
        } else if (isdigit((unsigned char)a[1]))
            n = atol(a + 1);
        else if (a[1] != 'q' && a[1] != 'f')
            die("bad option %s", a);
    }
    do {
        size_t len, pos;
        char *s;
        if (i < argc && strcmp(argv[i], "-")) {
            s = readfile(argv[i], &len);
            if (!s) {
                warn("%s: %s", argv[i], strerror(errno));
                st = 1;
                continue;
            }
        } else
            s = readall(0, &len);
        if (bytes) {
            pos = from ? (size_t)(n > 0 ? n - 1 : 0) : ((size_t)n < len ? len - (size_t)n : 0);
        } else if (from) {
            long k = 1;
            for (pos = 0; pos < len && k < n; pos++)
                if (s[pos] == '\n')
                    k++;
        } else {
            long k = 0;
            pos = len;
            if (pos && s[pos - 1] == '\n')
                pos--;
            for (; pos > 0; pos--)
                if (s[pos - 1] == '\n' && ++k >= n)
                    break;
            if (n == 0)
                pos = len;
        }
        if (pos < len)
            fwrite(s + pos, 1, len - pos, stdout);
        free(s);
    } while (++i < argc);
    return st;
}

int wc_main(int argc, char **argv)
{
    int i, lf = 0, wf = 0, cf = 0, st = 0, nfiles;
    long tl = 0, tw = 0, tc = 0;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 'l')
                lf = 1;
            else if (*p == 'w')
                wf = 1;
            else if (*p == 'c' || *p == 'm')
                cf = 1;
        }
    }
    if (!lf && !wf && !cf)
        lf = wf = cf = 1;
    nfiles = argc - i;
    do {
        FILE *f = i < argc && strcmp(argv[i], "-") ? fopen(argv[i], "r") : stdin;
        long l = 0, w = 0, ch = 0;
        int c, inword = 0, first = 1;
        if (!f) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
            continue;
        }
        while ((c = getc(f)) != EOF) {
            ch++;
            if (c == '\n')
                l++;
            if (isspace(c))
                inword = 0;
            else if (!inword) {
                inword = 1;
                w++;
            }
        }
        if (f != stdin)
            fclose(f);
        if (lf)
            printf("%ld", l), first = 0;
        if (wf)
            printf("%s%ld", first ? "" : " ", w), first = 0;
        if (cf)
            printf("%s%ld", first ? "" : " ", ch);
        if (i < argc)
            printf(" %s", argv[i]);
        putchar('\n');
        tl += l;
        tw += w;
        tc += ch;
    } while (++i < argc);
    if (nfiles > 1) {
        int first = 1;
        if (lf)
            printf("%ld", tl), first = 0;
        if (wf)
            printf("%s%ld", first ? "" : " ", tw), first = 0;
        if (cf)
            printf("%s%ld", first ? "" : " ", tc);
        puts(" total");
    }
    return st;
}

int basename_main(int argc, char **argv)
{
    char *s, *b;
    size_t n, k;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    if (i >= argc)
        die("missing operand");
    s = xstrdup(argv[i]);
    n = strlen(s);
    while (n > 1 && s[n - 1] == '/')
        s[--n] = 0;
    b = strrchr(s, '/');
    b = b && b[1] ? b + 1 : s;
    if (i + 1 < argc) {
        n = strlen(b);
        k = strlen(argv[i + 1]);
        if (k < n && !strcmp(b + n - k, argv[i + 1]))
            b[n - k] = 0;
    }
    puts(b);
    return 0;
}

int dirname_main(int argc, char **argv)
{
    char *s;
    size_t n;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "--"))
        i++;
    if (i >= argc)
        die("missing operand");
    s = xstrdup(argv[i]);
    n = strlen(s);
    while (n > 1 && s[n - 1] == '/')
        n--;
    while (n > 0 && s[n - 1] != '/')
        n--;
    while (n > 1 && s[n - 1] == '/')
        n--;
    if (n == 0)
        puts(".");
    else {
        s[n] = 0;
        puts(s);
    }
    return 0;
}

int sleep_main(int argc, char **argv)
{
    double t;
    struct timeval tv;
    if (argc < 2)
        die("missing operand");
    t = strtod(argv[1], 0);
    tv.tv_sec = (long)t;
    tv.tv_usec = (int)((t - (double)(long)t) * 1e6);
    select(0, 0, 0, 0, &tv);
    return 0;
}

int env_main(int argc, char **argv)
{
    int i = 1;
    char **e;
    static char *empty[1];
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "-i") || !strcmp(argv[i], "-"))
            environ = empty;
        else if (!strcmp(argv[i], "-u") && i + 1 < argc)
            unsetenv(argv[++i]);
        else if (!strcmp(argv[i], "--")) {
            i++;
            break;
        } else if (strchr(argv[i], '=') && argv[i][0] != '=')
            putenv(argv[i]);
        else
            break;
    }
    if (i < argc)
        box_exec(argv + i, environ);
    for (e = environ; e && *e; e++)
        puts(*e);
    return 0;
}

int uname_main(int argc, char **argv)
{
    struct utsname u;
    int i, mask = 0, first = 1;
    const char *p;
    if (uname(&u) < 0)
        die("uname failed");
    for (i = 1; i < argc; i++)
        for (p = argv[i] + (argv[i][0] == '-'); *p; p++)
            switch (*p) {
            case 's': mask |= 1; break;
            case 'n': mask |= 2; break;
            case 'r': mask |= 4; break;
            case 'v': mask |= 8; break;
            case 'm': mask |= 16; break;
            case 'p': mask |= 32; break;
            case 'o': mask |= 1; break;
            case 'a': mask |= 31; break;
            }
    if (!mask)
        mask = 1;
    for (i = 0; i < 6; i++)
        if (mask >> i & 1) {
            const char *s = i == 0 ? u.sysname : i == 1 ? u.nodename : i == 2 ? u.release : i == 3 ? u.version
                                                                                                  : u.machine;
            if (i == 5)
                s = !strcmp(u.machine, "arm64") ? "arm" : u.machine;
            printf("%s%s", first ? "" : " ", s);
            first = 0;
        }
    putchar('\n');
    return 0;
}

int hostname_main(int argc, char **argv)
{
    struct utsname u;
    (void)argc;
    (void)argv;
    if (uname(&u) < 0)
        return 1;
    puts(u.nodename);
    return 0;
}

static const char *user_name(void)
{
    static char buf[32];
    const char *u = getenv("USER");
    if (!u || !*u)
        u = getenv("LOGNAME");
    if (u && *u)
        return u;
    if (getuid() == 0)
        return "root";
    sprintf(buf, "%d", (int)getuid());
    return buf;
}

int whoami_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    puts(user_name());
    return 0;
}

int id_main(int argc, char **argv)
{
    int i, uflag = 0, gflag = 0, nflag = 0;
    for (i = 1; i < argc; i++) {
        if (strchr(argv[i], 'u'))
            uflag = 1;
        if (strchr(argv[i], 'g'))
            gflag = 1;
        if (strchr(argv[i], 'n'))
            nflag = 1;
    }
    if (uflag && nflag)
        puts(user_name());
    else if (uflag)
        printf("%d\n", (int)getuid());
    else if (gflag)
        printf("%d\n", (int)getgid());
    else
        printf("uid=%d(%s) gid=%d\n", (int)getuid(), user_name(), (int)getgid());
    return 0;
}

static int ncpu(void)
{
    const char *e = getenv("MBOX_NPROC");
    long n = e ? atol(e) : sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

int nproc_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    printf("%d\n", ncpu());
    return 0;
}

int getconf_main(int argc, char **argv)
{
    const char *n = argc > 1 ? argv[1] : "";
    if (!strncmp(n, "LFS", 3) || !strncmp(n, "POSIX_V", 7) || !strncmp(n, "XBS5", 4))
        puts("");
    else if (!strcmp(n, "_NPROCESSORS_ONLN") || !strcmp(n, "_NPROCESSORS_CONF") || !strcmp(n, "NPROCESSORS_ONLN"))
        printf("%d\n", ncpu());
    else if (!strcmp(n, "PAGESIZE") || !strcmp(n, "PAGE_SIZE"))
        printf("%d\n", (int)getpagesize());
    else if (!strcmp(n, "LONG_BIT"))
        printf("%d\n", (int)(sizeof(long) * 8));
    else if (!strcmp(n, "ARG_MAX"))
        puts("262144");
    else if (!strcmp(n, "PATH"))
        puts("/usr/bin:/bin");
    else {
        puts("undefined");
        return 1;
    }
    return 0;
}

int seq_main(int argc, char **argv)
{
    long first = 1, step = 1, last, v;
    if (argc < 2)
        die("missing operand");
    last = atol(argv[argc - 1]);
    if (argc > 2)
        first = atol(argv[1]);
    if (argc > 3)
        step = atol(argv[2]);
    if (!step)
        die("zero increment");
    for (v = first; step > 0 ? v <= last : v >= last; v += step)
        printf("%ld\n", v);
    return 0;
}

int which_main(int argc, char **argv)
{
    int i, st = 0;
    const char *path = getenv("PATH");
    for (i = 1; i < argc; i++) {
        char *p;
        if (argv[i][0] == '-')
            continue;
        p = path_search(argv[i], path ? path : "/usr/bin:/bin");
        if (p && access(p, X_OK) == 0)
            puts(p);
        else
            st = 1;
    }
    return st;
}

/* A date as people write it (date -d, touch -d): @SECONDS; 2026-12-01, 2026-12-01 14:30[:05[.25]], with T between and
   Z, UTC or +HH[:]MM after; 20261201; 12/01/2026; 14:30, 2:30pm, noon, midnight; "Dec 1 2026", "1 Dec 2026 14:30",
   "Tue, 01 Dec 2026 14:30:05 +0000" (the names of days are passed over); now, today, yesterday, tomorrow; and steps:
   "2 days ago", "+3 hours", "-1 week", "next month", "last year", any of these together. 0 when it is none of that. */
static int date_unit(const char *w)
{
    static const char *const names[] = {"sec", "second", "min", "minute", "hour", "hr", "day", "week", "fortnight", "month", "year", 0};
    static const int units[] = {1, 1, 2, 2, 3, 3, 4, 5, 6, 7, 8};
    int i;
    size_t n = strlen(w);
    if (n > 1 && w[n - 1] == 's')
        n--;
    for (i = 0; names[i]; i++)
        if (strlen(names[i]) == n && !strncmp(names[i], w, n))
            return units[i];
    return 0;
}
int box_getdate(const char *s, time_t now, time_t *out, long *nsec)
{
    static const char *const months[] = {"january", "february", "march", "april", "may", "june", "july", "august", "september", "october",
                                         "november", "december"};
    static const char *const days[] = {"sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday"};
    struct tm tm;
    time_t t;
    int have_date = 0, have_time = 0, have_zone = 0, y = -1, mo = -1, d = -1, hh = 0, mm = 0, ss = 0, i;
    long zone = 0, rel_sec = 0, rel_day = 0, rel_mon = 0, rel_year = 0, pending = 0;
    int have_pending = 0; /* a number whose meaning the next word gives */
    int neg = 0;
    const char *p = s;
    *nsec = 0;
    if (*p == '@') {
        char *e;
        long long v = strtoll(p + 1, &e, 10);
        if (e == p + 1 || (*e && *e != '.'))
            return 0;
        *out = (time_t)v;
        return 1;
    }
    tm = *localtime(&now);
    if (!p[strspn(p, " \t")])
        have_date = 1; /* (nothing written: today as it began, as GNU date has it) */
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        if (!*p)
            break;
        if ((*p == '+' || *p == '-') && p[1] == ' ') { /* "+ 2 days" */
            const char *r = p + 1;
            while (*r == ' ')
                r++;
            if (!isdigit((unsigned char)*r))
                return 0;
            neg = *p == '-';
            p = r;
        }
        if (isdigit((unsigned char)*p) || ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1]))) {
            int sign = *p == '-' || neg ? -1 : 1, signed_ = *p == '+' || *p == '-', nd;
            const char *q = p + (*p == '+' || *p == '-');
            if (neg)
                signed_ = 2, neg = 0; /* (2: a sign that stood apart) */
            long n = 0;
            for (nd = 0; isdigit((unsigned char)q[nd]); nd++)
                n = n * 10 + (q[nd] - '0');
            q += nd;
            if (have_pending) { /* the number before this one: a day after its month, or a year */
                if (have_pending == 1 && mo >= 0 && d < 0 && pending >= 1 && pending <= 31)
                    d = (int)pending;
                else if (y < 0 && pending >= 1000 && pending < 10000)
                    y = (int)pending, have_date = 1;
                else
                    return 0;
                have_pending = 0;
            }
            if (!signed_ && nd == 4 && *q == '-' && isdigit((unsigned char)q[1])) { /* 2026-12-01 */
                char *e;
                y = (int)n;
                mo = (int)strtol(q + 1, &e, 10) - 1;
                if (*e != '-')
                    return 0;
                d = (int)strtol(e + 1, &e, 10);
                have_date = 1;
                p = e;
                if ((*p == 'T' || *p == 't') && isdigit((unsigned char)p[1]))
                    p++;
                continue;
            }
            if (!signed_ && *q == '/' && isdigit((unsigned char)q[1])) { /* 12/01/2026 */
                char *e;
                mo = (int)n - 1;
                d = (int)strtol(q + 1, &e, 10);
                if (*e == '/')
                    y = (int)strtol(e + 1, &e, 10);
                have_date = 1;
                p = e;
                continue;
            }
            if (!signed_ && *q == ':' && isdigit((unsigned char)q[1])) { /* 14:30[:05[.25]] */
                char *e;
                hh = (int)n;
                mm = (int)strtol(q + 1, &e, 10);
                ss = 0;
                if (*e == ':' && isdigit((unsigned char)e[1]))
                    ss = (int)strtol(e + 1, &e, 10);
                if ((*e == '.' || *e == ',') && isdigit((unsigned char)e[1])) {
                    long f = 0, scale = 100000000;
                    for (e++; isdigit((unsigned char)*e); e++, scale /= 10)
                        f += (*e - '0') * scale;
                    *nsec = f;
                }
                have_time = 1;
                p = e;
                if ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1])) { /* +01:00 right behind */
                    long zh = strtol(p + 1, &e, 10), zm = 0;
                    if (*e == ':')
                        zm = strtol(e + 1, &e, 10);
                    else if (zh > 99)
                        zm = zh % 100, zh /= 100;
                    zone = (*p == '-' ? -1 : 1) * (zh * 3600 + zm * 60);
                    have_zone = 1;
                    p = e;
                }
                continue;
            }
            if (!signed_ && nd == 4 && have_date && y >= 0 && !have_time && n / 100 < 24 && n % 100 < 60) { /* 20261201 0930 */
                const char *r = q;
                while (*r == ' ')
                    r++;
                if (!isalpha((unsigned char)*r)) {
                    hh = (int)(n / 100), mm = (int)(n % 100), ss = 0;
                    have_time = 1;
                    p = q;
                    continue;
                }
            }
            if (!signed_ && nd == 8 && !have_date) { /* 20261201 */
                y = (int)(n / 10000), mo = (int)(n / 100 % 100) - 1, d = (int)(n % 100);
                have_date = 1;
                p = q;
                continue;
            }
            if (signed_ == 1 && have_time && nd == 4) {
                const char *r = q;
                while (*r == ' ')
                    r++;
                if (!isalpha((unsigned char)*r)) { /* 14:30 +0100 */
                    zone = sign * (n / 100 * 3600 + n % 100 * 60);
                    have_zone = 1;
                    p = q;
                    continue;
                }
            }
            pending = sign * n;
            have_pending = 1 + (nd == 4 && !signed_);
            p = q;
            continue;
        }
        if (isalpha((unsigned char)*p)) {
            char w[32];
            size_t n = 0;
            int u;
            while (isalpha((unsigned char)*p) || *p == '.') {
                if (n < sizeof w - 1 && *p != '.')
                    w[n++] = (char)tolower((unsigned char)*p);
                p++;
            }
            w[n] = 0;
            if ((u = date_unit(w)) != 0) {
                long v = have_pending ? pending : 1;
                have_pending = 0;
                switch (u) {
                case 1: rel_sec += v; break;
                case 2: rel_sec += v * 60; break;
                case 3: rel_sec += v * 3600; break;
                case 4: rel_day += v; break;
                case 5: rel_day += v * 7; break;
                case 6: rel_day += v * 14; break;
                case 7: rel_mon += v; break;
                default: rel_year += v; break;
                }
                continue;
            }
            for (i = 0; i < 12; i++)
                if (n >= 3 && !strncmp(months[i], w, n))
                    break;
            if (i < 12) {
                mo = i;
                have_date = 1;
                if (have_pending) /* 1 Dec */
                    d = (int)pending, have_pending = 0;
                continue;
            }
            if (have_pending) {
                if (!strcmp(w, "am") || !strcmp(w, "pm")) { /* 2pm */
                    hh = (int)pending % 12 + (w[0] == 'p' ? 12 : 0), mm = ss = 0;
                    have_time = 1, have_pending = 0;
                    continue;
                }
                return 0;
            }
            if (!strcmp(w, "am") || !strcmp(w, "pm")) {
                if (!have_time)
                    return 0;
                hh = hh % 12 + (w[0] == 'p' ? 12 : 0);
            } else if (!strcmp(w, "z") || !strcmp(w, "utc") || !strcmp(w, "gmt") || !strcmp(w, "ut"))
                zone = 0, have_zone = 1;
            else if (!strcmp(w, "now") || !strcmp(w, "today") || !strcmp(w, "at") || !strcmp(w, "on") || !strcmp(w, "this")) {
            } else if (!strcmp(w, "yesterday"))
                rel_day--;
            else if (!strcmp(w, "tomorrow"))
                rel_day++;
            else if (!strcmp(w, "next"))
                pending = 1, have_pending = 1;
            else if (!strcmp(w, "last"))
                pending = -1, have_pending = 1;
            else if (!strcmp(w, "ago"))
                rel_sec = -rel_sec, rel_day = -rel_day, rel_mon = -rel_mon, rel_year = -rel_year;
            else if (!strcmp(w, "noon"))
                hh = 12, mm = ss = 0, have_time = 1;
            else if (!strcmp(w, "midnight"))
                hh = mm = ss = 0, have_time = 1;
            else {
                for (i = 0; i < 7; i++)
                    if (n >= 3 && !strncmp(days[i], w, n))
                        break;
                /* (the day's name says nothing the date does not; the zone's name, when it is this place's, neither) */
                if (i == 7) {
                    /* a zone by its letters: the ones everybody writes */
                    static const struct { const char *n; int min; } zones[] = {
                        {"est", -300}, {"edt", -240}, {"cst", -360}, {"cdt", -300}, {"mst", -420}, {"mdt", -360}, {"pst", -480}, {"pdt", -420},
                        {"akst", -540}, {"akdt", -480}, {"hst", -600}, {"wet", 0}, {"west", 60}, {"bst", 60}, {"cet", 60}, {"cest", 120},
                        {"eet", 120}, {"eest", 180}, {"msk", 180}, {"jst", 540}, {"kst", 540}, {"aest", 600}, {"aedt", 660}, {"nzst", 720},
                        {"nzdt", 780}, {0, 0}};
                    for (i = 0; zones[i].n && strcmp(zones[i].n, w); i++) {}
                    if (!zones[i].n)
                        return 0;
                    zone = zones[i].min * 60L, have_zone = 1;
                }
            }
            continue;
        }
        return 0;
    }
    if (have_pending) {
        if (have_pending == 1 && mo >= 0 && d < 0 && pending >= 1 && pending <= 31)
            d = (int)pending;
        else if (y < 0 && pending >= 1000 && pending < 10000)
            y = (int)pending, have_date = 1;
        else
            return 0;
    }
    if (have_date) {
        if (y >= 0)
            tm.tm_year = y - 1900;
        if (mo >= 0)
            tm.tm_mon = mo;
        if (d >= 0)
            tm.tm_mday = d;
        else if (mo >= 0 && y < 0)
            tm.tm_mday = 1;
        if (!have_time)
            tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
        if (mo < -1 || mo > 11 || (d >= 0 && (d < 1 || d > 31)))
            return 0;
    }
    if (have_time) {
        if (hh > 24 || mm > 59 || ss > 61)
            return 0;
        tm.tm_hour = hh, tm.tm_min = mm, tm.tm_sec = ss;
    }
    tm.tm_year += (int)rel_year;
    tm.tm_mon += (int)rel_mon;
    tm.tm_mday += (int)rel_day;
    tm.tm_isdst = -1;
    t = have_zone ? timegm(&tm) - zone : mktime(&tm);
    *out = t + rel_sec;
    return 1;
}

/* date [-u] [-d WHEN | -r FILE] [-I[date|hours|minutes|seconds|ns]] [-R] [--rfc-3339=date|seconds|ns] [+FORMAT]:
   the time now, or the one written (box_getdate) or a file's; strftime's FORMAT with GNU's %s and %N. */
int date_main(int argc, char **argv)
{
    struct timeval tv;
    time_t t;
    const char *fmt = "%a %b %e %H:%M:%S %Z %Y", *e;
    char buf[512];
    int i, utc = 0, other = 0;
    long nsec;
    struct tm *tm;
    gettimeofday(&tv, 0);
    t = (time_t)tv.tv_sec; /* (one reading for %s and %N) */
    nsec = (long)tv.tv_usec * 1000;
    e = getenv("SOURCE_DATE_EPOCH");
    if (e && *e)
        t = (time_t)atol(e), nsec = 0;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-u") || !strcmp(a, "--utc") || !strcmp(a, "--universal")) {
            utc = 1;
            setenv("TZ", "UTC0", 1);
            tzset();
        }
    }
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '+')
            fmt = a + 1;
        else if (!strcmp(a, "-u") || !strcmp(a, "--utc") || !strcmp(a, "--universal")) {
        } else if (!strcmp(a, "-R") || !strcmp(a, "--rfc-email") || !strcmp(a, "--rfc-2822"))
            fmt = "%a, %d %b %Y %H:%M:%S %z";
        else if (!strncmp(a, "-I", 2) || !strncmp(a, "--iso-8601", 10)) {
            const char *v = a[1] == '-' ? (a[10] == '=' ? a + 11 : "") : a + 2;
            fmt = !strncmp(v, "ns", 2) ? "%Y-%m-%dT%H:%M:%S,%N%:z" : *v == 's' ? "%Y-%m-%dT%H:%M:%S%:z" : *v == 'm' ? "%Y-%m-%dT%H:%M%:z" :
                  *v == 'h' ? "%Y-%m-%dT%H%:z" : "%Y-%m-%d";
        } else if (!strncmp(a, "--rfc-3339=", 11)) {
            const char *v = a + 11;
            fmt = !strncmp(v, "ns", 2) ? "%Y-%m-%d %H:%M:%S.%N%:z" : *v == 's' ? "%Y-%m-%d %H:%M:%S%:z" : "%Y-%m-%d";
        } else if (!strncmp(a, "-d", 2) || !strncmp(a, "--date", 6) || !strncmp(a, "-r", 2) || !strncmp(a, "--reference", 11)) {
            const char *v = a[1] != '-' ? (a[2] ? a + 2 : i + 1 < argc ? argv[++i] : 0) : strchr(a, '=') ? strchr(a, '=') + 1 : i + 1 < argc ? argv[++i] : 0;
            int isref = a[1] == 'r' || a[2] == 'r';
            struct stat st;
            other = 1;
            if (!v) {
                warn("option %s needs an argument", a);
                return 1;
            }
            if (isref && stat(v, &st) == 0)
                t = st.st_mtime, nsec = st.st_mtim.tv_nsec;
            else if (isref) {
                warn("%s: %s", v, strerror(errno));
                return 1;
            } else if (!box_getdate(v, t, &t, &nsec)) {
                warn("invalid date '%s'", v);
                return 1;
            }
        } else {
            warn(a[0] != '-' || !strcmp(a, "-s") || !strncmp(a, "--set", 5) ? "the clock is not set from here (a format begins with +)"
                                                                           : "unknown option %s", a);
            return 1;
        }
    }
    (void)other;
    tm = utc ? gmtime(&t) : localtime(&t);
    {
        /* %s (seconds since 1970), %N / %3N .. %9N (nanoseconds, the first digits) and %:z (+01:00) are GNU's, not strftime's:
           expanded here (ufsm's run_suite test stamps with date +%s.%N; mbox printed an empty line, 11-29) */
        Buf f2 = {0};
        const char *p;
        for (p = fmt; *p; p++) {
            char nb[32];
            int dig = 9;
            if (p[0] == '%' && p[1] == '%') {
                bput(&f2, p, 2);
                p++;
            } else if (p[0] == '%' && p[1] == 's') {
                snprintf(nb, sizeof nb, "%lld", (long long)t);
                bputs(&f2, nb);
                p++;
            } else if (p[0] == '%' && p[1] == ':' && p[2] == 'z') {
                char z[16];
                if (!strftime(z, sizeof z, "%z", tm) || strlen(z) != 5)
                    strcpy(z, "+0000");
                snprintf(nb, sizeof nb, "%.3s:%s", z, z + 3);
                bputs(&f2, nb);
                p += 2;
            } else if (p[0] == '%' && (p[1] == 'N' || (p[1] >= '1' && p[1] <= '9' && p[2] == 'N'))) {
                if (p[1] != 'N')
                    dig = p[1] - '0', p++;
                snprintf(nb, sizeof nb, "%09ld", nsec);
                bput(&f2, nb, (size_t)dig);
                p++;
            } else
                bputc(&f2, *p);
        }
        if (!strftime(buf, sizeof buf, bstr(&f2), tm))
            buf[0] = 0;
        free(f2.s);
    }
    puts(buf);
    return 0;
}

/* expr */
static char **xv;
static int xi, xn;
static char *x_or(void);

static int x_isnum(const char *s)
{
    if (*s == '-')
        s++;
    if (!*s)
        return 0;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s))
            return 0;
    return 1;
}

static int x_null(const char *s) { return !*s || (x_isnum(s) && atol(s) == 0); }

static char *x_num(long v)
{
    char buf[32];
    sprintf(buf, "%ld", v);
    return xstrdup(buf);
}

static int x_is(const char *op) { return xi < xn && !strcmp(xv[xi], op); }

static char *x_primary(void)
{
    char *v;
    if (xi >= xn)
        die("syntax error");
    if (x_is("(")) {
        xi++;
        v = x_or();
        if (!x_is(")"))
            die("syntax error");
        xi++;
        return v;
    }
    if (x_is("length") && xi + 1 < xn) {
        xi += 2;
        return x_num((long)strlen(xv[xi - 1]));
    }
    if (x_is("substr") && xi + 3 < xn) {
        const char *s = xv[xi + 1];
        long pos = atol(xv[xi + 2]), len = atol(xv[xi + 3]), n = (long)strlen(s);
        xi += 4;
        if (pos < 1 || pos > n || len <= 0)
            return xstrdup("");
        if (len > n - pos + 1)
            len = n - pos + 1;
        return xstrndup(s + pos - 1, (size_t)len);
    }
    if (x_is("index") && xi + 2 < xn) {
        const char *s = xv[xi + 1];
        size_t k = strcspn(s, xv[xi + 2]);
        xi += 3;
        return x_num(s[k] ? (long)k + 1 : 0);
    }
    return xstrdup(xv[xi++]);
}

static char *x_match(void)
{
    char *l = x_primary();
    while (x_is(":")) {
        regex_t re;
        regmatch_t m[2];
        char *pat, *r;
        xi++;
        pat = x_primary();
        if (regcomp(&re, pat, 0))
            die("bad regular expression");
        if (regexec(&re, l, 2, m, 0) == 0 && m[0].rm_so == 0) {
            if (re.re_nsub > 0)
                r = m[1].rm_so >= 0 ? xstrndup(l + m[1].rm_so, (size_t)(m[1].rm_eo - m[1].rm_so)) : xstrdup("");
            else
                r = x_num((long)m[0].rm_eo);
        } else
            r = re.re_nsub > 0 ? xstrdup("") : x_num(0);
        regfree(&re);
        l = r;
    }
    return l;
}

static char *x_mul(void)
{
    char *l = x_match();
    while (x_is("*") || x_is("/") || x_is("%")) {
        int op = xv[xi++][0];
        char *r = x_match();
        long a, b;
        if (!x_isnum(l) || !x_isnum(r))
            die("non-numeric argument");
        a = atol(l);
        b = atol(r);
        if (op != '*' && !b)
            die("division by zero");
        l = x_num(op == '*' ? a * b : op == '/' ? a / b : a % b);
    }
    return l;
}

static char *x_add(void)
{
    char *l = x_mul();
    while (x_is("+") || x_is("-")) {
        int op = xv[xi++][0];
        char *r = x_mul();
        if (!x_isnum(l) || !x_isnum(r))
            die("non-numeric argument");
        l = x_num(op == '+' ? atol(l) + atol(r) : atol(l) - atol(r));
    }
    return l;
}

static char *x_cmp(void)
{
    char *l = x_add();
    while (x_is("=") || x_is("==") || x_is("!=") || x_is("<") || x_is("<=") || x_is(">") || x_is(">=")) {
        const char *op = xv[xi++];
        char *r = x_add();
        long c;
        int v;
        if (x_isnum(l) && x_isnum(r)) {
            long a = atol(l), b = atol(r);
            c = a < b ? -1 : a > b;
        } else
            c = strcmp(l, r);
        if (op[0] == '=')
            v = c == 0;
        else if (op[0] == '!')
            v = c != 0;
        else if (op[0] == '<')
            v = op[1] ? c <= 0 : c < 0;
        else
            v = op[1] ? c >= 0 : c > 0;
        l = x_num(v);
    }
    return l;
}

static char *x_and(void)
{
    char *l = x_cmp();
    while (x_is("&")) {
        char *r;
        xi++;
        r = x_cmp();
        if (x_null(l) || x_null(r))
            l = xstrdup("0");
    }
    return l;
}

static char *x_or(void)
{
    char *l = x_and();
    while (x_is("|")) {
        char *r;
        xi++;
        r = x_and();
        if (x_null(l))
            l = x_null(r) ? xstrdup("0") : r;
    }
    return l;
}

int expr_main(int argc, char **argv)
{
    char *v;
    xv = argv + 1;
    xn = argc - 1;
    xi = 0;
    if (xn > 0 && !strcmp(xv[0], "--")) {
        xv++;
        xn--;
    }
    v = x_or();
    if (xi < xn)
        die("syntax error");
    puts(v);
    return x_null(v);
}

/* tr */
static int tr_set(const char *s, unsigned char *out)
{
    int n = 0, c, lo, i;
    static const char *const names[] = { "alpha", "digit", "alnum", "upper", "lower", "space", "blank", "punct",
                                         "xdigit", "cntrl", "print", "graph", 0 };
    while (*s && n < 4096) {
        if (s[0] == '[' && s[1] == ':') {
            const char *e = strstr(s + 2, ":]");
            if (e) {
                for (i = 0; names[i]; i++)
                    if (strlen(names[i]) == (size_t)(e - s - 2) && !strncmp(names[i], s + 2, (size_t)(e - s - 2)))
                        break;
                for (c = 0; c < 256 && names[i] && n < 4096; c++) {
                    int in = 0;
                    switch (i) {
                    case 0: in = isalpha(c); break;
                    case 1: in = isdigit(c); break;
                    case 2: in = isalnum(c); break;
                    case 3: in = isupper(c); break;
                    case 4: in = islower(c); break;
                    case 5: in = isspace(c); break;
                    case 6: in = c == ' ' || c == '\t'; break;
                    case 7: in = ispunct(c); break;
                    case 8: in = isxdigit(c); break;
                    case 9: in = iscntrl(c); break;
                    case 10: in = isprint(c); break;
                    case 11: in = isgraph(c); break;
                    }
                    if (in)
                        out[n++] = (unsigned char)c;
                }
                s = e + 2;
                continue;
            }
        }
        c = (unsigned char)*s++;
        if (c == '\\' && *s) {
            c = (unsigned char)*s++;
            switch (c) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'a': c = 7; break;
            case 'b': c = 8; break;
            case 'f': c = 12; break;
            case 'v': c = 11; break;
            default:
                if (c >= '0' && c <= '7') {
                    c -= '0';
                    for (i = 0; i < 2 && *s >= '0' && *s <= '7'; i++)
                        c = c * 8 + (*s++ - '0');
                }
            }
        }
        if (*s == '-' && s[1]) {
            lo = c;
            s++;
            c = (unsigned char)*s++;
            if (c == '\\' && *s) {
                c = (unsigned char)*s++;
                if (c == 'n')
                    c = '\n';
                else if (c == 't')
                    c = '\t';
                else if (c >= '0' && c <= '7') {
                    c -= '0';
                    for (i = 0; i < 2 && *s >= '0' && *s <= '7'; i++)
                        c = c * 8 + (*s++ - '0');
                }
            }
            for (; lo <= c && n < 4096; lo++)
                out[n++] = (unsigned char)lo;
        } else
            out[n++] = (unsigned char)c;
    }
    return n;
}

int tr_main(int argc, char **argv)
{
    static unsigned char s1[4096], s2[4096];
    int map[256], del[256], sq[256];
    int i = 1, dflag = 0, sflag = 0, cflag = 0, n1, n2 = 0, c, last = -1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 'd')
                dflag = 1;
            else if (*p == 's')
                sflag = 1;
            else if (*p == 'c' || *p == 'C')
                cflag = 1;
        }
    }
    if (i >= argc)
        die("missing operand");
    n1 = tr_set(argv[i], s1);
    if (i + 1 < argc)
        n2 = tr_set(argv[i + 1], s2);
    if (cflag) {
        int in[256];
        memset(in, 0, sizeof in);
        for (c = 0; c < n1; c++)
            in[s1[c]] = 1;
        n1 = 0;
        for (c = 0; c < 256; c++)
            if (!in[c])
                s1[n1++] = (unsigned char)c;
    }
    for (c = 0; c < 256; c++) {
        map[c] = c;
        del[c] = sq[c] = 0;
    }
    if (dflag) {
        for (c = 0; c < n1; c++)
            del[s1[c]] = 1;
        for (c = 0; c < n2; c++)
            sq[s2[c]] = 1;
    } else {
        for (c = 0; c < n1; c++) {
            if (n2)
                map[s1[c]] = s2[c < n2 ? c : n2 - 1];
            if (sflag)
                sq[n2 ? map[s1[c]] : s1[c]] = 1;
        }
    }
    while ((c = getchar()) != EOF) {
        if (del[c])
            continue;
        c = map[c];
        if (sflag && sq[c] && c == last)
            continue;
        last = c;
        putchar(c);
    }
    return 0;
}

/* cut */
static int in_list(const char *list, long k)
{
    const char *p = list;
    while (*p) {
        long lo = 1, hi;
        char *end;
        if (*p != '-') {
            lo = strtol(p, &end, 10);
            p = end;
        }
        hi = lo;
        if (*p == '-') {
            p++;
            if (isdigit((unsigned char)*p)) {
                hi = strtol(p, &end, 10);
                p = end;
            } else
                hi = LONG_MAX;
        }
        if (k >= lo && k <= hi)
            return 1;
        if (*p == ',')
            p++;
        else if (*p)
            break;
    }
    return 0;
}

int cut_main(int argc, char **argv)
{
    int i, delim = '\t', mode = 0, only = 0, st = 0;
    const char *list = 0;
    Buf b;
    memset(&b, 0, sizeof b);
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        int o = argv[i][1];
        if (o == 'd')
            delim = (unsigned char)*optarg_of(argc, argv, &i, 2);
        else if (o == 'f' || o == 'c' || o == 'b') {
            mode = o;
            list = optarg_of(argc, argv, &i, 2);
        } else if (o == 's')
            only = 1;
        else
            die("bad option %s", argv[i]);
    }
    if (!list)
        die("missing list");
    do {
        FILE *f = i < argc && strcmp(argv[i], "-") ? fopen(argv[i], "r") : stdin;
        if (!f) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
            continue;
        }
        while (readline(f, &b)) {
            char *s = b.s, *e;
            long k;
            int first = 1;
            if (mode != 'f') {
                for (k = 1; *s; s++, k++)
                    if (in_list(list, k))
                        putchar(*s);
                putchar('\n');
                continue;
            }
            if (!strchr(s, delim)) {
                if (!only)
                    puts(s);
                continue;
            }
            for (k = 1;; k++) {
                e = strchr(s, delim);
                if (in_list(list, k)) {
                    if (!first)
                        putchar(delim);
                    first = 0;
                    fwrite(s, 1, e ? (size_t)(e - s) : strlen(s), stdout);
                }
                if (!e)
                    break;
                s = e + 1;
            }
            putchar('\n');
        }
        if (f != stdin)
            fclose(f);
    } while (++i < argc);
    return st;
}

static int vercmp(const char *a, const char *b)
{
    while (*a || *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            char *ea, *eb;
            unsigned long x = strtoul(a, &ea, 10), y = strtoul(b, &eb, 10);
            if (x != y)
                return x < y ? -1 : 1;
            a = ea;
            b = eb;
        } else {
            if (*a != *b)
                return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
            a++;
            b++;
        }
    }
    return 0;
}

/* sort [-bfgnrsuVh] [-t C] [-k F1[.C1][OPTS][,F2[.C2][OPTS]]]... [-o OUT] [FILE...]: keys compared in turn (each with its own
   OPTS, or the global ones when it has none), then the whole line unless -s / -u; -u keeps the first of lines whose keys are
   equal. Stable (a merge sort). Several -k were one before 11-29: ufsm's gpuq sorts its tickets with -k1,1n -k2,2n. */
#define S_NUM 1
#define S_REV 2
#define S_FOLD 4
#define S_VER 8
#define S_BLANK 16
#define S_HUM 32
typedef struct {
    int f1, c1, f2, c2, fl;
} SKey;
static SKey s_keys[16];
static int s_nkeys, s_glob, s_sep, s_stable;

static int s_flags(const char *s, const char **end)
{
    int fl = 0;
    for (; *s && strchr("bdfgnrVhMRi", *s); s++)
        fl |= *s == 'n' || *s == 'g' ? S_NUM : *s == 'r' ? S_REV : *s == 'f' ? S_FOLD : *s == 'V' ? S_VER : *s == 'b' ? S_BLANK
              : *s == 'h' ? S_HUM : 0;
    if (end)
        *end = s;
    return fl;
}

/* the start of field f (1-based) and character c (1-based) of line s; blank: leading blanks of the field skipped */
static const char *s_pos(const char *s, int f, int c, int blank)
{
    int i;
    for (i = 1; i < f && *s; i++) {
        if (s_sep) {
            const char *e = strchr(s, s_sep);
            s = e ? e + 1 : s + strlen(s);
        } else {
            while (*s == ' ' || *s == '\t')
                s++;
            while (*s && *s != ' ' && *s != '\t')
                s++;
        }
    }
    if (blank)
        while (*s == ' ' || *s == '\t')
            s++;
    for (i = 1; i < c && *s; i++)
        s++;
    return s;
}

/* the end of field f (c = 0: all of it), or of character c in it */
static const char *s_end(const char *s, int f, int c, int blank)
{
    const char *p = s_pos(s, f, 1, 0), *e;
    if (c) {
        p = s_pos(s, f, 1, blank);
        for (; c > 0 && *p; c--)
            p++;
        return p;
    }
    if (s_sep) {
        e = strchr(p, s_sep);
        return e ? e : p + strlen(p);
    }
    while (*p == ' ' || *p == '\t')
        p++;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    return p;
}

static double s_human(const char *s)
{
    char *e;
    double v = strtod(s, &e);
    if (*e) {
        const char *t = "KMGTPE", *q = strchr(t, *e);
        int k;
        if (q)
            for (k = 0; k <= q - t; k++)
                v *= 1024;
    }
    return v;
}

static int s_cmpkey(const char *a, const char *b, const SKey *k)
{
    int fl = k->fl ? k->fl : s_glob, r;
    const char *fa = k->f1 ? s_pos(a, k->f1, k->c1, fl & S_BLANK) : a, *fb = k->f1 ? s_pos(b, k->f1, k->c1, fl & S_BLANK) : b;
    const char *ea = k->f2 ? s_end(a, k->f2, k->c2, fl & S_BLANK) : a + strlen(a), *eb = k->f2 ? s_end(b, k->f2, k->c2, fl & S_BLANK) : b + strlen(b);
    size_t la = ea > fa ? (size_t)(ea - fa) : 0, lb = eb > fb ? (size_t)(eb - fb) : 0, n = la < lb ? la : lb;
    if (fl & (S_NUM | S_HUM)) {
        char *ca = xstrndup(fa, la), *cb = xstrndup(fb, lb);
        double x = fl & S_HUM ? s_human(ca) : strtod(ca, 0), y = fl & S_HUM ? s_human(cb) : strtod(cb, 0);
        free(ca);
        free(cb);
        r = x < y ? -1 : x > y;
    } else if (fl & S_VER) {
        char *ca = xstrndup(fa, la), *cb = xstrndup(fb, lb);
        r = vercmp(ca, cb);
        free(ca);
        free(cb);
    } else {
        r = fl & S_FOLD ? strncasecmp(fa, fb, n) : memcmp(fa, fb, n);
        if (!r)
            r = la < lb ? -1 : la > lb;
    }
    return fl & S_REV ? -r : r;
}

static int s_cmpkeys(const char *a, const char *b)
{
    int i, r;
    SKey whole = {0, 0, 0, 0, 0};
    if (!s_nkeys)
        return s_cmpkey(a, b, &whole);
    for (i = 0; i < s_nkeys; i++)
        if ((r = s_cmpkey(a, b, &s_keys[i])) != 0)
            return r;
    return 0;
}

static int s_uniq;
static int s_cmp(const char *a, const char *b)
{
    int r = s_cmpkeys(a, b);
    if (!r && !s_stable && !s_uniq) {
        r = strcmp(a, b);
        if (s_glob & S_REV)
            r = -r;
    }
    return r;
}

static void s_msort(char **v, char **tmp, int n)
{
    int m = n / 2, i = 0, j = m, k = 0;
    if (n < 2)
        return;
    s_msort(v, tmp, m);
    s_msort(v + m, tmp, n - m);
    while (i < m && j < n)
        tmp[k++] = s_cmp(v[j], v[i]) < 0 ? v[j++] : v[i++];
    while (i < m)
        tmp[k++] = v[i++];
    while (j < n)
        tmp[k++] = v[j++];
    memcpy(v, tmp, (size_t)n * sizeof *v);
}

int sort_main(int argc, char **argv)
{
    int i, n = 0, cap = 0, j, check = 0;
    const char *out = 0;
    char **lines = 0, **tmp;
    Buf b;
    s_nkeys = s_glob = s_sep = s_stable = s_uniq = 0;
    memset(&b, 0, sizeof b);
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (p = argv[i] + 1; *p; p++) {
            if (*p == 'u')
                s_uniq = 1;
            else if (*p == 's')
                s_stable = 1;
            else if (*p == 'c' || *p == 'C')
                check = 1;
            else if (*p == 'z' || *p == 'm')
                ;
            else if (strchr("bdfgnrVhMRi", *p))
                s_glob |= s_flags(p, 0);
            else if (*p == 't') {
                const char *t = optarg_of(argc, argv, &i, (int)(p - argv[i]) + 1);
                s_sep = !strcmp(t, "\\t") ? '\t' : (unsigned char)*t;
                break;
            } else if (*p == 'k') {
                const char *k = optarg_of(argc, argv, &i, (int)(p - argv[i]) + 1), *e;
                SKey *K;
                char *q;
                if (s_nkeys >= 16)
                    die("too many keys");
                K = &s_keys[s_nkeys++];
                memset(K, 0, sizeof *K);
                K->f1 = (int)strtol(k, &q, 10);
                if (K->f1 < 1)
                    die("invalid key '%s'", k);
                K->c1 = *q == '.' ? (int)strtol(q + 1, &q, 10) : 1;
                K->fl = s_flags(q, &e);
                if (*e == ',') {
                    K->f2 = (int)strtol(e + 1, &q, 10);
                    K->c2 = *q == '.' ? (int)strtol(q + 1, &q, 10) : 0;
                    K->fl |= s_flags(q, &e);
                }
                if (*e)
                    die("invalid key '%s'", k);
                break;
            } else if (*p == 'o') {
                out = optarg_of(argc, argv, &i, (int)(p - argv[i]) + 1);
                break;
            } else if (*p == 'S' || *p == 'T') {
                optarg_of(argc, argv, &i, (int)(p - argv[i]) + 1);
                break;
            } else
                die("bad option -%c", *p);
        }
    }
    do {
        FILE *f = i < argc && strcmp(argv[i], "-") ? fopen(argv[i], "r") : stdin;
        if (!f)
            die("%s: %s", argv[i], strerror(errno));
        while (readline(f, &b)) {
            if (n == cap) {
                cap = cap ? cap * 2 : 256;
                lines = xrealloc(lines, (size_t)cap * sizeof *lines);
            }
            lines[n++] = xstrndup(b.s, b.n);
        }
        if (f != stdin)
            fclose(f);
    } while (++i < argc);
    if (check) {
        for (j = 1; j < n; j++)
            if (s_cmp(lines[j - 1], lines[j]) > 0 || (s_uniq && !s_cmpkeys(lines[j - 1], lines[j]))) {
                fprintf(stderr, "sort: -:%d: disorder: %s\n", j + 1, lines[j]);
                return 1;
            }
        return 0;
    }
    tmp = xmalloc((size_t)(n ? n : 1) * sizeof *tmp);
    s_msort(lines, tmp, n);
    if (out && !freopen(out, "w", stdout))
        die("%s: %s", out, strerror(errno));
    for (j = 0; j < n; j++) {
        if (s_uniq && j && !s_cmpkeys(lines[j - 1], lines[j]))
            continue;
        puts(lines[j]);
    }
    return 0;
}

int uniq_main(int argc, char **argv)
{
    int i, count = 0, dup = 0, uniq = 0, have = 0;
    long n = 0;
    Buf b;
    char *prev = 0;
    FILE *f = stdin;
    memset(&b, 0, sizeof b);
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strchr(argv[i], 'c'))
            count = 1;
        if (strchr(argv[i], 'd'))
            dup = 1;
        if (strchr(argv[i], 'u'))
            uniq = 1;
    }
    if (i < argc && strcmp(argv[i], "-"))
        f = xfopen(argv[i], "r");
    if (i + 1 < argc && !freopen(argv[i + 1], "w", stdout))
        die("%s: %s", argv[i + 1], strerror(errno));
    for (;;) {
        int got = readline(f, &b);
        if (got && have && !strcmp(prev, b.s)) {
            n++;
            continue;
        }
        if (have && !(dup && n < 2) && !(uniq && n > 1)) {
            if (count)
                printf("%7ld %s\n", n, prev);
            else
                puts(prev);
        }
        if (!got)
            break;
        free(prev);
        prev = xstrndup(b.s, b.n);
        have = 1;
        n = 1;
    }
    return 0;
}

int xargs_main(int argc, char **argv)
{
    int i, maxargs = 0, zero = 0, noempty = 0, base, n, c, st = 0, any = 0;
    const char *repl = 0;
    char **cmd = 0;
    size_t size = 0;
    Buf b;
    static char *echo[] = { (char *)"echo", 0 };
    memset(&b, 0, sizeof b);
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *a = argv[i];
        if (a[1] == 'n')
            maxargs = atoi(optarg_of(argc, argv, &i, 2));
        else if (a[1] == '0')
            zero = 1;
        else if (a[1] == 'r')
            noempty = 1;
        else if (a[1] == 'I')
            repl = optarg_of(argc, argv, &i, 2);
        else if (a[1] == 's' || a[1] == 'P' || a[1] == 'L')
            optarg_of(argc, argv, &i, 2);
        else
            die("bad option %s", a);
    }
    if (i >= argc) {
        argv = echo;
        argc = 1;
        i = 0;
    }
    base = argc - i;
    cmd = xmalloc((size_t)(base + 2) * sizeof *cmd);
    memcpy(cmd, argv + i, (size_t)base * sizeof *cmd);
    n = base;
    for (;;) {
        int got = 0, quote = 0;
        b.n = 0;
        if (repl || zero) {
            while ((c = getchar()) != EOF && c != (zero ? 0 : '\n')) {
                bputc(&b, c);
                got = 1;
            }
            if (c != EOF)
                got = got || zero || repl;
            if (repl && !b.n && c != EOF)
                continue;
        } else {
            while ((c = getchar()) != EOF && isspace(c))
                ;
            for (; c != EOF; c = getchar()) {
                if (quote) {
                    if (c == quote)
                        quote = 0;
                    else
                        bputc(&b, c);
                } else if (c == '"' || c == '\'')
                    quote = c;
                else if (c == '\\') {
                    c = getchar();
                    if (c != EOF)
                        bputc(&b, c);
                } else if (isspace(c))
                    break;
                else
                    bputc(&b, c);
                got = 1;
            }
        }
        if (got && repl) {
            char **v = xmalloc((size_t)(base + 1) * sizeof *v);
            int k;
            for (k = 0; k < base; k++) {
                const char *s = argv[i + k], *h;
                Buf o;
                memset(&o, 0, sizeof o);
                while ((h = strstr(s, repl)) != 0) {
                    bput(&o, s, (size_t)(h - s));
                    bputs(&o, bstr(&b));
                    s = h + strlen(repl);
                }
                bputs(&o, s);
                v[k] = bstr(&o);
            }
            v[base] = 0;
            if (box_spawn(v))
                st = 123;
            any = 1;
            continue;
        }
        if (got) {
            cmd = xrealloc(cmd, (size_t)(n + 2) * sizeof *cmd);
            cmd[n++] = xstrndup(bstr(&b), b.n);
            size += b.n + 1;
        }
        if ((!got && (n > base || (!any && !noempty))) || (got && ((maxargs && n - base >= maxargs) || size > 100000))) {
            cmd[n] = 0;
            if (box_spawn(cmd))
                st = 123;
            any = 1;
            n = base;
            size = 0;
        }
        if (!got)
            break;
    }
    return st;
}

/* SHA-1 */
typedef struct Sha1 {
    unsigned int h[5];
    unsigned char buf[64];
    unsigned long len;
} Sha1;

#define ROL(x, n) ((((x) << (n)) | (((x) & 0xffffffffu) >> (32 - (n)))) & 0xffffffffu)

static void sha1_block(Sha1 *s, const unsigned char *p)
{
    unsigned int w[80], a, b, c, d, e, f, k, t;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (unsigned)p[i * 4] << 24 | (unsigned)p[i * 4 + 1] << 16 | (unsigned)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (; i < 80; i++) {
        t = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
        w[i] = ROL(t, 1);
    }
    a = s->h[0];
    b = s->h[1];
    c = s->h[2];
    d = s->h[3];
    e = s->h[4];
    for (i = 0; i < 80; i++) {
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcu;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6u;
        }
        t = (ROL(a, 5) + (f & 0xffffffffu) + e + k + w[i]) & 0xffffffffu;
        e = d;
        d = c;
        c = ROL(b, 30);
        b = a;
        a = t;
    }
    s->h[0] = (s->h[0] + a) & 0xffffffffu;
    s->h[1] = (s->h[1] + b) & 0xffffffffu;
    s->h[2] = (s->h[2] + c) & 0xffffffffu;
    s->h[3] = (s->h[3] + d) & 0xffffffffu;
    s->h[4] = (s->h[4] + e) & 0xffffffffu;
}

static int sha1_file(const char *name)
{
    Sha1 s;
    FILE *f = strcmp(name, "-") ? fopen(name, "r") : stdin;
    size_t n, fill = 0;
    unsigned long bits;
    int i;
    if (!f) {
        warn("%s: %s", name, strerror(errno));
        return 1;
    }
    s.h[0] = 0x67452301u;
    s.h[1] = 0xefcdab89u;
    s.h[2] = 0x98badcfeu;
    s.h[3] = 0x10325476u;
    s.h[4] = 0xc3d2e1f0u;
    s.len = 0;
    while ((n = fread(s.buf + fill, 1, 64 - fill, f)) > 0) {
        s.len += n;
        fill += n;
        if (fill == 64) {
            sha1_block(&s, s.buf);
            fill = 0;
        }
    }
    if (f != stdin)
        fclose(f);
    bits = s.len * 8;
    s.buf[fill++] = 0x80;
    if (fill > 56) {
        memset(s.buf + fill, 0, 64 - fill);
        sha1_block(&s, s.buf);
        fill = 0;
    }
    memset(s.buf + fill, 0, 64 - fill);
    for (i = 0; i < 8; i++)
        s.buf[63 - i] = (unsigned char)(bits >> (8 * i));
    sha1_block(&s, s.buf);
    for (i = 0; i < 5; i++)
        printf("%08x", s.h[i]);
    printf("  %s\n", name);
    return 0;
}

int sha1sum_main(int argc, char **argv)
{
    int i = 1, st = 0;
    while (i < argc && argv[i][0] == '-' && argv[i][1])
        i++;
    if (i >= argc)
        return sha1_file("-");
    for (; i < argc; i++)
        st |= sha1_file(argv[i]);
    return st;
}

/* SHA-256 */
#define ROR(x, n) (((((x) & 0xffffffffu) >> (n)) | ((x) << (32 - (n)))) & 0xffffffffu)

void box_sha256_block(unsigned int *h, const unsigned char *p)
{
    static const unsigned int k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    unsigned int w[64], v[8], t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (unsigned)p[i * 4] << 24 | (unsigned)p[i * 4 + 1] << 16 | (unsigned)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (; i < 64; i++) {
        unsigned int a = w[i - 15], b = w[i - 2];
        w[i] = (w[i - 16] + (ROR(a, 7) ^ ROR(a, 18) ^ (a >> 3)) + w[i - 7] + (ROR(b, 17) ^ ROR(b, 19) ^ (b >> 10))) & 0xffffffffu;
    }
    for (i = 0; i < 8; i++)
        v[i] = h[i];
    for (i = 0; i < 64; i++) {
        t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        v[7] = v[6];
        v[6] = v[5];
        v[5] = v[4];
        v[4] = (v[3] + t1) & 0xffffffffu;
        v[3] = v[2];
        v[2] = v[1];
        v[1] = v[0];
        v[0] = (t1 + t2) & 0xffffffffu;
    }
    for (i = 0; i < 8; i++)
        h[i] = (h[i] + v[i]) & 0xffffffffu;
}

static int sha256_file(const char *name)
{
    unsigned int h[8];
    unsigned char buf[64];
    FILE *f = strcmp(name, "-") ? fopen(name, "r") : stdin;
    size_t n, fill = 0;
    unsigned long len = 0, bits;
    int i;
    if (!f) {
        warn("%s: %s", name, strerror(errno));
        return 1;
    }
    h[0] = 0x6a09e667u;
    h[1] = 0xbb67ae85u;
    h[2] = 0x3c6ef372u;
    h[3] = 0xa54ff53au;
    h[4] = 0x510e527fu;
    h[5] = 0x9b05688cu;
    h[6] = 0x1f83d9abu;
    h[7] = 0x5be0cd19u;
    while ((n = fread(buf + fill, 1, 64 - fill, f)) > 0) {
        len += n;
        fill += n;
        if (fill == 64) {
            box_sha256_block(h, buf);
            fill = 0;
        }
    }
    if (f != stdin)
        fclose(f);
    bits = len * 8;
    buf[fill++] = 0x80;
    if (fill > 56) {
        memset(buf + fill, 0, 64 - fill);
        box_sha256_block(h, buf);
        fill = 0;
    }
    memset(buf + fill, 0, 64 - fill);
    for (i = 0; i < 8; i++)
        buf[63 - i] = (unsigned char)(bits >> (8 * i));
    box_sha256_block(h, buf);
    for (i = 0; i < 8; i++)
        printf("%08x", h[i]);
    printf("  %s\n", name);
    return 0;
}

int sha256sum_main(int argc, char **argv)
{
    int i = 1, st = 0;
    while (i < argc && argv[i][0] == '-' && argv[i][1])
        i++;
    if (i >= argc)
        return sha256_file("-");
    for (; i < argc; i++)
        st |= sha256_file(argv[i]);
    return st;
}

/* comm [-123] FILE1 FILE2: the lines of two sorted files in three columns: only in the first, only in the second, in both */
int comm_main(int argc, char **argv)
{
    int i, hide[3], ha, hb;
    FILE *fa, *fb;
    Buf a, b;
    const char *p;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    hide[0] = hide[1] = hide[2] = 0;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++)
        for (p = argv[i] + 1; *p; p++) {
            if (*p < '1' || *p > '3')
                die("unknown option -%c", *p);
            hide[*p - '1'] = 1;
        }
    if (argc - i != 2)
        die("usage: comm [-123] FILE1 FILE2");
    fa = xfopen(argv[i], "r");
    fb = xfopen(argv[i + 1], "r");
    ha = readline(fa, &a);
    hb = readline(fb, &b);
    while (ha || hb) {
        int c = !ha ? 1 : !hb ? -1 : strcmp(bstr(&a), bstr(&b)), col = c < 0 ? 0 : c > 0 ? 1 : 2, k;
        if (!hide[col]) {
            for (k = 0; k < col; k++)
                if (!hide[k])
                    putchar('\t');
            puts(c > 0 ? bstr(&b) : bstr(&a));
        }
        if (c <= 0)
            ha = readline(fa, &a);
        if (c >= 0)
            hb = readline(fb, &b);
    }
    return 0;
}
