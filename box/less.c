/* less [OPTIONS] [FILE...]: a pager. The input (files, or standard input when it is not a terminal) is read as far
   as the screen needs and kept in memory; the keys come from /dev/tty. When standard output is not a terminal the
   input is copied through.
     -F   leave at once when the whole input fits on one screen (it is then just printed)
     -R   colour sequences (ESC [ ... m) and hyperlinks (OSC 8) go to the terminal as they are; other control
          characters show as ^X, as they all do without -R
     -X   no alternate screen: what was shown stays on the terminal afterwards
     -S   long lines are cut at the right edge (the left and right arrows move sideways) instead of folded
     -N   line numbers        -i  searches ignore case unless the pattern has a capital; -I: always
     +G   start at the end;  +N at line N;  +/PATTERN at the first match
   Options are also taken from the environment's LESS (as git sets it: FRX). Other options of less are accepted
   and do nothing. Keys:
     q Q ZZ :q        leave                      Space f ^F PageDown / b ^B PageUp    a screen forward / back
     j e Enter Down / k y Up    a line           d ^D / u ^U   half a screen          (a count before them: lines)
     g < Home         the first line (Ng: line N)    G > End   the last line
     /PATTERN ?PATTERN n N   search forward, backward, again, again the other way (extended regular expressions;
                      what matched is shown reversed)
     Left Right       sideways (-S)              -S -N -i -R   switch that option      = ^G   where this is
     F                wait for more of the input (a log that grows); ^C stops that, and any long read
     :n :p            the next file, the one before          r ^L   draw again         ^Z   stop (fg comes back)
   A file is read as far as was looked at: G on a file of gigabytes reads it all into memory. */
#include "box.h"
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>

static char *text;              /* what has been read of the input */
static size_t tn, tcap;
static size_t *lo;              /* where each line starts */
static int nl, lcap;
static size_t scanned;          /* how far the lines are found */
static int pend = 1;            /* the next byte starts a line */
static int infd = -1, ateof, intr;
static int tty = -1, rawon, alt;
static struct termios orig;
static int rows = 24, cols = 80;
static int oF, oR, oX, oS, oN, oI;
static int top, toprow, hshift, atend, lastline;
static regex_t hre;
static int have_re, hit = -1, sdir = 1;
static char pattern[512];
static size_t *hs, *he;         /* what the pattern matched in the line being drawn */
static int nh, hcap;
static char msg[512];
static char **files;
static int nfiles, cur;
static volatile int resized;

/* ---- the terminal */
static void raw_off(void)
{
    if (rawon) {
        tcsetattr(tty, TCSADRAIN, &orig);
        rawon = 0;
        if (alt) {
            if (write(1, "\033[?1049l", 8) < 0) {}
        } else {
            char b[40];
            int n = snprintf(b, sizeof b, "\033[%d;1H\033[K", rows);
            if (write(1, b, (size_t)n) < 0) {}
        }
    }
}
static void raw_on(void)
{
    struct termios t = orig;
    t.c_iflag &= ~(unsigned)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_oflag &= ~(unsigned)OPOST;
    t.c_cflag |= CS8;
    t.c_lflag &= ~(unsigned)(ECHO | ICANON | IEXTEN | ISIG);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(tty, TCSADRAIN, &t);
    rawon = 1;
    if (alt) {
        if (write(1, "\033[?1049h", 8) < 0) {}
    }
}
static void on_signal(int sig)
{
    raw_off();
    _exit(128 + sig);
}
static void on_winch(int sig)
{
    (void)sig;
    resized = 1;
}
static void size_get(void)
{
    struct winsize w;
    if (ioctl(1, TIOCGWINSZ, &w) == 0 && w.ws_row > 1 && w.ws_col > 1)
        rows = w.ws_row, cols = w.ws_col;
}

