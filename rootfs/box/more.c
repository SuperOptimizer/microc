/* The tools one types at a terminal on a machine one has just reached, beyond what a build needs:
     stty clear reset tput tty        the terminal
     chown chgrp mkfifo sync time watch tree
     hexdump xxd strings file base64 cksum
     printenv yes tac nl paste split column
     wget (curl under that name's options), rsync (which is not here: says what is)
   Each takes the options people use with the usual tool of that name, and says so when given another. */
#include "box.h"
#include <grp.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <termios.h>

/* (these tools leave with 1 when they cannot do what was asked, as the usual ones of their names do) */
static void fail(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "%s: ", prog);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}
#define die fail

/* ================================================================ the terminal */

typedef struct TFlag {
    const char *name;
    int which; /* 0 iflag, 1 oflag, 2 cflag, 3 lflag */
    unsigned long bit;
} TFlag;
static const TFlag tflags[] = {
    {"ignbrk", 0, IGNBRK}, {"brkint", 0, BRKINT}, {"ignpar", 0, IGNPAR}, {"parmrk", 0, PARMRK}, {"inpck", 0, INPCK}, {"istrip", 0, ISTRIP},
    {"inlcr", 0, INLCR},   {"igncr", 0, IGNCR},   {"icrnl", 0, ICRNL},   {"ixon", 0, IXON},     {"ixoff", 0, IXOFF}, {"ixany", 0, IXANY},
    {"opost", 1, OPOST},   {"onlcr", 1, ONLCR},   {"ocrnl", 1, OCRNL},   {"onocr", 1, ONOCR},   {"onlret", 1, ONLRET},
    {"parenb", 2, PARENB}, {"parodd", 2, PARODD}, {"hupcl", 2, HUPCL},   {"cstopb", 2, CSTOPB}, {"cread", 2, CREAD}, {"clocal", 2, CLOCAL},
    {"isig", 3, ISIG},     {"icanon", 3, ICANON}, {"iexten", 3, IEXTEN}, {"echo", 3, ECHO},     {"echoe", 3, ECHOE}, {"echok", 3, ECHOK},
    {"echonl", 3, ECHONL}, {"noflsh", 3, NOFLSH}, {"tostop", 3, TOSTOP}, {0, 0, 0}};
typedef struct TChar {
    const char *name;
    int idx;
} TChar;
static const TChar tchars[] = {{"intr", VINTR}, {"quit", VQUIT}, {"erase", VERASE}, {"kill", VKILL}, {"eof", VEOF},   {"eol", VEOL},
                               {"start", VSTART}, {"stop", VSTOP}, {"susp", VSUSP}, {"min", VMIN},   {"time", VTIME}, {0, 0}};

static tcflag_t *tfield(struct termios *t, int which)
{
    return which == 0 ? &t->c_iflag : which == 1 ? &t->c_oflag : which == 2 ? &t->c_cflag : &t->c_lflag;
}
static void tsane(struct termios *t)
{
    t->c_iflag = (t->c_iflag & ~(tcflag_t)(IGNBRK | INLCR | IGNCR | IXOFF | IXANY | ISTRIP | PARMRK)) | BRKINT | ICRNL | IXON;
    t->c_oflag = (t->c_oflag & ~(tcflag_t)(OCRNL | ONOCR | ONLRET)) | OPOST | ONLCR;
    t->c_cflag |= CREAD;
    t->c_lflag = (t->c_lflag & ~(tcflag_t)(ECHONL | NOFLSH | TOSTOP)) | ISIG | ICANON | IEXTEN | ECHO | ECHOE | ECHOK;
    t->c_cc[VINTR] = 3, t->c_cc[VQUIT] = 28, t->c_cc[VERASE] = 127, t->c_cc[VKILL] = 21, t->c_cc[VEOF] = 4, t->c_cc[VSTART] = 17;
    t->c_cc[VSTOP] = 19, t->c_cc[VSUSP] = 26, t->c_cc[VMIN] = 1, t->c_cc[VTIME] = 0;
}
static const char *tshow(int c)
{
    static char b[8];
    if (c == 0)
        return "<undef>";
    if (c < 32)
        snprintf(b, sizeof b, "^%c", c + 64);
    else if (c == 127)
        return "^?";
    else if (c >= 128)
        snprintf(b, sizeof b, "M-%c", c - 128 < 32 ? '?' : c - 128);
    else
        snprintf(b, sizeof b, "%c", c);
    return b;
}
static long tspeed(speed_t s)
{
    static const struct { speed_t s; long v; } tab[] = {{B0, 0}, {B300, 300}, {B1200, 1200}, {B2400, 2400}, {B4800, 4800}, {B9600, 9600},
                                                       {B19200, 19200}, {B38400, 38400}, {B57600, 57600}, {B115200, 115200}, {B230400, 230400}};
    size_t i;
    for (i = 0; i < sizeof tab / sizeof tab[0]; i++)
        if (tab[i].s == s)
            return tab[i].v;
    return 38400;
}

/* stty [-F DEVICE] [-a | -g | size | SETTING...]: the terminal's line settings. Settings: sane, raw, -raw / cooked, a flag
   by name or -name (echo, icanon, isig, opost, onlcr, icrnl, ixon, ...), rows N, cols N, a character (intr ^C, erase ^?,
   min 1, time 0), or what -g printed. */
int stty_main(int argc, char **argv)
{
    struct termios t;
    struct winsize w;
    int i = 1, fd = 0, all = 0, changed = 0, wchanged = 0, k;
    if (i + 1 < argc && (!strcmp(argv[i], "-F") || !strcmp(argv[i], "--file"))) {
        if ((fd = open(argv[i + 1], O_RDWR | O_NONBLOCK | O_NOCTTY)) < 0)
            die("%s: %s", argv[i + 1], strerror(errno));
        i += 2;
    }
    if (tcgetattr(fd, &t) < 0)
        die("standard input: %s", errno == ENOTTY ? "not a terminal" : strerror(errno));
    memset(&w, 0, sizeof w);
    ioctl(fd, TIOCGWINSZ, &w);
    if (i < argc && !strcmp(argv[i], "size") && i + 1 == argc) {
        printf("%d %d\n", w.ws_row, w.ws_col);
        return 0;
    }
    if (i < argc && (!strcmp(argv[i], "-g") || !strcmp(argv[i], "--save"))) {
        printf("%lx:%lx:%lx:%lx", (unsigned long)t.c_iflag, (unsigned long)t.c_oflag, (unsigned long)t.c_cflag, (unsigned long)t.c_lflag);
        for (k = 0; k < NCCS; k++)
            printf(":%x", t.c_cc[k]);
        printf("\n");
        return 0;
    }
    if (i < argc && (!strcmp(argv[i], "-a") || !strcmp(argv[i], "--all")))
        all = 1, i++;
    if (i == argc) {
        printf("speed %ld baud; rows %d; columns %d;\n", tspeed(cfgetospeed(&t)), w.ws_row, w.ws_col);
        for (k = 0; tchars[k].name; k++) {
            if (tchars[k].idx == VMIN || tchars[k].idx == VTIME)
                printf("%s = %d; ", tchars[k].name, t.c_cc[tchars[k].idx]);
            else if (all || (tchars[k].idx == VINTR && t.c_cc[VINTR] != 3) || (tchars[k].idx == VERASE && t.c_cc[VERASE] != 127))
                printf("%s = %s; ", tchars[k].name, tshow(t.c_cc[tchars[k].idx]));
        }
        printf("\n");
        for (k = 0; tflags[k].name; k++) {
            int on = (*tfield(&t, tflags[k].which) & tflags[k].bit) != 0;
            if (all || !strcmp(tflags[k].name, "echo") || !strcmp(tflags[k].name, "icanon") || !strcmp(tflags[k].name, "isig") ||
                !strcmp(tflags[k].name, "opost") || !strcmp(tflags[k].name, "icrnl") || !strcmp(tflags[k].name, "onlcr"))
                printf("%s%s%s", on ? "" : "-", tflags[k].name, tflags[k + 1].name && tflags[k + 1].which != tflags[k].which && all ? "\n" : " ");
        }
        printf("\n");
        return 0;
    }
    for (; i < argc; i++) {
        const char *a = argv[i];
        int neg = a[0] == '-';
        const char *n = a + neg;
        if (strchr(a, ':')) { /* what -g printed */
            unsigned long f[4];
            char *e = (char *)a;
            for (k = 0; k < 4; k++) {
                f[k] = strtoul(e, &e, 16);
                if (*e == ':')
                    e++;
            }
            t.c_iflag = (tcflag_t)f[0], t.c_oflag = (tcflag_t)f[1], t.c_cflag = (tcflag_t)f[2], t.c_lflag = (tcflag_t)f[3];
            for (k = 0; k < NCCS && *e; k++) {
                t.c_cc[k] = (cc_t)strtoul(e, &e, 16);
                if (*e == ':')
                    e++;
            }
            changed = 1;
            continue;
        }
        if (!strcmp(a, "sane")) {
            tsane(&t);
            changed = 1;
        } else if (!strcmp(a, "raw") || !strcmp(a, "-cooked")) {
            t.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
            t.c_oflag &= ~(tcflag_t)OPOST;
            t.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
            t.c_cc[VMIN] = 1, t.c_cc[VTIME] = 0;
            changed = 1;
        } else if (!strcmp(a, "-raw") || !strcmp(a, "cooked")) {
            t.c_iflag |= BRKINT | ICRNL | IXON;
            t.c_oflag |= OPOST;
            t.c_lflag |= ISIG | ICANON | IEXTEN;
            changed = 1;
        } else if ((!strcmp(a, "rows") || !strcmp(a, "cols") || !strcmp(a, "columns")) && i + 1 < argc) {
            if (a[0] == 'r')
                w.ws_row = (unsigned short)atoi(argv[++i]);
            else
                w.ws_col = (unsigned short)atoi(argv[++i]);
            wchanged = 1;
        } else if (!strcmp(a, "size")) {
            printf("%d %d\n", w.ws_row, w.ws_col);
        } else if (!strcmp(a, "speed") || !strcmp(a, "ispeed") || !strcmp(a, "ospeed") || isdigit((unsigned char)a[0])) {
            if (!isdigit((unsigned char)a[0]) && i + 1 < argc && isdigit((unsigned char)argv[i + 1][0]))
                i++; /* (the speed of a terminal that is not a wire: taken and left) */
        } else {
            for (k = 0; tflags[k].name && strcmp(tflags[k].name, n); k++) {}
            if (tflags[k].name) {
                if (neg)
                    *tfield(&t, tflags[k].which) &= ~(tcflag_t)tflags[k].bit;
                else
                    *tfield(&t, tflags[k].which) |= (tcflag_t)tflags[k].bit;
                changed = 1;
                continue;
            }
            for (k = 0; tchars[k].name && strcmp(tchars[k].name, a); k++) {}
            if (tchars[k].name && i + 1 < argc) {
                const char *v = argv[++i];
                int c;
                if (tchars[k].idx == VMIN || tchars[k].idx == VTIME)
                    c = atoi(v);
                else if (!strcmp(v, "undef") || !strcmp(v, "^-"))
                    c = 0;
                else if (v[0] == '^' && v[1])
                    c = v[1] == '?' ? 127 : toupper((unsigned char)v[1]) - 64;
                else if (isdigit((unsigned char)v[0]) && v[1])
                    c = (int)strtol(v, 0, 0);
                else
                    c = (unsigned char)v[0];
                t.c_cc[tchars[k].idx] = (cc_t)c;
                changed = 1;
                continue;
            }
            die("%s: not a setting this stty knows", a);
        }
    }
    if (changed && tcsetattr(fd, TCSADRAIN, &t) < 0)
        die("standard input: %s", strerror(errno));
    if (wchanged && ioctl(fd, TIOCSWINSZ, &w) < 0)
        die("standard input: %s", strerror(errno));
    return 0;
}

int clear_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    fputs("\033[H\033[2J\033[3J", stdout);
    return 0;
}

/* reset: the terminal as it is when new (its own reset sequence), the line settings sane */
int reset_main(int argc, char **argv)
{
    struct termios t;
    int fd = isatty(2) ? 2 : isatty(1) ? 1 : 0;
    (void)argc;
    (void)argv;
    if (tcgetattr(fd, &t) == 0) {
        tsane(&t);
        tcsetattr(fd, TCSADRAIN, &t);
    }
    fputs("\033c\033[!p\033[?3;4l\033[4l\033>\033[?1049l\033[m\033[?25h\033[H\033[2J", stdout);
    return 0;
}

/* tput CAPABILITY [N...]: the sequence for an ANSI / xterm terminal (the only kind there is to a pod), or the number */
int tput_main(int argc, char **argv)
{
    static const struct { const char *name, *seq; } caps[] = {
        {"clear", "\033[H\033[2J"}, {"sgr0", "\033[m"}, {"bold", "\033[1m"}, {"dim", "\033[2m"}, {"smul", "\033[4m"}, {"rmul", "\033[24m"},
        {"rev", "\033[7m"}, {"smso", "\033[7m"}, {"rmso", "\033[27m"}, {"blink", "\033[5m"}, {"sitm", "\033[3m"}, {"ritm", "\033[23m"},
        {"civis", "\033[?25l"}, {"cnorm", "\033[?25h"}, {"el", "\033[K"}, {"el1", "\033[1K"}, {"ed", "\033[J"}, {"smcup", "\033[?1049h"},
        {"rmcup", "\033[?1049l"}, {"sc", "\0337"}, {"rc", "\0338"}, {"home", "\033[H"}, {"cuu1", "\033[A"}, {"cud1", "\n"},
        {"cuf1", "\033[C"}, {"cub1", "\b"}, {"bel", "\a"}, {"cr", "\r"}, {"op", "\033[39;49m"}, {"init", ""}, {"reset", "\033c"}, {0, 0}};
    struct winsize w;
    const char *c, *term = getenv("TERM");
    int i = 1, k, n1, n2;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "-T") && i + 1 < argc)
            term = argv[++i];
        else if (!strncmp(argv[i], "-T", 2))
            term = argv[i] + 2;
        i++;
    }
    if (i >= argc)
        die("usage: tput CAPABILITY [N...]   (clear, cols, lines, colors, setaf N, setab N, sgr0, bold, cup ROW COL, ...)");
    c = argv[i];
    n1 = i + 1 < argc ? atoi(argv[i + 1]) : 0;
    n2 = i + 2 < argc ? atoi(argv[i + 2]) : 0;
    memset(&w, 0, sizeof w);
    if (ioctl(2, TIOCGWINSZ, &w) < 0 && ioctl(1, TIOCGWINSZ, &w) < 0)
        ioctl(0, TIOCGWINSZ, &w);
    if (!strcmp(c, "cols") || !strcmp(c, "columns"))
        printf("%d\n", w.ws_col ? w.ws_col : getenv("COLUMNS") ? atoi(getenv("COLUMNS")) : 80);
    else if (!strcmp(c, "lines"))
        printf("%d\n", w.ws_row ? w.ws_row : getenv("LINES") ? atoi(getenv("LINES")) : 24);
    else if (!strcmp(c, "colors"))
        printf("%d\n", !term || !strcmp(term, "dumb") ? -1 : strstr(term, "256") || strstr(term, "kitty") || strstr(term, "direct") ? 256 : 8);
    else if (!strcmp(c, "longname"))
        printf("%s", term ? term : "unknown");
    else if (!strcmp(c, "setaf") || !strcmp(c, "setab")) {
        int base = c[4] == 'f' ? 30 : 40;
        if (n1 < 8)
            printf("\033[%dm", base + n1);
        else if (n1 < 16)
            printf("\033[%dm", base + 60 + n1 - 8);
        else
            printf("\033[%d;5;%dm", base + 8, n1);
    } else if (!strcmp(c, "cup"))
        printf("\033[%d;%dH", n1 + 1, n2 + 1);
    else if (!strcmp(c, "cuu") || !strcmp(c, "cud") || !strcmp(c, "cuf") || !strcmp(c, "cub"))
        printf("\033[%d%c", n1, c[2] == 'u' ? 'A' : c[2] == 'd' ? 'B' : c[2] == 'f' ? 'C' : 'D');
    else if (!strcmp(c, "hpa"))
        printf("\033[%dG", n1 + 1);
    else {
        for (k = 0; caps[k].name && strcmp(caps[k].name, c); k++) {}
        if (!caps[k].name) {
            warn("unknown terminal capability '%s'", c);
            return 4;
        }
        if (term && !strcmp(term, "dumb") && caps[k].seq[0] == 27)
            return 1;
        fputs(caps[k].seq, stdout);
    }
    return 0;
}

int tty_main(int argc, char **argv)
{
    char link[64], name[512];
    long n;
    int silent = argc > 1 && (!strcmp(argv[1], "-s") || !strcmp(argv[1], "--silent") || !strcmp(argv[1], "--quiet"));
    if (!isatty(0)) {
        if (!silent)
            puts("not a tty");
        return 1;
    }
    snprintf(link, sizeof link, "/proc/self/fd/0");
    n = readlink(link, name, sizeof name - 1);
    if (!silent) {
        if (n > 0) {
            name[n] = 0;
            puts(name);
        } else
            puts("/dev/tty");
    }
    return 0;
}

/* ================================================================ files */