enum { K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_RESIZE };
static int rd1(int ms)
{
    unsigned char c;
    struct pollfd p;
    int r;
    p.fd = tty, p.events = POLLIN, p.revents = 0;
    r = poll(&p, 1, ms);
    if (r < 0 && errno == EINTR)
        return -3;
    if (r <= 0)
        return -1;
    if (read(tty, &c, 1) != 1)
        return -2;
    return c;
}
static int key(void)
{
    int c, d, e;
    for (;;) {
        if (resized) {
            resized = 0;
            return K_RESIZE;
        }
        c = rd1(-1);
        if (c == -2)
            exit(1); /* the terminal went away */
        if (c >= 0)
            break;
    }
    if (c != 27)
        return c;
    if ((d = rd1(50)) < 0)
        return 27;
    if (d != '[' && d != 'O')
        return 27;
    if ((e = rd1(50)) < 0)
        return 27;
    switch (e) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    }
    if (e >= '0' && e <= '9') {
        int f = rd1(50);
        while (f >= 0 && f != '~' && !(f >= 'A' && f <= 'Z'))
            f = rd1(50);
        switch (e) {
        case '1': case '7': return K_HOME;
        case '4': case '8': return K_END;
        case '5': return K_PGUP;
        case '6': return K_PGDN;
        }
    }
    return 27;
}

/* ---- the input */
static void find_lines(void)
{
    for (; scanned < tn; scanned++) {
        if (pend) {
            if (nl + 1 >= lcap) {
                lcap = lcap ? lcap * 2 : 1024;
                lo = xrealloc(lo, (size_t)lcap * sizeof *lo);
            }
            lo[nl++] = scanned;
            pend = 0;
        }
        if (text[scanned] == '\n')
            pend = 1;
        else {
            /* (the rest of a line at once) */
            char *e = memchr(text + scanned, '\n', tn - scanned);
            scanned = e ? (size_t)(e - text) - 1 : tn - 1;
        }
    }
}
/* more of the input: 1, 0 at its end, -1 when a key stopped the wait */
static int fill(void)
{
    long n;
    if (ateof)
        return 0;
    if (rawon) {
        for (;;) {
            struct pollfd p[2];
            p[0].fd = infd, p[0].events = POLLIN, p[0].revents = 0;
            p[1].fd = tty, p[1].events = POLLIN, p[1].revents = 0;
            if (poll(p, 2, -1) < 0)
                continue;
            if (p[1].revents & POLLIN) {
                unsigned char c;
                if (read(tty, &c, 1) == 1 && (c == 3 || c == 'q')) {
                    intr = 1;
                    return -1;
                }
                continue;
            }
            if (p[0].revents)
                break;
        }
    }
    if (tn + 65536 > tcap) {
        tcap = tcap ? tcap * 2 : 1 << 18;
        text = xrealloc(text, tcap);
    }
    do
        n = read(infd, text + tn, 65536);
    while (n < 0 && errno == EINTR);
    if (n <= 0) {
        ateof = 1;
        return 0;
    }
    tn += (size_t)n;
    find_lines();
    return 1;
}
/* line i is there whole, or the input has ended (or the wait was stopped) */
static void need(int i)
{
    while (!ateof && (nl <= i || (nl == i + 1 && !pend)))
        if (fill() < 0)
            break;
}
static size_t line_end(int i)
{
    return i + 1 < nl ? lo[i + 1] - 1 : pend ? tn - 1 : tn;
}

static int open_input(int k)
{
    int fd = 0;
    if (strcmp(files[k], "-") && (fd = open(files[k], O_RDONLY)) < 0) {
        snprintf(msg, sizeof msg, "%s: %s", files[k], strerror(errno));
        return -1;
    }
    if (infd > 0)
        close(infd);
    infd = fd;
    cur = k;
    tn = scanned = 0;
    nl = 0;
    pend = 1;
    ateof = 0;
    top = toprow = hshift = 0;
    hit = -1;
    return 0;
}