static long id_of(const char *s, int group)
{
    char *e;
    long v;
    if (!*s)
        return -1;
    v = strtol(s, &e, 10);
    if (!*e)
        return v;
    if (group) {
        struct group *g = getgrnam(s);
        if (!g)
            die("%s: no such group", s);
        return (long)g->gr_gid;
    } else {
        struct passwd *p = getpwnam(s);
        if (!p)
            die("%s: no such user", s);
        return (long)p->pw_uid;
    }
}
static int chown_walk(const char *path, long uid, long gid, int rec, int nofollow, int verbose)
{
    struct stat st;
    int r = 0;
    if ((nofollow ? lchown(path, (uid_t)uid, (gid_t)gid) : chown(path, (uid_t)uid, (gid_t)gid)) < 0) {
        warn("%s: %s", path, strerror(errno));
        r = 1;
    } else if (verbose)
        printf("ownership of '%s' set\n", path);
    if (rec && lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *de;
        if (!d) {
            warn("%s: %s", path, strerror(errno));
            return 1;
        }
        while ((de = readdir(d)) != 0) {
            char *full;
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            full = xmalloc(strlen(path) + strlen(de->d_name) + 2);
            sprintf(full, "%s/%s", path, de->d_name);
            r |= chown_walk(full, uid, gid, rec, 1, verbose);
            free(full);
        }
        closedir(d);
    }
    return r;
}
/* chown [-R] [-h] [-v] OWNER[:GROUP] | :GROUP | --reference=FILE  FILE...;  chgrp [-R] [-h] GROUP FILE... */
int chown_main(int argc, char **argv)
{
    int i, rec = 0, nofollow = 0, verbose = 0, st = 0, grp = !strcmp(argv[0], "chgrp");
    long uid = -1, gid = -1;
    const char *ref = 0;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *p;
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        if (!strcmp(argv[i], "--recursive"))
            rec = 1;
        else if (!strcmp(argv[i], "--no-dereference"))
            nofollow = 1;
        else if (!strncmp(argv[i], "--reference=", 12))
            ref = argv[i] + 12;
        else if (argv[i][1] == '-')
            die("unknown option %s", argv[i]);
        else
            for (p = argv[i] + 1; *p; p++) {
                if (*p == 'R')
                    rec = 1;
                else if (*p == 'h')
                    nofollow = 1;
                else if (*p == 'v' || *p == 'c')
                    verbose = 1;
                else if (*p != 'f' && *p != 'P' && *p != 'H' && *p != 'L')
                    die("unknown option -%c", *p);
            }
    }
    if (ref) {
        struct stat rs;
        if (stat(ref, &rs) < 0)
            die("%s: %s", ref, strerror(errno));
        uid = grp ? -1 : (long)rs.st_uid, gid = (long)rs.st_gid;
    } else {
        char *spec, *sep;
        if (i >= argc)
            die("usage: %s [-R] [-h] %s FILE...", argv[0], grp ? "GROUP" : "OWNER[:GROUP]");
        spec = xstrdup(argv[i++]);
        if (grp)
            gid = id_of(spec, 1);
        else {
            sep = strchr(spec, ':');
            if (!sep)
                sep = strchr(spec, '.') && !getpwnam(spec) ? strchr(spec, '.') : 0;
            if (sep) {
                *sep = 0;
                gid = id_of(sep + 1, 1);
                if (gid < 0 && *spec) { /* "user:": the user's own group */
                    struct passwd *p = getpwnam(spec);
                    if (p)
                        gid = (long)p->pw_gid;
                }
            }
            uid = id_of(spec, 0);
        }
    }
    if (i >= argc)
        die("usage: %s [-R] [-h] %s FILE...", argv[0], grp ? "GROUP" : "OWNER[:GROUP]");
    for (; i < argc; i++)
        st |= chown_walk(argv[i], uid, gid, rec, nofollow, verbose);
    return st;
}

int mkfifo_main(int argc, char **argv)
{
    int i = 1, st = 0;
    mode_t mode = 0666;
    if (i + 1 < argc && !strcmp(argv[i], "-m")) {
        mode = (mode_t)strtol(argv[i + 1], 0, 8);
        i += 2;
    } else if (i < argc && !strncmp(argv[i], "--mode=", 7))
        mode = (mode_t)strtol(argv[i++] + 7, 0, 8);
    if (i >= argc)
        die("usage: mkfifo [-m MODE] NAME...");
    for (; i < argc; i++)
        if (mknod(argv[i], S_IFIFO | mode, 0) < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
        }
    return st;
}

int sync_main(int argc, char **argv)
{
    int i, st = 0;
    if (argc < 2 || argv[1][0] == '-') {
        sync();
        return 0;
    }
    for (i = 1; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0 || fsync(fd) < 0) {
            warn("%s: %s", argv[i], strerror(errno));
            st = 1;
        }
        if (fd >= 0)
            close(fd);
    }
    return st;
}

/* time [-p] [-v] COMMAND...: how long it ran, on standard error, after it (real, user, sys in seconds; -v: also the most
   memory it held). A shell's own `time` word is something else: this one is a program and times one command. */
int time_main(int argc, char **argv)
{
    int i = 1, verbose = 0, wst = 0, code;
    struct timeval t0, t1;
    struct rusage ru;
    pid_t pid;
    double real;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose"))
            verbose = 1;
        else if (!strcmp(argv[i], "--")) {
            i++;
            break;
        } else if (strcmp(argv[i], "-p"))
            die("unknown option %s", argv[i]);
        i++;
    }
    if (i >= argc)
        die("usage: time [-p] [-v] COMMAND...");
    gettimeofday(&t0, 0);
    fflush(stdout);
    pid = fork();
    if (pid < 0)
        die("fork: %s", strerror(errno));
    if (pid == 0) {
        box_exec(argv + i, environ);
        _exit(127);
    }
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    while (wait4(pid, &wst, 0, &ru) < 0 && errno == EINTR) {}
    gettimeofday(&t1, 0);
    real = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_usec - t0.tv_usec) / 1e6;
    code = WIFEXITED(wst) ? WEXITSTATUS(wst) : 128 + WTERMSIG(wst);
    fprintf(stderr, "real %.2f\nuser %.2f\nsys %.2f\n", real, (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec / 1e6,
            (double)ru.ru_stime.tv_sec + (double)ru.ru_stime.tv_usec / 1e6);
    if (verbose)
        fprintf(stderr, "maximum resident set size (KB) %ld\nexit status %d\n", (long)ru.ru_maxrss, code);
    return code;
}

/* watch [-n SECONDS] [-t] [-e] COMMAND...: the command again and again, each time on a cleared screen, until ^C */
int watch_main(int argc, char **argv)
{
    int i = 1, title = 1, onerr = 0, st;
    double every = 2;
    Buf cmd;
    memset(&cmd, 0, sizeof cmd);
    while (i < argc && argv[i][0] == '-') {
        if ((!strcmp(argv[i], "-n") || !strcmp(argv[i], "--interval")) && i + 1 < argc)
            every = atof(argv[++i]);
        else if (!strncmp(argv[i], "-n", 2) && argv[i][2])
            every = atof(argv[i] + 2);
        else if (!strcmp(argv[i], "-t") || !strcmp(argv[i], "--no-title"))
            title = 0;
        else if (!strcmp(argv[i], "-e") || !strcmp(argv[i], "--errexit"))
            onerr = 1;
        else if (!strcmp(argv[i], "--")) {
            i++;
            break;
        } else if (strcmp(argv[i], "-d") && strcmp(argv[i], "-c") && strcmp(argv[i], "--color") && strcmp(argv[i], "-x"))
            die("unknown option %s", argv[i]);
        i++;
    }
    if (i >= argc)
        die("usage: watch [-n SECONDS] [-t] COMMAND...");
    if (every < 0.1)
        every = 0.1;
    for (; i < argc; i++) {
        if (cmd.n)
            bputc(&cmd, ' ');
        bputs(&cmd, argv[i]);
    }
    for (;;) {
        char *av[4];
        time_t now = time(0);
        char when[64];
        struct timeval tv;
        fputs("\033[H\033[2J", stdout);
        if (title) {
            strftime(when, sizeof when, "%a %b %e %H:%M:%S %Y", localtime(&now));
            printf("Every %.1fs: %s    %s\n\n", every, bstr(&cmd), when);
        }
        fflush(stdout);
        av[0] = (char *)"sh", av[1] = (char *)"-c", av[2] = bstr(&cmd), av[3] = 0;
        st = box_spawn(av);
        if (st && onerr)
            return st;
        if (st >= 128) /* (stopped by a signal: so is this) */
            return st;
        tv.tv_sec = (long)every;
        tv.tv_usec = (long)((every - (double)(long)every) * 1e6);
        select(0, 0, 0, 0, &tv);
    }
}

typedef struct TreeCount {
    long dirs, files;
} TreeCount;
static int tree_all, tree_dirs, tree_max = -1, tree_ascii;
static int tree_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void tree_walk(const char *path, const char *prefix, int depth, TreeCount *tc)
{
    DIR *d = opendir(path);
    struct dirent *de;
    char **names = 0;
    int n = 0, cap = 0, i;
    if (!d) {
        printf("%s%s [%s]\n", prefix, tree_ascii ? "`-- " : "\342\224\224\342\224\200\342\224\200 ", strerror(errno));
        return;
    }
    while ((de = readdir(d)) != 0) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || (!tree_all && de->d_name[0] == '.'))
            continue;
        if (n == cap)
            names = xrealloc(names, (size_t)(cap = cap ? cap * 2 : 32) * sizeof *names);
        names[n++] = xstrdup(de->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof *names, tree_cmp);
    if (tree_dirs) { /* only the directories count as entries */
        int k = 0;
        for (i = 0; i < n; i++) {
            char *full = xmalloc(strlen(path) + strlen(names[i]) + 2);
            struct stat st;
            sprintf(full, "%s/%s", path, names[i]);
            if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode))
                names[k++] = names[i];
            free(full);
        }
        n = k;
    }
    for (i = 0; i < n; i++) {
        char *full = xmalloc(strlen(path) + strlen(names[i]) + 2), *deeper;
        struct stat st;
        int last = i == n - 1;
        sprintf(full, "%s/%s", path, names[i]);
        printf("%s%s%s", prefix, tree_ascii ? (last ? "`-- " : "|-- ") : last ? "\342\224\224\342\224\200\342\224\200 " : "\342\224\234\342\224\200\342\224\200 ",
               names[i]);
        if (lstat(full, &st) == 0 && S_ISLNK(st.st_mode)) {
            char t[4096];
            long k = readlink(full, t, sizeof t - 1);
            if (k > 0) {
                t[k] = 0;
                printf(" -> %s", t);
            }
        }
        printf("\n");
        if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            tc->dirs++;
            if (tree_max < 0 || depth < tree_max) {
                deeper = xmalloc(strlen(prefix) + 16);
                sprintf(deeper, "%s%s", prefix, last ? "    " : tree_ascii ? "|   " : "\342\224\202\302\240\302\240 ");
                tree_walk(full, deeper, depth + 1, tc);
                free(deeper);
            }
        } else
            tc->files++;
        free(full);
    }
    free(names);
}
/* tree [-a] [-d] [-L DEPTH] [--charset=ascii] [DIRECTORY...] */
int tree_main(int argc, char **argv)
{
    int i, any = 0;
    TreeCount tc;
    tc.dirs = tc.files = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-a"))
            tree_all = 1;
        else if (!strcmp(argv[i], "-d"))
            tree_dirs = 1;
        else if (!strcmp(argv[i], "-L") && i + 1 < argc)
            tree_max = atoi(argv[++i]);
        else if (!strncmp(argv[i], "--charset", 9))
            tree_ascii = 1, i += argv[i][9] ? 0 : 1;
        else if (argv[i][0] == '-' && argv[i][1])
            die("unknown option %s", argv[i]);
    }
    for (i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1])
            continue;
        if (!strcmp(argv[i - 1], "-L") || !strcmp(argv[i - 1], "--charset"))
            continue;
        puts(argv[i]);
        tree_walk(argv[i], "", 1, &tc);
        any = 1;
    }
    if (!any) {
        puts(".");
        tree_walk(".", "", 1, &tc);
    }
    if (tree_dirs)
        printf("\n%ld director%s\n", tc.dirs, tc.dirs == 1 ? "y" : "ies");
    else
        printf("\n%ld director%s, %ld file%s\n", tc.dirs, tc.dirs == 1 ? "y" : "ies", tc.files, tc.files == 1 ? "" : "s");
    return 0;
}

/* ================================================================ bytes */

static long long num_arg(const char *s)
{
    char *e;
    long long v = strtoll(s, &e, 0);
    if (e == s)
        die("%s: not a number", s);
    if (*e == 'k' || *e == 'K')
        v *= 1024;
    else if (*e == 'm' || *e == 'M')
        v *= 1024 * 1024;
    else if (*e == 'g' || *e == 'G')
        v *= 1024 * 1024 * 1024;
    else if (*e == 'b')
        v *= 512;
    return v;
}
static void skip_in(FILE *f, long long n)
{
    if (n > 0 && fseek(f, (long)n, SEEK_SET) != 0)
        while (n-- > 0 && getc(f) != EOF) {}
}

/* hexdump [-C] [-v] [-n LENGTH] [-s SKIP] [FILE...]: sixteen bytes a line, as 16-bit words or with -C as bytes and text;
   lines that repeat are a `*` unless -v */
int hexdump_main(int argc, char **argv)
{
    int i, canon = !strcmp(argv[0], "hd"), every = 0, nfiles = 0, k, n, star = 0, havelast = 0, st = 0;
    long long limit = -1, skip = 0, off = 0, done = 0;
    unsigned char b[16], last[16];
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1])
            files[nfiles++] = argv[i];
        else if (!strcmp(a, "-C"))
            canon = 1;
        else if (!strcmp(a, "-v"))
            every = 1;
        else if (!strncmp(a, "-n", 2))
            limit = num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strncmp(a, "-s", 2))
            skip = num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strcmp(a, "-x")) {
        } else
            die("unknown option %s (-C, -v, -n LENGTH, -s SKIP are here)", a);
    }
    if (!nfiles)
        files[nfiles++] = (char *)"-";
    off = 0;
    i = 0;
    {
        FILE *f = 0;
        for (;;) {
            for (n = 0; n < 16 && (limit < 0 || done < limit);) {
                int c;
                if (!f) {
                    if (i >= nfiles)
                        break;
                    f = strcmp(files[i], "-") ? fopen(files[i], "r") : stdin;
                    i++;
                    if (!f) {
                        warn("%s: %s", files[i - 1], strerror(errno));
                        st = 1;
                        continue;
                    }
                }
                if (skip > 0) { /* (what is passed over is counted through the files, and only what is there) */
                    if (getc(f) == EOF) {
                        if (f != stdin)
                            fclose(f);
                        f = 0;
                    } else
                        skip--, off++;
                    continue;
                }
                if ((c = getc(f)) == EOF) {
                    if (f != stdin)
                        fclose(f);
                    f = 0;
                    continue;
                }
                b[n++] = (unsigned char)c;
                done++;
            }
            if (!n)
                break;
            if (!every && havelast && n == 16 && !memcmp(b, last, 16)) {
                if (!star)
                    puts("*");
                star = 1;
                off += n;
                continue;
            }
            star = 0;
            if (canon) {
                printf("%08llx ", off);
                for (k = 0; k < 16; k++) {
                    if (k == 8)
                        putchar(' ');
                    if (k < n)
                        printf(" %02x", b[k]);
                    else
                        printf("   ");
                }
                printf("  |");
                for (k = 0; k < n; k++)
                    putchar(b[k] >= 32 && b[k] < 127 ? b[k] : '.');
                puts("|");
            } else {
                printf("%07llx", off);
                for (k = 0; k < 16; k += 2) {
                    if (k < n)
                        printf(" %04x", b[k] | (k + 1 < n ? b[k + 1] << 8 : 0));
                    else
                        printf("     ");
                }
                putchar('\n');
            }
            memcpy(last, b, 16);
            havelast = n == 16;
            off += n;
            if (n < 16)
                break;
        }
    }
    if (off || done)
        printf(canon ? "%08llx\n" : "%07llx\n", off);
    return st;
}

/* xxd [-p] [-r] [-u] [-i] [-c COLS] [-g GROUP] [-l LENGTH] [-s SKIP] [FILE [OUT]]: a hex dump with the text beside it, the
   plain digits (-p), a C array (-i), and back from either dump to the bytes (-r) */
int xxd_main(int argc, char **argv)
{
    int i, plain = 0, rev = 0, upper = 0, inc = 0, cols = 0, group = 2, nops = 0, c, k, n;
    long long limit = -1, skip = 0, off, done = 0;
    const char *ops[2];
    FILE *in = stdin, *out = stdout;
    unsigned char b[256];
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            if (nops < 2)
                ops[nops++] = a;
        } else if (!strcmp(a, "-p") || !strcmp(a, "-ps") || !strcmp(a, "-plain"))
            plain = 1;
        else if (!strcmp(a, "-r"))
            rev = 1;
        else if (!strcmp(a, "-u"))
            upper = 1;
        else if (!strcmp(a, "-i"))
            inc = 1;
        else if (!strncmp(a, "-c", 2))
            cols = (int)num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strncmp(a, "-g", 2))
            group = (int)num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strncmp(a, "-l", 2))
            limit = num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strncmp(a, "-s", 2))
            skip = num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strcmp(a, "-rp") || !strcmp(a, "-pr") || !strcmp(a, "-r -p"))
            rev = plain = 1;
        else
            die("unknown option %s (-p -r -u -i -c COLS -g GROUP -l LENGTH -s SKIP are here)", a);
    }
    if (nops > 0 && strcmp(ops[0], "-") && !(in = fopen(ops[0], "r"))) {
        warn("%s: %s", ops[0], strerror(errno));
        return 2;
    }
    if (nops > 1 && strcmp(ops[1], "-") && !(out = fopen(ops[1], rev ? "r+" : "w")) && !(out = fopen(ops[1], "w")))
        die("%s: %s", ops[1], strerror(errno));
    if (rev) {
        Buf line;
        memset(&line, 0, sizeof line);
        while (readline(in, &line)) {
            const char *p = line.s;
            int hi = -1, cnt = 0, v;
            if (!plain) {
                char *e;
                long long at = strtoll(p, &e, 16);
                if (e == p || *e != ':')
                    continue;
                p = e + 1;
                fseek(out, (long)at, SEEK_SET);
            }
            for (; *p; p++) {
                if (isxdigit((unsigned char)*p)) {
                    v = isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10;
                    if (hi < 0)
                        hi = v;
                    else {
                        putc(hi << 4 | v, out);
                        hi = -1;
                        cnt++;
                    }
                } else if (*p == ' ' && !plain) {
                    if (p[1] == ' ' || cnt >= (cols ? cols : 16)) /* two spaces: the text column begins */
                        break;
                } else if (!isspace((unsigned char)*p))
                    break;
            }
        }
        return fclose(out) ? 1 : 0;
    }
    if (!cols)
        cols = plain ? 30 : inc ? 12 : 16;
    if (cols > 256)
        cols = 256;
    skip_in(in, skip);
    off = skip;
    if (inc && nops > 0 && strcmp(ops[0], "-")) {
        fprintf(out, "unsigned char ");
        for (k = 0; ops[0][k]; k++)
            putc(isalnum((unsigned char)ops[0][k]) ? ops[0][k] : '_', out);
        fprintf(out, "[] = {\n");
    }
    for (;;) {
        for (n = 0; n < cols && (limit < 0 || done < limit) && (c = getc(in)) != EOF; n++, done++)
            b[n] = (unsigned char)c;
        if (!n)
            break;
        if (plain) {
            for (k = 0; k < n; k++)
                fprintf(out, upper ? "%02X" : "%02x", b[k]);
            putc('\n', out);
        } else if (inc) {
            fprintf(out, " ");
            int more = 0;
            if (n == cols && (limit < 0 || done < limit) && (c = getc(in)) != EOF) {
                ungetc(c, in);
                more = 1;
            }
            for (k = 0; k < n; k++)
                fprintf(out, upper ? " 0X%02X%s" : " 0x%02x%s", b[k], k + 1 < n || more ? "," : "");
            putc('\n', out);
        } else {
            int width = 0, full = cols * 2 + (group ? (cols - 1) / group : 0);
            fprintf(out, "%08llx: ", off);
            for (k = 0; k < n; k++) {
                if (group && k && k % group == 0)
                    putc(' ', out), width++;
                fprintf(out, upper ? "%02X" : "%02x", b[k]);
                width += 2;
            }
            fprintf(out, "%*s  ", full - width, "");
            for (k = 0; k < n; k++)
                putc(b[k] >= 32 && b[k] < 127 ? b[k] : '.', out);
            putc('\n', out);
        }
        off += n;
        if (n < cols)
            break;
    }
    if (inc && nops > 0 && strcmp(ops[0], "-")) {
        fprintf(out, "};\nunsigned int ");
        for (k = 0; ops[0][k]; k++)
            putc(isalnum((unsigned char)ops[0][k]) ? ops[0][k] : '_', out);
        fprintf(out, "_len = %lld;\n", done);
    }
    return 0;
}