/* ---- a line on the screen */
static int wide(unsigned long c)
{
    if (c >= 0x300 && c < 0x370)
        return 0;
    return (c >= 0x1100 && c < 0x1160) || (c >= 0x2e80 && c < 0xa4d0) || (c >= 0xac00 && c < 0xd7a4) || (c >= 0xf900 && c < 0xfb00) ||
                   (c >= 0xfe30 && c < 0xfe70) || (c >= 0xff00 && c < 0xff61) || (c >= 0xffe0 && c < 0xffe7) || (c >= 0x1f300 && c < 0x1fb00) ||
                   (c >= 0x20000 && c < 0x40000)
               ? 2
               : 1;
}
/* a sequence that -R hands to the terminal and that takes no room: its end, or 0 */
static size_t passed(size_t p, size_t e)
{
    size_t q;
    if (!oR || text[p] != 27 || p + 1 >= e)
        return 0;
    if (text[p + 1] == '[') {
        for (q = p + 2; q < e && !((unsigned char)text[q] >= 0x40 && (unsigned char)text[q] <= 0x7e); q++) {}
        return q < e && text[q] == 'm' ? q + 1 : 0;
    }
    if (text[p + 1] == ']') {
        for (q = p + 2; q < e; q++) {
            if (text[q] == 7)
                return q + 1;
            if (text[q] == 27 && q + 1 < e && text[q + 1] == '\\')
                return q + 2;
        }
    }
    return 0;
}
/* The rows line i takes; row `want` of it goes to out (with -S: the one row, from column hshift). When out is
   given the count is right only as far as "there is more after row want". */
static int walk(int i, int want, Buf *out)
{
    size_t p = lo[i], e = line_end(i), q;
    int W = cols - (oN ? 8 : 0), row = 0, col = 0, started = 0, dirty = 0, inhl = 0, k = 0;
    Buf sgr;
    memset(&sgr, 0, sizeof sgr);
    if (W < 4)
        W = 4;
    while (p < e) {
        unsigned char c = (unsigned char)text[p];
        char g[16];
        int gn = 0, w = 1, len = 1, vis, hl;
        if ((q = passed(p, e)) != 0) {
            if (text[p + 1] == '[') {
                if (q == p + 3 || (q == p + 4 && text[p + 2] == '0'))
                    sgr.n = 0;
                else
                    bput(&sgr, text + p, q - p);
            }
            if (out && started && (oS || row == want)) {
                bput(out, text + p, q - p);
                dirty = 1;
                inhl = 0;
            }
            p = q;
            continue;
        }
        if (!oS && col >= W)
            row++, col = 0;
        if (c == '\t') {
            w = 8 - col % 8;
            if (!oS && col + w > W)
                w = W - col;
            memset(g, ' ', (size_t)w);
            gn = w;
        } else if (c < 32 || c == 127) {
            g[0] = '^', g[1] = (char)(c == 127 ? '?' : c + 64);
            gn = w = 2;
        } else if (c < 128) {
            g[0] = (char)c;
            gn = 1;
        } else {
            int n = c >= 0xf0 && c < 0xf8 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 && c < 0xe0 ? 2 : 0, j;
            unsigned long cp = c & (0xffu >> (n + 1));
            for (j = 1; j < n && p + (size_t)j < e && ((unsigned char)text[p + (size_t)j] & 0xc0) == 0x80; j++)
                cp = cp << 6 | ((unsigned char)text[p + (size_t)j] & 0x3f);
            if (n && j == n) {
                memcpy(g, text + p, (size_t)n);
                gn = len = n;
                w = wide(cp);
            } else {
                gn = w = snprintf(g, sizeof g, "<%02X>", c);
            }
        }
        while (k < nh && he[k] <= p)
            k++;
        hl = k < nh && hs[k] <= p;
        if (!oS) {
            if (col + w > W && col > 0)
                row++, col = 0;
            vis = row == want;
            if (out && row > want)
                break;
        } else {
            vis = col >= hshift && col + w <= hshift + W;
            if (out && col >= hshift + W)
                break;
        }
        if (out && vis) {
            if (!started) {
                started = 1;
                if (sgr.n) {
                    bput(out, sgr.s, sgr.n);
                    dirty = 1;
                }
            }
            if (hl != inhl) {
                bputs(out, hl ? "\033[7m" : "\033[27m");
                inhl = hl;
                dirty = 1;
            }
            bput(out, g, (size_t)gn);
        }
        col += w;
        p += (size_t)len;
    }
    if (out && dirty)
        bputs(out, "\033[m");
    free(sgr.s);
    return row + 1;
}
static int rows_of(int i)
{
    return oS ? 1 : walk(i, -1, 0);
}