/* strings [-a] [-n MIN] [-t o|d|x] [FILE...]: the runs of printable characters, four or more */
int strings_main(int argc, char **argv)
{
    int i, min = 4, radix = 0, nfiles = 0, st = 0;
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1])
            files[nfiles++] = argv[i];
        else if (!strncmp(a, "-n", 2))
            min = atoi(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "4");
        else if (!strncmp(a, "-t", 2))
            radix = (a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "x")[0];
        else if (!strncmp(a, "--bytes=", 8))
            min = atoi(a + 8);
        else if (!strncmp(a, "--radix=", 8))
            radix = a[8];
        else if (!strcmp(a, "-o"))
            radix = 'o';
        else if (isdigit((unsigned char)a[1]))
            min = atoi(a + 1);
        else if (strcmp(a, "-a") && strcmp(a, "--all") && strcmp(a, "-"))
            die("unknown option %s", a);
    }
    if (min < 1)
        min = 1;
    if (!nfiles)
        files[nfiles++] = (char *)"-";
    for (i = 0; i < nfiles; i++) {
        FILE *f = strcmp(files[i], "-") ? fopen(files[i], "r") : stdin;
        Buf run;
        long long off = 0, start = 0;
        int c;
        if (!f) {
            warn("%s: %s", files[i], strerror(errno));
            st = 1;
            continue;
        }
        memset(&run, 0, sizeof run);
        for (;; off++) {
            c = getc(f);
            if (c != EOF && ((c >= 32 && c < 127) || c == '\t')) {
                if (!run.n)
                    start = off;
                bputc(&run, c);
                continue;
            }
            if ((int)run.n >= min) {
                if (radix)
                    printf(radix == 'o' ? "%7llo " : radix == 'd' ? "%7lld " : "%7llx ", start);
                fwrite(run.s, 1, run.n, stdout);
                putchar('\n');
            }
            run.n = 0;
            if (c == EOF)
                break;
        }
        free(run.s);
        if (f != stdin)
            fclose(f);
    }
    return st;
}

static unsigned rd16(const unsigned char *p, int be) { return be ? (unsigned)p[0] << 8 | p[1] : (unsigned)p[1] << 8 | p[0]; }
static unsigned long rd32(const unsigned char *p, int be)
{
    return be ? (unsigned long)rd16(p, 1) << 16 | rd16(p + 2, 1) : (unsigned long)rd16(p + 2, 0) << 16 | rd16(p, 0);
}
/* what a file is, from its first bytes: into d (text) and m (a MIME type) */
static void file_kind(const char *path, int follow, char *d, size_t dn, const char **m)
{
    struct stat st;
    unsigned char b[4096];
    long n;
    int fd, i, nul = 0, hi = 0, ctl = 0, utf = 1, crlf = 0;
    *m = "application/octet-stream";
    if ((follow ? stat(path, &st) : lstat(path, &st)) < 0) {
        snprintf(d, dn, "cannot open (%s)", strerror(errno));
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        snprintf(d, dn, "directory");
        *m = "inode/directory";
        return;
    }
    if (S_ISLNK(st.st_mode)) {
        char t[1024];
        long k = readlink(path, t, sizeof t - 1);
        t[k > 0 ? k : 0] = 0;
        snprintf(d, dn, access(path, F_OK) == 0 ? "symbolic link to %s" : "broken symbolic link to %s", t);
        *m = "inode/symlink";
        return;
    }
    if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode) || S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
        snprintf(d, dn, S_ISFIFO(st.st_mode) ? "fifo (named pipe)" : S_ISSOCK(st.st_mode) ? "socket" : S_ISCHR(st.st_mode) ? "character special" : "block special");
        *m = "inode/special";
        return;
    }
    if ((fd = open(path, O_RDONLY)) < 0) {
        snprintf(d, dn, "cannot open (%s)", strerror(errno));
        return;
    }
    n = read(fd, b, sizeof b);
    if (n <= 0) {
        close(fd);
        snprintf(d, dn, n < 0 ? "cannot read" : "empty");
        *m = "inode/x-empty";
        return;
    }
    if (n < (long)sizeof b)
        memset(b + n, 0, sizeof b - (size_t)n);
    if (n >= 20 && !memcmp(b, "\177ELF", 4)) {
        int be = b[5] == 2, is64 = b[4] == 2;
        unsigned type = rd16(b + 16, be), mach = rd16(b + 18, be);
        const char *ms = mach == 62 ? "x86-64" : mach == 183 ? "ARM aarch64" : mach == 3 ? "Intel 80386" : mach == 40 ? "ARM" : mach == 243 ? "RISC-V" : "another machine";
        const char *ts = type == 1 ? "relocatable" : type == 2 ? "executable" : type == 3 ? "shared object" : type == 4 ? "core file" : "file";
        char link[64];
        link[0] = 0;
        if ((type == 2 || type == 3) && is64) {
            /* the program headers say whether a loader is asked for */
            unsigned long phoff = rd32(b + 32, be);
            unsigned phentsize = rd16(b + 54, be), phnum = rd16(b + 56, be), k;
            int interp = 0, dyn = 0;
            for (k = 0; k < phnum && phoff + (k + 1) * phentsize <= (unsigned long)n; k++) {
                unsigned long pt = rd32(b + phoff + k * phentsize, be);
                if (pt == 3)
                    interp = 1;
                if (pt == 2)
                    dyn = 1;
            }
            snprintf(link, sizeof link, ", %s", interp ? "dynamically linked" : dyn ? "static-pie linked" : "statically linked");
            if (type == 3 && interp)
                ts = "pie executable";
        }
        snprintf(d, dn, "ELF %s %s %s, %s%s", is64 ? "64-bit" : "32-bit", be ? "MSB" : "LSB", ts, ms, link);
        *m = type == 2 || (type == 3 && link[2] == 'd') ? "application/x-executable" : type == 3 ? "application/x-sharedlib" : "application/x-object";
    } else if (b[0] == '#' && b[1] == '!') {
        char interp[128];
        int k = 2, o = 0;
        while (b[k] == ' ')
            k++;
        while (k < n && b[k] != '\n' && o < (int)sizeof interp - 1)
            interp[o++] = (char)b[k++];
        interp[o] = 0;
        snprintf(d, dn, "%s script, ASCII text executable", interp);
        *m = "text/x-shellscript";
    } else if (b[0] == 0x1f && b[1] == 0x8b) {
        snprintf(d, dn, "gzip compressed data");
        *m = "application/gzip";
    } else if (!memcmp(b, "BZh", 3)) {
        snprintf(d, dn, "bzip2 compressed data");
        *m = "application/x-bzip2";
    } else if (!memcmp(b, "\3757zXZ\0", 6)) {
        snprintf(d, dn, "XZ compressed data");
        *m = "application/x-xz";
    } else if (!memcmp(b, "\050\265\057\375", 4)) {
        snprintf(d, dn, "Zstandard compressed data");
        *m = "application/zstd";
    } else if (!memcmp(b, "PK\003\004", 4) || !memcmp(b, "PK\005\006", 4)) {
        snprintf(d, dn, "Zip archive data");
        *m = "application/zip";
    } else if (n >= 262 && !memcmp(b + 257, "ustar", 5)) {
        snprintf(d, dn, "POSIX tar archive");
        *m = "application/x-tar";
    } else if (!memcmp(b, "!<arch>\n", 8)) {
        snprintf(d, dn, "current ar archive");
        *m = "application/x-archive";
    } else if (!memcmp(b, "\211PNG\r\n\032\n", 8)) {
        snprintf(d, dn, "PNG image data, %lu x %lu", rd32(b + 16, 1), rd32(b + 20, 1));
        *m = "image/png";
    } else if (b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff) {
        snprintf(d, dn, "JPEG image data");
        *m = "image/jpeg";
    } else if (!memcmp(b, "GIF8", 4)) {
        snprintf(d, dn, "GIF image data, %u x %u", rd16(b + 6, 0), rd16(b + 8, 0));
        *m = "image/gif";
    } else if (!memcmp(b, "%PDF-", 5)) {
        snprintf(d, dn, "PDF document, version %.3s", b + 5);
        *m = "application/pdf";
    } else if ((!memcmp(b, "II*\0", 4) || !memcmp(b, "MM\0*", 4))) {
        snprintf(d, dn, "TIFF image data, %s", b[0] == 'I' ? "little-endian" : "big-endian");
        *m = "image/tiff";
    } else if (!memcmp(b, "\223NUMPY", 6)) {
        snprintf(d, dn, "NumPy array, version %d.%d", b[6], b[7]);
    } else if (!memcmp(b, "\211HDF\r\n\032\n", 8)) {
        snprintf(d, dn, "Hierarchical Data Format (version 5) data");
        *m = "application/x-hdf5";
    } else if (!memcmp(b, "SQLite format 3", 15)) {
        snprintf(d, dn, "SQLite 3.x database");
        *m = "application/vnd.sqlite3";
    } else if (!memcmp(b, "RIFF", 4) && n >= 12) {
        snprintf(d, dn, "RIFF data, %.4s", b + 8);
    } else {
        for (i = 0; i < n; i++) {
            if (!b[i])
                nul = 1;
            else if (b[i] < 32 && b[i] != '\n' && b[i] != '\t' && b[i] != '\r' && b[i] != 27 && b[i] != '\f' && b[i] != '\b')
                ctl = 1;
            else if (b[i] >= 128)
                hi = 1;
            if (b[i] == '\r' && b[i + 1] == '\n')
                crlf = 1;
        }
        for (i = 0; i < n && utf;) {
            int len = b[i] < 128 ? 1 : b[i] >= 0xf0 && b[i] < 0xf8 ? 4 : b[i] >= 0xe0 ? 3 : b[i] >= 0xc2 && b[i] < 0xe0 ? 2 : 0, k;
            if (!len)
                utf = 0;
            for (k = 1; k < len && utf; k++)
                if (i + k < n && (b[i + k] & 0xc0) != 0x80)
                    utf = 0;
            i += len ? len : 1;
        }
        if (nul || ctl || (hi && !utf)) {
            snprintf(d, dn, "data");
        } else {
            const char *what = b[0] == '{' || b[0] == '[' ? "JSON text data" : !memcmp(b, "<?xml", 5) ? "XML document text" : !memcmp(b, "<!DOCTYPE html", 14) || !memcmp(b, "<html", 5) ? "HTML document text" : 0;
            if (what && b[0] != '<' && !strchr((char *)b, '"') && !strchr((char *)b, ']') && !strchr((char *)b, '}'))
                what = 0;
            snprintf(d, dn, "%s%s%s", what ? what : hi ? "Unicode text, UTF-8 text" : "ASCII text", what && hi ? ", UTF-8" : "", crlf ? ", with CRLF line terminators" : "");
            *m = what && b[0] != '<' ? "application/json" : "text/plain";
        }
    }
    close(fd);
}
/* file [-b] [-i] [-L] [-h] FILE...: what each file is, by its first bytes (the kinds one meets: programs, scripts, archives,
   compressed files, images, text) */
int file_main(int argc, char **argv)
{
    int i, brief = 0, mime = 0, follow = 0, any = 0, width = 0;
    char d[512];
    const char *m;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            if ((int)strlen(a) > width)
                width = (int)strlen(a);
            continue;
        }
        if (!strcmp(a, "-b") || !strcmp(a, "--brief"))
            brief = 1;
        else if (!strcmp(a, "-i") || !strcmp(a, "--mime") || !strcmp(a, "--mime-type"))
            mime = 1;
        else if (!strcmp(a, "-L") || !strcmp(a, "--dereference"))
            follow = 1;
        else if (!strcmp(a, "-bi") || !strcmp(a, "-ib"))
            brief = mime = 1;
        else if (!strcmp(a, "-bL") || !strcmp(a, "-Lb"))
            brief = follow = 1;
        else if (strcmp(a, "-h") && strcmp(a, "-s") && strcmp(a, "-k") && strcmp(a, "-z"))
            die("unknown option %s", a);
    }
    for (i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1])
            continue;
        any = 1;
        file_kind(argv[i], follow, d, sizeof d, &m);
        if (!brief)
            printf("%s:%*s", argv[i], width - (int)strlen(argv[i]) + 1, "");
        puts(mime ? m : d);
    }
    if (!any)
        die("usage: file [-b] [-i] [-L] FILE...");
    return 0;
}

/* base64 [-d] [-w COLS] [-i] [FILE] */
int base64_main(int argc, char **argv)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i, dec = 0, wrap = 76, ignore = 0, c, col = 0;
    const char *file = 0;
    FILE *f = stdin;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1])
            file = a;
        else if (!strcmp(a, "-d") || !strcmp(a, "-D") || !strcmp(a, "--decode"))
            dec = 1;
        else if (!strcmp(a, "-i") || !strcmp(a, "--ignore-garbage"))
            ignore = 1;
        else if (!strcmp(a, "-di") || !strcmp(a, "-id"))
            dec = ignore = 1;
        else if (!strncmp(a, "-w", 2))
            wrap = atoi(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "76");
        else if (!strncmp(a, "--wrap=", 7))
            wrap = atoi(a + 7);
        else
            die("unknown option %s", a);
    }
    if (file && strcmp(file, "-") && !(f = fopen(file, "r")))
        die("%s: %s", file, strerror(errno));
    if (dec) {
        unsigned long acc = 0;
        int bits = 0, pad = 0;
        while ((c = getc(f)) != EOF) {
            const char *p;
            if (c == '=') {
                pad = 1;
                continue;
            }
            if (c == '\n' || c == '\r')
                continue;
            if (c == '-')
                c = '+';
            else if (c == '_')
                c = '/';
            if (!(p = memchr(abc, c, 64)) || pad) {
                if (ignore && !pad)
                    continue;
                fflush(stdout);
                warn("invalid input");
                return 1;
            }
            acc = acc << 6 | (unsigned long)(p - abc);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                putchar((int)(acc >> bits & 0xff));
            }
        }
        return 0;
    }
    for (;;) {
        unsigned char b[3];
        size_t n = fread(b, 1, 3, f);
        char o[4];
        if (!n)
            break;
        if (n < 3)
            memset(b + n, 0, 3 - n);
        o[0] = abc[b[0] >> 2];
        o[1] = abc[(b[0] & 3) << 4 | b[1] >> 4];
        o[2] = n > 1 ? abc[(b[1] & 15) << 2 | b[2] >> 6] : '=';
        o[3] = n > 2 ? abc[b[2] & 63] : '=';
        for (i = 0; i < 4; i++) {
            putchar(o[i]);
            if (wrap > 0 && ++col == wrap) {
                putchar('\n');
                col = 0;
            }
        }
        if (n < 3)
            break;
    }
    if (wrap > 0 && col)
        putchar('\n');
    return 0;
}

/* cksum [FILE...]: POSIX's CRC, the length, the name */
int cksum_main(int argc, char **argv)
{
    static unsigned long tab[256];
    int i, k, st = 0;
    for (i = 0; i < 256; i++) {
        unsigned long c = (unsigned long)i << 24;
        for (k = 0; k < 8; k++)
            c = (c & 0x80000000ul ? c << 1 ^ 0x04c11db7ul : c << 1) & 0xfffffffful;
        tab[i] = c;
    }
    i = 1;
    do {
        const char *name = i < argc ? argv[i] : 0;
        FILE *f = name && strcmp(name, "-") ? fopen(name, "r") : stdin;
        unsigned long crc = 0;
        unsigned long long len = 0, l;
        unsigned char buf[65536];
        size_t n, j;
        if (!f) {
            warn("%s: %s", name, strerror(errno));
            st = 1;
            continue;
        }
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
            for (j = 0; j < n; j++)
                crc = (crc << 8 ^ tab[(crc >> 24 ^ buf[j]) & 0xff]) & 0xfffffffful;
            len += n;
        }
        for (l = len; l; l >>= 8)
            crc = (crc << 8 ^ tab[(crc >> 24 ^ l) & 0xff]) & 0xfffffffful;
        crc = ~crc & 0xfffffffful;
        if (name)
            printf("%lu %llu %s\n", crc, len, name);
        else
            printf("%lu %llu\n", crc, len);
        if (f != stdin)
            fclose(f);
    } while (++i < argc);
    return st;
}

/* ================================================================ lines */

int printenv_main(int argc, char **argv)
{
    int i, st = 0;
    char **e;
    if (argc < 2) {
        for (e = environ; *e; e++)
            puts(*e);
        return 0;
    }
    for (i = 1; i < argc; i++) {
        const char *v = argv[i][0] == '-' ? 0 : getenv(argv[i]);
        if (argv[i][0] == '-')
            continue;
        if (v)
            puts(v);
        else
            st = 1;
    }
    return st;
}

int yes_main(int argc, char **argv)
{
    Buf b;
    int i;
    size_t n;
    char *block;
    memset(&b, 0, sizeof b);
    for (i = 1; i < argc; i++) {
        if (i > 1)
            bputc(&b, ' ');
        bputs(&b, argv[i]);
    }
    if (argc < 2)
        bputc(&b, 'y');
    bputc(&b, '\n');
    /* many lines at a time */
    block = xmalloc(b.n * (65536 / b.n + 1));
    for (n = 0; n + b.n <= 65536 || !n; n += b.n)
        memcpy(block + n, b.s, b.n);
    signal(SIGPIPE, SIG_DFL);
    for (;;)
        if (write(1, block, n) <= 0)
            return 1;
}