/* ---- searching */
/* does the pattern match line i; with `places`, where (hs, he) */
static int matches(int i, int places)
{
    static Buf s;
    static size_t *map;
    static size_t mapcap;
    size_t p = lo[i], e = line_end(i), q, at = 0;
    regmatch_t m;
    int found = 0;
    s.n = 0;
    if (e - p + 2 > mapcap) {
        mapcap = (e - p + 2) * 2;
        map = xrealloc(map, mapcap * sizeof *map);
    }
    while (p < e) {
        if ((q = passed(p, e)) != 0) {
            p = q;
            continue;
        }
        map[s.n] = p;
        bputc(&s, text[p] ? text[p] : ' ');
        p++;
    }
    map[s.n] = e;
    bstr(&s);
    nh = 0;
    while (at <= s.n && regexec(&hre, s.s + at, 1, &m, at ? REG_NOTBOL : 0) == 0) {
        if (m.rm_eo == m.rm_so) {
            if (m.rm_so == 0 && at == 0 && !places)
                return 1;
            at += (size_t)m.rm_so + 1;
            found = 1;
            continue;
        }
        found = 1;
        if (!places)
            return 1;
        if (nh >= hcap) {
            hcap = hcap ? hcap * 2 : 16;
            hs = xrealloc(hs, (size_t)hcap * sizeof *hs);
            he = xrealloc(he, (size_t)hcap * sizeof *he);
        }
        hs[nh] = map[at + (size_t)m.rm_so];
        he[nh++] = map[at + (size_t)m.rm_eo - 1] + 1;
        at += (size_t)m.rm_eo;
    }
    return found;
}
static int set_pattern(const char *p)
{
    int icase = oI == 2, flags;
    const char *c;
    if (oI == 1) {
        icase = 1;
        for (c = p; *c; c++)
            if (isupper((unsigned char)*c))
                icase = 0;
    }
    if (have_re)
        regfree(&hre);
    have_re = 0;
    flags = REG_EXTENDED | (icase ? REG_ICASE : 0);
    if (regcomp(&hre, p, flags) != 0) {
        snprintf(msg, sizeof msg, "Bad pattern: %s", p);
        return -1;
    }
    have_re = 1;
    if (p != pattern)
        snprintf(pattern, sizeof pattern, "%s", p);
    return 0;
}
static void search(int dir)
{
    int i;
    if (!have_re) {
        snprintf(msg, sizeof msg, "No previous pattern");
        return;
    }
    intr = 0;
    for (i = dir > 0 ? (top == hit ? top + 1 : top) : top - 1;; i += dir) {
        if (i < 0)
            break;
        need(i);
        if (i >= nl || intr)
            break;
        if (matches(i, 0)) {
            top = hit = i;
            toprow = 0;
            return;
        }
    }
    snprintf(msg, sizeof msg, intr ? "Interrupted" : "Pattern not found");
}

/* ---- moving */
static int fwd(int n)
{
    int done = 0;
    for (; n > 0; n--, done++) {
        if (top < nl && toprow + 1 < rows_of(top))
            toprow++;
        else {
            need(top + 1);
            if (top + 1 >= nl)
                break;
            top++, toprow = 0;
        }
    }
    return done;
}
static void back(int n)
{
    for (; n > 0; n--) {
        if (toprow > 0)
            toprow--;
        else if (top > 0) {
            top--;
            toprow = rows_of(top) - 1;
        } else
            break;
    }
}
/* the end of the input is not above the bottom of the screen (when there is a screenful) */
static void clamp(void)
{
    int line = top, row = toprow, cnt = 0;
    while (cnt < rows - 1) {
        need(line);
        if (line >= nl)
            break;
        cnt += rows_of(line) - row;
        line++, row = 0;
    }
    if (cnt < rows - 1)
        back(rows - 1 - cnt);
}
static void to_end(void)
{
    intr = 0;
    need(INT_MAX - 1);
    top = nl ? nl - 1 : 0;
    toprow = nl ? rows_of(top) - 1 : 0;
    back(rows - 2);
}
static void to_line(int n)
{
    need(n - 1);
    top = n - 1 < nl ? n - 1 : nl ? nl - 1 : 0;
    if (top < 0)
        top = 0;
    toprow = 0;
}