/* tac [FILE...]: the lines, the last first */
int tac_main(int argc, char **argv)
{
    int i = 1, st = 0;
    do {
        const char *name = i < argc ? argv[i] : "-";
        size_t n, e, s;
        char *t = strcmp(name, "-") ? readfile(name, &n) : readall(0, &n);
        if (!t) {
            warn("%s: %s", name, strerror(errno));
            st = 1;
            continue;
        }
        for (e = n; e > 0; e = s) {
            for (s = e - 1; s > 0 && t[s - 1] != '\n'; s--) {}
            fwrite(t + s, 1, e - s, stdout); /* (a last line without its end stays so, as tac has it) */
        }
        free(t);
    } while (++i < argc);
    return st;
}

/* nl [-b a|t] [-w WIDTH] [-s SEP] [-v FIRST] [-i STEP] [-n ln|rn|rz] [FILE...] */
int nl_main(int argc, char **argv)
{
    int i, all = 0, width = 6, fmt = 'r', zero = 0, nfiles = 0, st = 0;
    long no = 1, step = 1;
    const char *sep = "\t";
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files);
    Buf line;
    memset(&line, 0, sizeof line);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v;
        if (a[0] != '-' || !a[1]) {
            files[nfiles++] = argv[i];
            continue;
        }
        if (!strchr("bwsvin", a[1]))
            die("unknown option %s", a);
        v = a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "";
        switch (a[1]) {
        case 'b': all = v[0] == 'a'; break;
        case 'w': width = atoi(v); break;
        case 's': sep = v; break;
        case 'v': no = atol(v); break;
        case 'i': step = atol(v); break;
        default: fmt = v[0] == 'l' ? 'l' : 'r', zero = !strcmp(v, "rz"); break;
        }
    }
    if (!nfiles)
        files[nfiles++] = (char *)"-";
    for (i = 0; i < nfiles; i++) {
        FILE *f = strcmp(files[i], "-") ? fopen(files[i], "r") : stdin;
        if (!f) {
            warn("%s: %s", files[i], strerror(errno));
            st = 1;
            continue;
        }
        while (readline(f, &line)) {
            if (!line.n && !all)
                printf("%*s%s\n", width + (int)strlen(sep), "", "");
            else {
                printf(fmt == 'l' ? "%-*ld%s%s\n" : zero ? "%0*ld%s%s\n" : "%*ld%s%s\n", width, no, sep, line.s);
                no += step;
            }
        }
        if (f != stdin)
            fclose(f);
    }
    return st;
}

/* paste [-s] [-d DELIMITERS] FILE...: the lines of the files side by side (- is standard input, as often as it is named) */
int paste_main(int argc, char **argv)
{
    int i, serial = 0, nfiles = 0, k, alive, ndel;
    const char *delims = "\t";
    char dl[64];
    FILE **fs = xmalloc((size_t)(argc + 1) * sizeof *fs);
    const char **names = xmalloc((size_t)(argc + 1) * sizeof *names);
    int st = 0;
    Buf line;
    memset(&line, 0, sizeof line);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == 's' && !a[2])
            serial = 1;
        else if (a[0] == '-' && a[1] == 'd')
            delims = a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "\t";
        else if (!strncmp(a, "--delimiters=", 13))
            delims = a + 13;
        else if (!strcmp(a, "--serial"))
            serial = 1;
        else if (a[0] == '-' && a[1])
            die("unknown option %s", a);
        else
            names[nfiles++] = a;
    }
    if (!nfiles)
        names[nfiles++] = "-";
    for (i = 0; i < nfiles && !serial; i++)
        if (!(fs[i] = strcmp(names[i], "-") ? fopen(names[i], "r") : stdin))
            die("%s: %s", names[i], strerror(errno));
    for (ndel = 0, k = 0; delims[k] && ndel < 63; k++) {
        if (delims[k] == '\\' && delims[k + 1]) {
            k++;
            dl[ndel++] = delims[k] == 'n' ? '\n' : delims[k] == 't' ? '\t' : delims[k] == '0' ? 0 : delims[k];
        } else
            dl[ndel++] = delims[k];
    }
    if (!ndel)
        dl[ndel++] = 0;
    if (serial) {
        for (i = 0; i < nfiles; i++) {
            if (!(fs[i] = strcmp(names[i], "-") ? fopen(names[i], "r") : stdin)) {
                warn("%s: %s", names[i], strerror(errno));
                st = 1;
                continue;
            }
            for (k = 0; readline(fs[i], &line); k++) {
                if (k && dl[(k - 1) % ndel])
                    putchar(dl[(k - 1) % ndel]);
                fputs(line.s, stdout);
            }
            putchar('\n');
        }
        return st;
    }
    for (;;) {
        Buf out;
        memset(&out, 0, sizeof out);
        for (alive = 0, i = 0; i < nfiles; i++) {
            if (i && dl[(i - 1) % ndel])
                bputc(&out, dl[(i - 1) % ndel]);
            if (fs[i] && readline(fs[i], &line)) {
                bputs(&out, line.s);
                alive = 1;
            } else
                fs[i] = 0;
        }
        if (!alive)
            break;
        fwrite(out.s, 1, out.n, stdout);
        putchar('\n');
        free(out.s);
    }
    return 0;
}

/* split [-l LINES | -b BYTES[K|M|G] | -n CHUNKS] [-d] [-a LENGTH] [--additional-suffix=S] [FILE [PREFIX]]: the file in pieces
   named PREFIXaa, PREFIXab, ... (-d: 00, 01, ...) */
int split_main(int argc, char **argv)
{
    int i, digits = 0, slen = 2, nops = 0, fd = 0, out = -1;
    long long lines = 1000, bytes = 0, chunks = 0, piece = 0, in_piece = 0, limit;
    const char *ops[2], *suffix = "";
    char *buf = xmalloc(65536);
    long r;
    ops[0] = "-", ops[1] = "x";
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            if (nops < 2)
                ops[nops++] = a;
        } else if (!strncmp(a, "-l", 2))
            lines = num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : ""), bytes = 0;
        else if (!strncmp(a, "-b", 2) || !strncmp(a, "-C", 2))
            bytes = num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strncmp(a, "-n", 2))
            chunks = num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strncmp(a, "-a", 2))
            slen = (int)num_arg(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "");
        else if (!strcmp(a, "-d") || !strcmp(a, "--numeric-suffixes"))
            digits = 1;
        else if (!strncmp(a, "--additional-suffix=", 20))
            suffix = a + 20;
        else if (!strncmp(a, "--lines=", 8))
            lines = num_arg(a + 8), bytes = 0;
        else if (!strncmp(a, "--bytes=", 8))
            bytes = num_arg(a + 8);
        else if (!strncmp(a, "--number=", 9))
            chunks = num_arg(a + 9);
        else
            die("unknown option %s", a);
    }
    if (strcmp(ops[0], "-") && (fd = open(ops[0], O_RDONLY)) < 0)
        die("%s: %s", ops[0], strerror(errno));
    if (chunks > 0) {
        struct stat st;
        if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
            die("-n needs a file whose size is known");
        bytes = (st.st_size + chunks - 1) / chunks;
        if (bytes < 1)
            bytes = 1;
    }
    limit = bytes ? bytes : lines;
    if (limit < 1)
        die("the size of a piece must be at least 1");
    while ((r = read(fd, buf, 65536)) > 0 || (r < 0 && errno == EINTR)) {
        long at = 0;
        while (at < r) {
            long take;
            if (out < 0) {
                char name[4096], sfx[32];
                long long v = piece++;
                int k;
                for (k = slen - 1; k >= 0; k--) {
                    sfx[k] = (char)(digits ? '0' + v % 10 : 'a' + v % 26);
                    v /= digits ? 10 : 26;
                }
                sfx[slen] = 0;
                if (v)
                    die("more pieces than the suffix has room for (-a)");
                snprintf(name, sizeof name, "%s%s%s", ops[1], sfx, suffix);
                if ((out = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0666)) < 0)
                    die("%s: %s", name, strerror(errno));
                in_piece = 0;
            }
            if (bytes) {
                take = r - at;
                if (take > limit - in_piece)
                    take = (long)(limit - in_piece);
                in_piece += take;
            } else {
                for (take = 0; at + take < r && in_piece < limit; take++)
                    if (buf[at + take] == '\n')
                        in_piece++;
            }
            if (write(out, buf + at, (size_t)take) != take)
                die("write: %s", strerror(errno));
            at += take;
            if (in_piece >= limit) {
                close(out);
                out = -1;
            }
        }
    }
    return 0;
}

static int disp_width(const char *s)
{
    int w = 0;
    for (; *s; s++)
        if (((unsigned char)*s & 0xc0) != 0x80)
            w++;
    return w;
}
/* column [-t] [-s SEPARATORS] [-o OUT] [-c WIDTH] [FILE...]: with -t a table (the columns of each line under one another);
   without, the lines themselves in columns down the screen */
int column_main(int argc, char **argv)
{
    int i, table = 0, width = 80, nfiles = 0;
    const char *seps = " \t", *osep = "  ";
    char **files = xmalloc((size_t)(argc + 1) * sizeof *files), **lines = 0;
    size_t nl = 0, cap = 0, k;
    Buf line;
    struct winsize w;
    memset(&line, 0, sizeof line);
    if (ioctl(1, TIOCGWINSZ, &w) == 0 && w.ws_col)
        width = w.ws_col;
    else if (getenv("COLUMNS"))
        width = atoi(getenv("COLUMNS"));
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1])
            files[nfiles++] = argv[i];
        else if (!strcmp(a, "-t") || !strcmp(a, "--table"))
            table = 1;
        else if (!strncmp(a, "-s", 2))
            seps = a[2] ? a + 2 : i + 1 < argc ? argv[++i] : seps;
        else if (!strncmp(a, "-o", 2))
            osep = a[2] ? a + 2 : i + 1 < argc ? argv[++i] : osep;
        else if (!strncmp(a, "-c", 2))
            width = atoi(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "80");
        else if (!strcmp(a, "-x") || !strcmp(a, "-n")) {
        } else
            die("unknown option %s", a);
    }
    if (!nfiles)
        files[nfiles++] = (char *)"-";
    for (i = 0; i < nfiles; i++) {
        FILE *f = strcmp(files[i], "-") ? fopen(files[i], "r") : stdin;
        if (!f)
            die("%s: %s", files[i], strerror(errno));
        while (readline(f, &line)) {
            if (!line.n || !line.s[strspn(line.s, " \t")])
                continue;
            if (nl == cap)
                lines = xrealloc(lines, (cap = cap ? cap * 2 : 256) * sizeof *lines);
            lines[nl++] = xstrdup(line.s);
        }
        if (f != stdin)
            fclose(f);
    }
    if (table) {
        int *wd = 0, ncol = 0, c;
        int blank = !strcmp(seps, " \t");
        char ***cells = xmalloc((nl + 1) * sizeof *cells);
        int *counts = xmalloc((nl + 1) * sizeof *counts);
        for (k = 0; k < nl; k++) {
            char *p = lines[k];
            int n = 0, ccap = 0;
            cells[k] = 0;
            for (;;) {
                char *e;
                if (blank)
                    p += strspn(p, seps);
                if (blank && !*p)
                    break;
                e = p + strcspn(p, seps);
                if (n == ccap)
                    cells[k] = xrealloc(cells[k], (size_t)(ccap = ccap ? ccap * 2 : 8) * sizeof **cells);
                cells[k][n++] = p;
                if (!*e)
                    break;
                *e = 0;
                p = e + 1;
            }
            counts[k] = n;
            if (n > ncol) {
                wd = xrealloc(wd, (size_t)n * sizeof *wd);
                while (ncol < n)
                    wd[ncol++] = 0;
            }
            for (c = 0; c < n; c++)
                if (disp_width(cells[k][c]) > wd[c])
                    wd[c] = disp_width(cells[k][c]);
        }
        for (k = 0; k < nl; k++) {
            for (c = 0; c < ncol; c++) { /* (a line with fewer cells has empty ones, as column has it) */
                const char *cell = c < counts[k] ? cells[k][c] : "";
                fputs(cell, stdout);
                if (c + 1 < ncol)
                    printf("%*s%s", wd[c] - disp_width(cell), "", osep);
            }
            putchar('\n');
        }
        return 0;
    }
    {
        int maxw = 0, ncol, nrow, r, c;
        for (k = 0; k < nl; k++)
            if (disp_width(lines[k]) > maxw)
                maxw = disp_width(lines[k]);
        maxw = (maxw + 8) / 8 * 8;
        ncol = width / maxw;
        if (ncol < 1)
            ncol = 1;
        nrow = (int)((nl + (size_t)ncol - 1) / (size_t)ncol);
        for (r = 0; r < nrow; r++) {
            for (c = 0; c < ncol; c++) {
                size_t at = (size_t)c * (size_t)nrow + (size_t)r;
                if (at >= nl)
                    break;
                fputs(lines[at], stdout);
                if ((size_t)(c + 1) * (size_t)nrow + (size_t)r < nl) {
                    int pad = maxw - disp_width(lines[at]);
                    for (; pad > 0; pad -= 8 - (maxw - pad) % 8)
                        putchar('\t');
                }
            }
            putchar('\n');
        }
    }
    return 0;
}

/* ================================================================ other programs under these names */

/* wget [-q] [-O FILE] [-P DIR] [-c] [--no-check-certificate] [--header=H] [-U AGENT] [-T SECONDS] [-t TRIES] URL...:
   curl does it (this system's HTTP client); these are wget's most used options said in curl's words */
int wget_main(int argc, char **argv)
{
    char **av = xmalloc((size_t)(argc * 3 + 16) * sizeof *av), **urls = xmalloc((size_t)(argc + 1) * sizeof *urls);
    const char *out = 0, *dir = 0;
    int n = 0, i, quiet = 0, nurls = 0, st = 0, cont = 0, insecure = 0, base;
    av[n++] = (char *)"curl";
    av[n++] = (char *)"-fL";
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1])
            urls[nurls++] = argv[i];
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet") || !strcmp(a, "-nv") || !strcmp(a, "--no-verbose"))
            quiet = 1;
        else if (!strcmp(a, "-O") && i + 1 < argc)
            out = argv[++i];
        else if (!strncmp(a, "-O", 2) && a[2])
            out = a + 2;
        else if (!strncmp(a, "--output-document=", 18))
            out = a + 18;
        else if (!strcmp(a, "-qO-") || !strcmp(a, "-qO")) {
            quiet = 1;
            out = a[3] ? "-" : i + 1 < argc ? argv[++i] : "-";
        } else if (!strcmp(a, "-P") && i + 1 < argc)
            dir = argv[++i];
        else if (!strncmp(a, "--directory-prefix=", 19))
            dir = a + 19;
        else if (!strcmp(a, "-c") || !strcmp(a, "--continue"))
            cont = 1;
        else if (!strcmp(a, "--no-check-certificate"))
            insecure = 1;
        else if (!strncmp(a, "--header=", 9)) {
            av[n++] = (char *)"-H";
            av[n++] = (char *)a + 9;
        } else if (!strcmp(a, "--header") && i + 1 < argc) {
            av[n++] = (char *)"-H";
            av[n++] = argv[++i];
        } else if ((!strcmp(a, "-U") || !strcmp(a, "--user-agent")) && i + 1 < argc) {
            av[n++] = (char *)"-A";
            av[n++] = argv[++i];
        } else if (!strncmp(a, "--user-agent=", 13)) {
            av[n++] = (char *)"-A";
            av[n++] = (char *)a + 13;
        } else if ((!strcmp(a, "-T") || !strcmp(a, "--timeout")) && i + 1 < argc) {
            av[n++] = (char *)"--connect-timeout";
            av[n++] = argv[++i];
        } else if (!strncmp(a, "--timeout=", 10)) {
            av[n++] = (char *)"--connect-timeout";
            av[n++] = (char *)a + 10;
        } else if ((!strcmp(a, "-t") || !strcmp(a, "--tries")) && i + 1 < argc) {
            av[n++] = (char *)"--retry";
            av[n++] = argv[++i];
        } else if (!strncmp(a, "--tries=", 8)) {
            av[n++] = (char *)"--retry";
            av[n++] = (char *)a + 8;
        } else if (!strncmp(a, "--user=", 7) || !strncmp(a, "--password=", 11) || !strcmp(a, "-r") || !strcmp(a, "--recursive") ||
                   !strcmp(a, "-m") || !strcmp(a, "--mirror"))
            die("%s: this wget is curl under wget's most used options, and that one is not among them (curl has -u USER:PASSWORD; it does "
                "not follow the links of pages)", a);
        else if (strcmp(a, "--show-progress") && strcmp(a, "--progress=bar") && strcmp(a, "-N") && strcmp(a, "-4") && strcmp(a, "-nc") &&
                 strcmp(a, "--no-clobber") && strcmp(a, "-v"))
            die("unknown option %s (this wget is curl under wget's most used options: -q -O FILE -P DIR -c --header= -U -T -t "
                "--no-check-certificate)", a);
    }
    if (!nurls)
        die("usage: wget [-q] [-O FILE] [-P DIR] [-c] URL...");
    av[n++] = (char *)(quiet ? "-sS" : "-#");
    if (cont) {
        av[n++] = (char *)"-C";
        av[n++] = (char *)"-";
    }
    if (insecure)
        av[n++] = (char *)"-k";
    if (dir) {
        av[n++] = (char *)"--create-dirs";
        av[n++] = (char *)"--output-dir";
        av[n++] = (char *)dir;
    }
    base = n;
    for (i = 0; i < nurls; i++) {
        n = base;
        if (out) {
            av[n++] = (char *)"-o";
            av[n++] = (char *)out;
        } else {
            /* the name the address ends in; index.html when it ends in none */
            const char *u = urls[i], *path = strstr(u, "://") ? strchr(strstr(u, "://") + 3, '/') : strchr(u, '/'), *last;
            size_t ln;
            last = path && strrchr(path, '/') ? strrchr(path, '/') + 1 : "";
            ln = strcspn(last, "?#");
            if (!ln) {
                av[n++] = (char *)"-o";
                av[n++] = (char *)"index.html";
            } else if (last[ln]) {
                av[n++] = (char *)"-o";
                av[n++] = xstrndup(last, ln);
            } else
                av[n++] = (char *)"-O";
        }
        av[n++] = urls[i];
        av[n] = 0;
        st |= box_spawn(av);
        if (st == 127) {
            warn("curl is not on this system's PATH: this wget is curl under wget's options");
            return 127;
        }
    }
    return st;
}

int rsync_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    fflush(stdout);
    fprintf(stderr, "rsync is not in this system. msync is: it copies trees between two machines that both have msync, with rsync's "
                    "everyday options\n(msync -a [-z] [-P] [--delete] [--exclude=PATTERN] SRC... [USER@]HOST:DEST, or the other way), but it "
                    "speaks a protocol of its own, not rsync's:\na machine that has only rsync cannot be its other side. scp and tar | ssh "
                    "work with any machine.\n");
    return 127;
}