/* ---- the screen */
static void put_all(const char *s, size_t n)
{
    while (n) {
        long w = write(1, s, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            break;
        s += w, n -= (size_t)w;
    }
}
static void draw(void)
{
    Buf o;
    int y, line = top, row = toprow, n;
    char num[16];
    memset(&o, 0, sizeof o);
    size_get();
    bputs(&o, "\033[H");
    for (y = 0; y < rows - 1; y++) {
        need(line);
        if (line >= nl) {
            if (nl || y)
                bputs(&o, "~");
        } else {
            if (oN) {
                if (row == 0)
                    snprintf(num, sizeof num, "%7d ", line + 1);
                else
                    snprintf(num, sizeof num, "        ");
                bputs(&o, num);
            }
            nh = 0;
            if (have_re)
                matches(line, 1);
            n = walk(line, row, &o);
            nh = 0;
            if (!oS && row + 1 < n)
                row++;
            else
                line++, row = 0;
        }
        bputs(&o, "\033[K\r\n");
    }
    need(line);
    atend = line >= nl;
    lastline = line;
    bputs(&o, "\033[K");
    if (msg[0]) {
        bputs(&o, "\033[7m");
        bput(&o, msg, strlen(msg) < (size_t)cols - 1 ? strlen(msg) : (size_t)cols - 1);
        if (atend) {
            bputs(&o, " (END)");
            if (cur + 1 < nfiles) {
                bputs(&o, " - Next: ");
                bputs(&o, files[cur + 1]);
            }
        }
        bputs(&o, "\033[m");
    } else if (atend) {
        bputs(&o, "\033[7m(END)");
        if (cur + 1 < nfiles) {
            bputs(&o, " - Next: ");
            bputs(&o, files[cur + 1]);
        }
        bputs(&o, "\033[m");
    } else
        bputs(&o, ":");
    put_all(o.s, o.n);
    free(o.s);
    msg[0] = 0;
}
/* a line typed at the bottom of the screen; 0 when it was given up */
static int ask(int c, char *buf, int cap)
{
    int n = 0, k;
    char p[64];
    for (;;) {
        k = snprintf(p, sizeof p, "\033[%d;1H\033[K%c", rows, c);
        put_all(p, (size_t)k);
        put_all(buf, (size_t)n);
        k = key();
        if (k == '\r' || k == '\n') {
            buf[n] = 0;
            return 1;
        }
        if (k == 27 || k == 3)
            return 0;
        if (k == 127 || k == 8) {
            if (n == 0)
                return 0;
            n--;
            while (n > 0 && ((unsigned char)buf[n] & 0xc0) == 0x80)
                n--;
        } else if (k == 21)
            n = 0;
        else if (k >= 32 && k < 256 && n < cap - 1)
            buf[n++] = (char)k;
    }
}
/* the input as the screen would show it, without a screen (-F) */
static void print_all(void)
{
    Buf o;
    int i, r, n, save = oS;
    memset(&o, 0, sizeof o);
    oS = 0;
    for (i = 0; i < nl; i++) {
        n = walk(i, -1, 0);
        for (r = 0; r < n; r++) {
            walk(i, r, &o);
            bputs(&o, "\n");
        }
    }
    oS = save;
    put_all(o.s, o.n);
    free(o.s);
}

/* ---- options */
static char *start_cmd;
static void flags(const char *s)
{
    for (; *s; s++)
        switch (*s) {
        case 'F': oF = 1; break;
        case 'R': case 'r': oR = 1; break;
        case 'X': oX = 1; break;
        case 'S': oS = 1; break;
        case 'N': oN = 1; break;
        case 'i': oI = 1; break;
        case 'I': oI = 2; break;
        case 'b': case 'h': case 'j': case 'k': case 'o': case 'O': case 'p': case 'P': case 't': case 'T': case 'x': case 'y':
        case 'z': case 'D': case '#':
            return; /* (these take a value: the rest of the word) */
        default: break;
        }
}
static void option(const char *a)
{
    if (a[0] == '+')
        start_cmd = xstrdup(a + 1);
    else if (!strncmp(a, "--", 2)) {
        if (!strcmp(a, "--quit-if-one-screen"))
            oF = 1;
        else if (!strcmp(a, "--RAW-CONTROL-CHARS") || !strcmp(a, "--raw-control-chars"))
            oR = 1;
        else if (!strcmp(a, "--no-init"))
            oX = 1;
        else if (!strcmp(a, "--chop-long-lines"))
            oS = 1;
        else if (!strcmp(a, "--LINE-NUMBERS"))
            oN = 1;
        else if (!strcmp(a, "--ignore-case"))
            oI = 1;
        else if (!strcmp(a, "--IGNORE-CASE"))
            oI = 2;
        else if (!strcmp(a, "--help")) {
            puts("usage: less [-FRXSNiI] [+G | +N | +/PATTERN] [FILE...]   (keys: q, Space, b, j, k, g, G, /, ?, n, N, F, -S)");
            exit(0);
        } else if (!strcmp(a, "--version")) {
            puts("less (mbox)");
            exit(0);
        }
    } else
        flags(a[0] == '-' ? a + 1 : a);
}

int less_main(int argc, char **argv)
{
    int i, count = 0, k;
    const char *env = getenv("LESS");
    struct sigaction sa;
    files = xmalloc((size_t)(argc + 1) * sizeof *files);
    if (env) {
        char *e = xstrdup(env), *t;
        for (t = strtok(e, " \t"); t; t = strtok(0, " \t"))
            option(t);
    }
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--")) {
            for (i++; i < argc; i++)
                files[nfiles++] = argv[i];
            break;
        }
        if ((argv[i][0] == '-' && argv[i][1]) || argv[i][0] == '+') {
            /* (the options of less that take a value as the next word) */
            if (argv[i][0] == '-' && argv[i][1] != '-' && strchr("bhjkoOpPtTxyzD#", argv[i][strlen(argv[i]) - 1]) && i + 1 < argc)
                i++;
            option(argv[i]);
        } else
            files[nfiles++] = argv[i];
    }
    if (!nfiles) {
        if (isatty(0))
            die("usage: less [-FRXSNiI] [+G | +N | +/PATTERN] [FILE...] (or: COMMAND | less)");
        files[nfiles++] = (char *)"-";
    }
    if (!isatty(1)) {
        /* not at a terminal: the files as they are */
        int st = 0;
        char *buf = xmalloc(65536);
        for (i = 0; i < nfiles; i++) {
            int fd = strcmp(files[i], "-") ? open(files[i], O_RDONLY) : 0;
            long n;
            if (fd < 0) {
                warn("%s: %s", files[i], strerror(errno));
                st = 1;
                continue;
            }
            while ((n = read(fd, buf, 65536)) > 0)
                put_all(buf, (size_t)n);
            if (fd)
                close(fd);
        }
        return st;
    }
    if ((tty = open("/dev/tty", O_RDWR)) < 0) {
        if (!isatty(2))
            die("/dev/tty: %s", strerror(errno));
        tty = 2;
    }
    if (tcgetattr(tty, &orig) < 0)
        die("not a terminal");
    size_get();
    for (i = 0; i < nfiles && open_input(i) < 0; i++)
        warn("%s", msg);
    if (i == nfiles)
        return 1;
    msg[0] = 0;
    if (oF && nfiles == 1) {
        int cnt = 0;
        for (i = 0; cnt < rows; i++) {
            need(i);
            if (i >= nl)
                break;
            cnt += rows_of(i);
        }
        if (cnt < rows) {
            print_all();
            return 0;
        }
    }
    alt = !oX;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, 0);
    sigaction(SIGINT, &sa, 0);
    sigaction(SIGHUP, &sa, 0);
    sigaction(SIGQUIT, &sa, 0);
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, 0);
    atexit(raw_off);
    raw_on();
    if (!alt) {
        /* what is on the terminal moves up out of the way, and stays above */
        Buf o;
        char p[32];
        memset(&o, 0, sizeof o);
        snprintf(p, sizeof p, "\033[%d;1H", rows);
        bputs(&o, p);
        for (i = 1; i < rows; i++)
            bputs(&o, "\r\n");
        put_all(o.s, o.n);
        free(o.s);
    }
    if (strcmp(files[cur], "-") && !start_cmd)
        snprintf(msg, sizeof msg, "%s%s", files[cur], nfiles > 1 ? " (the first of several: :n is the next)" : "");
    if (start_cmd) {
        if (start_cmd[0] == 'G' || start_cmd[0] == '>')
            to_end();
        else if (start_cmd[0] == '/') {
            if (set_pattern(start_cmd + 1) == 0)
                search(1);
        } else if (isdigit((unsigned char)start_cmd[0]))
            to_line(atoi(start_cmd));
    }
    for (;;) {
        int half;
        draw();
        k = key();
        half = (rows - 1) / 2;
        if (k >= '0' && k <= '9') {
            if (count < 100000000)
                count = count * 10 + k - '0';
            continue;
        }
        intr = 0;
        switch (k) {
        case 'q': case 'Q':
            return 0;
        case 'Z':
            if (key() == 'Z')
                return 0;
            break;
        case ' ': case 'f': case 6: case 22: case K_PGDN:
            fwd(count ? count : rows - 1);
            clamp();
            break;
        case 'b': case 2: case K_PGUP:
            back(count ? count : rows - 1);
            break;
        case 'j': case 'e': case 5: case 14: case '\r': case '\n': case K_DOWN:
            fwd(count ? count : 1);
            clamp();
            break;
        case 'k': case 'y': case 25: case 16: case K_UP:
            back(count ? count : 1);
            break;
        case 'd': case 4:
            fwd(count ? count : half);
            clamp();
            break;
        case 'u': case 21:
            back(count ? count : half);
            break;
        case 'g': case '<': case K_HOME:
            to_line(count ? count : 1);
            break;
        case 'G': case '>': case K_END:
            if (count)
                to_line(count);
            else
                to_end();
            break;
        case K_RIGHT:
            if (oS)
                hshift += cols / 2;
            break;
        case K_LEFT:
            hshift = hshift > cols / 2 ? hshift - cols / 2 : 0;
            break;
        case '/': case '?': {
            char buf[512];
            if (ask(k, buf, sizeof buf)) {
                sdir = k == '/' ? 1 : -1;
                if (!buf[0] || set_pattern(buf) == 0) {
                    if (buf[0])
                        hit = -1;
                    search(sdir);
                }
            }
            break;
        }
        case 'n':
            search(sdir);
            break;
        case 'N':
            search(-sdir);
            break;
        case '-': {
            int o = key();
            if (o == 'S')
                oS = !oS, toprow = 0, hshift = 0;
            else if (o == 'N')
                oN = !oN, toprow = 0;
            else if (o == 'R' || o == 'r')
                oR = !oR, toprow = 0;
            else if (o == 'i')
                oI = oI == 1 ? 0 : 1;
            else if (o == 'I')
                oI = oI == 2 ? 0 : 2;
            else
                break;
            if (have_re && (o == 'i' || o == 'I'))
                set_pattern(pattern);
            break;
        }
        case '=': case 7:
            snprintf(msg, sizeof msg, "%s lines %d-%d%s%s", strcmp(files[cur], "-") ? files[cur] : "(standard input)", top + 1, lastline,
                     ateof ? " of " : "", ateof ? "" : " (the end is not read yet)");
            if (ateof)
                snprintf(msg + strlen(msg), sizeof msg - strlen(msg), "%d", nl);
            break;
        case 'F':
            to_end();
            for (;;) {
                int c;
                snprintf(msg, sizeof msg, "Waiting for data... (^C stops)");
                draw();
                c = rd1(300);
                if (c == 3 || c == 'q' || c == -2)
                    break;
                ateof = 0;
                if (fill() > 0)
                    to_end();
                if (intr)
                    break;
            }
            break;
        case ':': {
            int o = key();
            if (o == 'q' || o == 'Q')
                return 0;
            if (o == 'n') {
                if (cur + 1 >= nfiles)
                    snprintf(msg, sizeof msg, "No next file");
                else if (open_input(cur + 1) == 0)
                    snprintf(msg, sizeof msg, "%s", files[cur]);
            } else if (o == 'p') {
                if (cur == 0)
                    snprintf(msg, sizeof msg, "No previous file");
                else if (open_input(cur - 1) == 0)
                    snprintf(msg, sizeof msg, "%s", files[cur]);
            }
            break;
        }
        case 26:
            raw_off();
            kill(getpid(), SIGSTOP);
            raw_on();
            break;
        case 'h': case 'H':
            snprintf(msg, sizeof msg, "q quit  Space/b page  j/k line  g/G ends  /pat ?pat n N search  F follow  -S -N -i  :n :p files");
            break;
        case K_RESIZE:
            toprow = 0;
            break;
        default:
            break;
        }
        count = 0;
    }
}
