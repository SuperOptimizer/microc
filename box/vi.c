/* vi [FILE]: a screen editor, the part of vi that one uses at a terminal on a machine with nothing else (a
   container, a pod over ssh). The whole screen is drawn again after each key (ANSI / VT100 sequences, the size
   from the terminal), the file is lines in memory.
     normal   h j k l / arrows, 0 ^ $, w b e, gg G (nG: line n), H M L, ^F ^B ^D ^U / PageUp PageDown, Home End
              i a I A o O, x X, dd D (ndd), yy (nyy) p P, J, r<c>, ~, u (undo: one step), . is not there
              /text n N (a plain search, forward, with wrap), ZZ
              a count before a command repeats it (3j, 2dd, 5x)
     insert   text; Enter, Backspace (joins lines), Tab, arrows; Esc back to normal
     :        :w [FILE], :w!, :q, :q!, :wq, :x, :N (line N), :$, :e! (read the file again)
   Tabs show to the next multiple of 8, control characters as ^X, bytes of UTF-8 after the first take no column.
   less [FILE] / view FILE: the same, read only: what changes the text is refused; q leaves, Space / f and b page.
   less reads standard input when it is not a terminal (cmd | less; the keys then come from /dev/tty) and copies
   its input through when standard output is not a terminal. */
#include "box.h"
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>

typedef struct {
    char *s;
    int n, cap;
} Line;

static Line *L;                 /* the lines */
static int nl, capl;            /* how many, room */
static int cy, cx;              /* cursor: line, byte in it */
static int top, left;           /* first line on the screen, first column */
static int rows = 24, cols = 80;
static int mode;                /* 0 normal, 1 insert */
static int dirty;
static char *fname;
static char msg[256];
static char *yank;              /* yanked lines, each ending in \n */
static size_t yankn;
static int yanklines;           /* 1: whole lines, 0: never (only line yanks here) */
static char lastsearch[256];
static struct termios orig;
static int rawon;
/* undo: the text before the last change, as one block */
static char *undo_s;
static size_t undo_n;
static int undo_cy, undo_cx, undo_ok;
static Buf out;
static int view;                /* less / view: read only */

static void line_ins(int at, const char *s, int n)
{
    if (nl == capl) {
        capl = capl ? capl * 2 : 64;
        L = xrealloc(L, (size_t)capl * sizeof *L);
    }
    memmove(L + at + 1, L + at, (size_t)(nl - at) * sizeof *L);
    L[at].cap = n + 16;
    L[at].s = xmalloc((size_t)L[at].cap);
    memcpy(L[at].s, s, (size_t)n);
    L[at].n = n;
    nl++;
}
static void line_del(int at)
{
    free(L[at].s);
    memmove(L + at, L + at + 1, (size_t)(nl - at - 1) * sizeof *L);
    nl--;
    if (!nl) line_ins(0, "", 0);
}
static void line_room(Line *l, int n)
{
    if (n > l->cap) {
        l->cap = n * 2 + 16;
        l->s = xrealloc(l->s, (size_t)l->cap);
    }
}
static void text_put(const char *s, size_t n)   /* the lines of s (a file's text) */
{
    size_t i = 0;
    int k;
    for (k = 0; k < nl; k++) free(L[k].s);
    nl = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && s[j] != '\n') j++;
        line_ins(nl, s + i, (int)(j - i));
        i = j + 1;
    }
    if (!nl) line_ins(0, "", 0);
}
static char *text_get(size_t *n)
{
    Buf b = {0};
    int i;
    for (i = 0; i < nl; i++) {
        bput(&b, L[i].s, (size_t)L[i].n);
        bputc(&b, '\n');
    }
    *n = b.n;
    return bstr(&b);
}
static void save_undo(void)
{
    free(undo_s);
    undo_s = text_get(&undo_n);
    undo_cy = cy, undo_cx = cx, undo_ok = 1;
}
static void do_undo(void)
{
    size_t n;
    char *now;
    int y = cy, x = cx;
    if (!undo_ok) { snprintf(msg, sizeof msg, "nothing to undo"); return; }
    now = text_get(&n);
    text_put(undo_s, undo_n);
    free(undo_s);
    undo_s = now, undo_n = n;   /* u again: redo */
    cy = undo_cy, cx = undo_cx, undo_cy = y, undo_cx = x;
    dirty = 1;
}

static void raw_off(void)
{
    if (rawon) {
        tcsetattr(0, TCSAFLUSH, &orig);
        if (write(1, "\033[?1049l", 8) < 0) {}
        rawon = 0;
    }
}
static void raw_on(void)
{
    struct termios t;
    if (tcgetattr(0, &orig) < 0) die("not a terminal");
    t = orig;
    t.c_iflag &= ~(unsigned)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_oflag &= ~(unsigned)OPOST;
    t.c_cflag |= CS8;
    t.c_lflag &= ~(unsigned)(ECHO | ICANON | IEXTEN | ISIG);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSAFLUSH, &t);
    rawon = 1;
    atexit(raw_off);
    if (write(1, "\033[?1049h", 8) < 0) {}   /* the alternate screen: the shell's text comes back at the end */
}
static void size_get(void)
{
    struct winsize w;
    if (ioctl(1, TIOCGWINSZ, &w) == 0 && w.ws_row > 1 && w.ws_col > 1) rows = w.ws_row, cols = w.ws_col;
}

/* columns */
static int cont(unsigned char c) { return (c & 0xc0) == 0x80; }
static int width_to(const Line *l, int x)   /* the screen column of byte x */
{
    int i, c = 0;
    for (i = 0; i < x && i < l->n; i++) {
        unsigned char ch = (unsigned char)l->s[i];
        if (ch == '\t') c = (c / 8 + 1) * 8;
        else if (ch < 32 || ch == 127) c += 2;
        else if (!cont(ch)) c++;
    }
    return c;
}
static int maxx(void) { int n = L[cy].n; if (mode == 0 && n > 0) { n--; while (n > 0 && cont((unsigned char)L[cy].s[n])) n--; } return n; }
static void clampx(void)
{
    if (cy >= nl) cy = nl - 1;
    if (cy < 0) cy = 0;
    if (cx > maxx()) cx = maxx();
    if (cx < 0) cx = 0;
    while (cx > 0 && cont((unsigned char)L[cy].s[cx])) cx--;
}
static int nextc(int x) { const Line *l = &L[cy]; if (x < l->n) x++; while (x < l->n && cont((unsigned char)l->s[x])) x++; return x; }
static int prevc(int x) { const Line *l = &L[cy]; if (x > 0) x--; while (x > 0 && cont((unsigned char)l->s[x])) x--; return x; }

static void draw(void)
{
    int r, i, th = rows - 1, cc;
    size_get();
    th = rows - 1;
    if (cy < top) top = cy;
    if (cy >= top + th) top = cy - th + 1;
    cc = width_to(&L[cy], cx);
    if (cc < left) left = cc;
    if (cc >= left + cols) left = cc - cols + 1;
    out.n = 0;
    bputs(&out, "\033[?25l\033[H");
    for (r = 0; r < th; r++) {
        int y = top + r;
        if (y < nl) {
            const Line *l = &L[y];
            int c = 0;
            for (i = 0; i < l->n; i++) {
                unsigned char ch = (unsigned char)l->s[i];
                int w = ch == '\t' ? (c / 8 + 1) * 8 - c : ch < 32 || ch == 127 ? 2 : cont(ch) ? 0 : 1, k;
                if (!cont(ch) && c >= left + cols) break;
                if (ch == '\t') { for (k = 0; k < w; k++) if (c + k >= left && c + k < left + cols) bputc(&out, ' '); }
                else if (ch < 32 || ch == 127) {
                    if (c >= left && c + 1 < left + cols) { bputc(&out, '^'); bputc(&out, ch == 127 ? '?' : ch + 64); }
                } else if (cont(ch) ? c > left : c >= left) bputc(&out, (char)ch);   /* (a continuation byte: if its first was shown) */
                c += w;
            }
        } else bputc(&out, '~');
        bputs(&out, "\033[K\r\n");
    }
    /* the last line: a message, or the mode and the place */
    {
        char st[512];
        if (msg[0]) snprintf(st, sizeof st, "%s", msg);
        else snprintf(st, sizeof st, "%s%s%s  %d,%d  %d lines", mode ? "-- INSERT -- " : "", fname ? fname : "[no name]", dirty ? " [+]" : "", cy + 1,
                      cc + 1, nl);
        st[cols - 1 > 0 && cols - 1 < (int)sizeof st ? cols - 1 : (int)sizeof st - 1] = 0;
        bputs(&out, st);
        bputs(&out, "\033[K");
    }
    {
        char pos[48];
        snprintf(pos, sizeof pos, "\033[%d;%dH\033[?25h", cy - top + 1, cc - left + 1);
        bputs(&out, pos);
    }
    if (write(1, out.s, out.n) < 0) {}
}

/* keys: bytes, and the sequences of the arrows and the like as values above 255 */
enum { K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_DEL };
static int rd1(int ms)
{
    unsigned char c;
    struct pollfd p = {0, POLLIN, 0};
    if (ms >= 0 && poll(&p, 1, ms) <= 0) return -1;
    if (read(0, &c, 1) != 1) return -2;
    return c;
}
static int key(void)
{
    int c = rd1(-1), d, e;
    if (c == -2) exit(1);   /* the terminal went away */
    if (c != 27) return c;
    if ((d = rd1(50)) < 0) return 27;
    if (d != '[' && d != 'O') return 27;
    if ((e = rd1(50)) < 0) return 27;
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
        while (f >= 0 && f != '~' && !(f >= 'A' && f <= 'Z')) f = rd1(50);
        switch (e) {
        case '1': case '7': return K_HOME;
        case '4': case '8': return K_END;
        case '3': return K_DEL;
        case '5': return K_PGUP;
        case '6': return K_PGDN;
        }
    }
    return 27;
}

static int load(const char *path)
{
    size_t n;
    char *s = readfile(path, &n);
    if (!s) { text_put("", 0); return -1; }
    text_put(s, n);
    free(s);
    return 0;
}
static int save(const char *path)
{
    size_t n;
    char *s = text_get(&n);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(s, 1, n, f) != n || fclose(f) != 0) {
        snprintf(msg, sizeof msg, "cannot write %s: %s", path, strerror(errno));
        free(s);
        return -1;
    }
    snprintf(msg, sizeof msg, "\"%s\" %d lines, %zu bytes written", path, nl, n);
    free(s);
    dirty = 0;
    return 0;
}

static void ins_char(int c)
{
    Line *l = &L[cy];
    line_room(l, l->n + 1);
    memmove(l->s + cx + 1, l->s + cx, (size_t)(l->n - cx));
    l->s[cx++] = (char)c;
    l->n++;
    dirty = 1;
}
static void ins_newline(void)
{
    Line *l = &L[cy];
    line_ins(cy + 1, l->s + cx, l->n - cx);
    L[cy].n = cx;
    cy++, cx = 0;
    dirty = 1;
}
static void backspace(void)
{
    if (cx > 0) {
        Line *l = &L[cy];
        int p = prevc(cx);
        memmove(l->s + p, l->s + cx, (size_t)(l->n - cx));
        l->n -= cx - p;
        cx = p;
        dirty = 1;
    } else if (cy > 0) {
        Line *a = &L[cy - 1];
        int x = a->n;
        line_room(a, a->n + L[cy].n);
        memcpy(a->s + a->n, L[cy].s, (size_t)L[cy].n);
        a->n += L[cy].n;
        line_del(cy);
        cy--, cx = x;
        dirty = 1;
    }
}
static void del_char(void)
{
    Line *l = &L[cy];
    int e;
    if (cx >= l->n) return;
    e = nextc(cx);
    memmove(l->s + cx, l->s + e, (size_t)(l->n - e));
    l->n -= e - cx;
    dirty = 1;
}
static void yank_lines(int y, int n)
{
    Buf b = {0};
    int i;
    for (i = y; i < y + n && i < nl; i++) {
        bput(&b, L[i].s, (size_t)L[i].n);
        bputc(&b, '\n');
    }
    free(yank);
    yankn = b.n;
    yank = bstr(&b);
    yanklines = 1;
}
static void put_lines(int below)
{
    size_t i = 0;
    int at = below ? cy + 1 : cy, first = at;
    if (!yank) return;
    while (i < yankn) {
        size_t j = i;
        while (j < yankn && yank[j] != '\n') j++;
        line_ins(at++, yank + i, (int)(j - i));
        i = j + 1;
    }
    cy = first, cx = 0;
    dirty = 1;
}
static int isword(int c) { return isalnum(c) || c == '_' || c >= 128; }
static void word_fwd(void)
{
    const Line *l = &L[cy];
    int w = cx < l->n && isword((unsigned char)l->s[cx]);
    if (cx < l->n && !isspace((unsigned char)l->s[cx]))
        while (cx < l->n && !isspace((unsigned char)l->s[cx]) && isword((unsigned char)l->s[cx]) == w) cx++;
    while (cx < l->n && isspace((unsigned char)l->s[cx])) cx++;
    if (cx >= l->n && cy + 1 < nl) {
        cy++, cx = 0;
        while (cx < L[cy].n && isspace((unsigned char)L[cy].s[cx])) cx++;
    }
}
static void word_back(void)
{
    const Line *l = &L[cy];
    if (cx == 0) {
        if (cy == 0) return;
        cy--, cx = L[cy].n;
        l = &L[cy];
    }
    while (cx > 0 && isspace((unsigned char)l->s[cx - 1])) cx--;
    if (cx > 0) {
        int w = isword((unsigned char)l->s[cx - 1]);
        while (cx > 0 && !isspace((unsigned char)l->s[cx - 1]) && isword((unsigned char)l->s[cx - 1]) == w) cx--;
    }
}
static void word_end(void)
{
    const Line *l = &L[cy];
    if (cx + 1 < l->n) cx++;
    while (cx < l->n && isspace((unsigned char)l->s[cx])) cx++;
    if (cx < l->n) {
        int w = isword((unsigned char)l->s[cx]);
        while (cx + 1 < l->n && !isspace((unsigned char)l->s[cx + 1]) && isword((unsigned char)l->s[cx + 1]) == w) cx++;
    }
}
static void search(const char *t, int dir)
{
    int i, n = (int)strlen(t);
    if (!n) return;
    for (i = 1; i <= nl; i++) {   /* the next lines, round to this one (i = nl) */
        int y = ((cy + dir * i) % nl + nl) % nl, x;
        const Line *l = &L[y];
        if (dir > 0) {
            for (x = 0; x + n <= l->n; x++)
                if (!memcmp(l->s + x, t, (size_t)n)) { cy = y, cx = x; return; }
        } else {
            for (x = l->n - n; x >= 0; x--)
                if (!memcmp(l->s + x, t, (size_t)n)) { cy = y, cx = x; return; }
        }
    }
    snprintf(msg, sizeof msg, "not found: %s", t);
}
static void search_from_cursor(const char *t, int dir)   /* the rest of this line first */
{
    int n = (int)strlen(t), x;
    const Line *l = &L[cy];
    if (dir > 0)
        for (x = cx + 1; x + n <= l->n; x++)
            if (!memcmp(l->s + x, t, (size_t)n)) { cx = x; return; }
    if (dir < 0)
        for (x = cx - 1; x >= 0; x--)
            if (x + n <= l->n && !memcmp(l->s + x, t, (size_t)n)) { cx = x; return; }
    search(t, dir);
}

/* the last line as a prompt: ':' or '/'; 0 when Esc */
static int prompt(int c, char *buf, int cap)
{
    int n = 0;
    for (;;) {
        char p[300];
        int k;
        snprintf(p, sizeof p, "\033[%d;1H%c%.*s\033[K", rows, c, n, buf);
        if (write(1, p, strlen(p)) < 0) {}
        k = key();
        if (k == 27) return 0;
        if (k == '\r' || k == '\n') { buf[n] = 0; return 1; }
        if (k == 127 || k == 8) { if (!n) return 0; n--; continue; }
        if (k >= 32 && k < 256 && n < cap - 1) buf[n++] = (char)k;
    }
}
static int ex(const char *cmd)   /* 1: leave */
{
    char c[256], arg[256] = "";
    int force;
    while (*cmd == ' ') cmd++;
    if (sscanf(cmd, "%255s %255s", c, arg) < 1) return 0;
    force = c[strlen(c) - 1] == '!';
    if (force) c[strlen(c) - 1] = 0;
    if (isdigit((unsigned char)c[0])) { cy = atoi(c) - 1; clampx(); return 0; }
    if (view && strcmp(c, "q") && strcmp(c, "$")) { snprintf(msg, sizeof msg, "read only (:q or q to leave)"); return 0; }
    if (!strcmp(c, "$")) { cy = nl - 1; return 0; }
    if (!strcmp(c, "w") || !strcmp(c, "wq") || !strcmp(c, "x")) {
        const char *p = arg[0] ? arg : fname;
        if (!strcmp(c, "x") && !dirty) return 1;
        if (!p) { snprintf(msg, sizeof msg, "no file name: :w FILE"); return 0; }
        if (!fname) fname = xstrdup(p);
        if (save(p) < 0) return 0;
        return c[1] == 'q' || c[0] == 'x';
    }
    if (!strcmp(c, "q")) {
        if (dirty && !force) { snprintf(msg, sizeof msg, "the text has changed: :w to write it, :q! to leave without"); return 0; }
        return 1;
    }
    if (!strcmp(c, "e") && force && fname) { save_undo(); load(fname); dirty = 0; cy = 0, cx = 0; return 0; }
    snprintf(msg, sizeof msg, "not a command here: %s", cmd);
    return 0;
}

int vi_main(int argc, char **argv)
{
    int count = 0, pending = 0;
    const char *me = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    view = !strcmp(me, "less") || !strcmp(me, "view");
    prog = view ? me : "vi";
    if (argc > 2) die("usage: %s [FILE]", prog);
    if (view && (argc == 1 || !strcmp(argv[1], "-"))) {   /* less: standard input */
        size_t n;
        char *t;
        int fd;
        if (isatty(0)) die("usage: %s FILE (or: COMMAND | %s)", prog, prog);
        t = readall(0, &n);
        if (!isatty(1)) { fwrite(t, 1, n, stdout); return 0; }
        text_put(t, n);
        free(t);
        if ((fd = open("/dev/tty", O_RDWR)) < 0 || dup2(fd, 0) < 0) die("/dev/tty: %s", strerror(errno));
        argc = 1;
    } else if (view && !isatty(1)) {
        size_t n;
        char *t = readfile(argv[1], &n);
        if (!t) die("%s: %s", argv[1], strerror(errno));
        fwrite(t, 1, n, stdout);
        return 0;
    }
    if (!isatty(0) || !isatty(1)) die("not a terminal");
    if (argc == 2) {
        fname = xstrdup(argv[1]);
        if (load(fname) < 0) snprintf(msg, sizeof msg, "\"%s\" [new file]", fname);
        else snprintf(msg, sizeof msg, "\"%s\" %d lines", fname, nl);
    } else if (!view) text_put("", 0);
    raw_on();
    for (;;) {
        int k, n, i;
        clampx();
        draw();
        k = key();
        msg[0] = 0;
        if (mode == 1) {
            if (k == 27) { mode = 0; cx = prevc(cx); continue; }
            if (k == '\r' || k == '\n') ins_newline();
            else if (k == 127 || k == 8) backspace();
            else if (k == K_DEL) del_char();
            else if (k == K_LEFT) cx = prevc(cx);
            else if (k == K_RIGHT) cx = nextc(cx);
            else if (k == K_UP) cy--;
            else if (k == K_DOWN) cy++;
            else if (k == K_HOME) cx = 0;
            else if (k == K_END) cx = L[cy].n;
            else if (k == '\t' || (k >= 32 && k < 256 && k != 127)) ins_char(k);
            continue;
        }
        /* normal mode */
        if (view && !pending) {   /* read only: paging keys, and nothing that changes the text */
            if (k == 'q' || k == 'Q') break;
            if (k == ' ' || k == 'f') k = K_PGDN;
            else if (k == 'b') k = K_PGUP;
            else if (strchr("iaIAoOxXDCJ~pPurdZ", k) || k == K_DEL) { snprintf(msg, sizeof msg, "read only (q to leave)"); count = 0; continue; }
        }
        if (k >= '1' && k <= '9' && !pending) { count = count * 10 + k - '0'; continue; }
        if (k == '0' && count && !pending) { count *= 10; continue; }
        n = count ? count : 1;
        if (pending) {
            int p = pending;
            pending = 0;
            if (p == 'd' && k == 'd') { save_undo(); yank_lines(cy, n); for (i = 0; i < n && cy < nl; i++) line_del(cy); dirty = 1; }
            else if (p == 'y' && k == 'y') { yank_lines(cy, n); snprintf(msg, sizeof msg, "%d line%s yanked", n, n > 1 ? "s" : ""); }
            else if (p == 'g' && k == 'g') cy = count ? count - 1 : 0;
            else if (p == 'Z' && k == 'Z') { if (!dirty || (fname && save(fname) == 0)) break; }
            else if (p == 'r' && k >= 32 && k < 127 && cx < L[cy].n) { save_undo(); L[cy].s[cx] = (char)k; dirty = 1; }
            count = 0;
            continue;
        }
        switch (k) {
        case 'h': case K_LEFT: for (i = 0; i < n; i++) cx = prevc(cx); break;
        case 'l': case ' ': case K_RIGHT: for (i = 0; i < n; i++) if (nextc(cx) <= maxx()) cx = nextc(cx); break;
        case 'k': case K_UP: cy -= n; break;
        case 'j': case K_DOWN: case '\r': cy += n; if (k == '\r') cx = 0; break;
        case '0': case K_HOME: cx = 0; break;
        case '^': cx = 0; while (cx < L[cy].n && isspace((unsigned char)L[cy].s[cx])) cx++; break;
        case '$': case K_END: cx = L[cy].n; break;
        case 'w': for (i = 0; i < n; i++) word_fwd(); break;
        case 'b': for (i = 0; i < n; i++) word_back(); break;
        case 'e': for (i = 0; i < n; i++) word_end(); break;
        case 'G': cy = count ? count - 1 : nl - 1; break;
        case 'H': cy = top; break;
        case 'M': cy = top + (rows - 1) / 2; if (cy >= nl) cy = (top + nl - 1) / 2; break;
        case 'L': cy = top + rows - 2; break;
        case 6: case K_PGDN: cy += (rows - 2) * n; top += (rows - 2) * n; if (top > nl - 1) top = nl - 1; break;
        case 2: case K_PGUP: cy -= (rows - 2) * n; top -= (rows - 2) * n; if (top < 0) top = 0; break;
        case 4: cy += (rows - 1) / 2; break;
        case 21: cy -= (rows - 1) / 2; break;
        case 'i': save_undo(); mode = 1; break;
        case 'a': save_undo(); mode = 1; cx = nextc(cx); break;
        case 'I': save_undo(); mode = 1; cx = 0; while (cx < L[cy].n && isspace((unsigned char)L[cy].s[cx])) cx++; break;
        case 'A': save_undo(); mode = 1; cx = L[cy].n; break;
        case 'o': save_undo(); line_ins(cy + 1, "", 0); cy++, cx = 0; mode = 1; dirty = 1; break;
        case 'O': save_undo(); line_ins(cy, "", 0); cx = 0; mode = 1; dirty = 1; break;
        case 'x': case K_DEL: save_undo(); for (i = 0; i < n; i++) del_char(); break;
        case 'X': save_undo(); for (i = 0; i < n && cx > 0; i++) { cx = prevc(cx); del_char(); } break;
        case 'D': save_undo(); L[cy].n = cx; dirty = 1; break;
        case 'C': save_undo(); L[cy].n = cx; dirty = 1; mode = 1; break;
        case 'J':
            save_undo();
            for (i = 0; i < n && cy + 1 < nl; i++) {
                Line *a = &L[cy], *b = &L[cy + 1];
                int s = 0;
                while (s < b->n && isspace((unsigned char)b->s[s])) s++;
                line_room(a, a->n + 1 + b->n - s);
                cx = a->n;
                if (a->n && b->n - s) a->s[a->n++] = ' ';
                memcpy(a->s + a->n, b->s + s, (size_t)(b->n - s));
                a->n += b->n - s;
                line_del(cy + 1);
            }
            dirty = 1;
            break;
        case '~':
            save_undo();
            for (i = 0; i < n && cx < L[cy].n; i++) {
                char *c = &L[cy].s[cx];
                *c = (char)(isupper((unsigned char)*c) ? tolower((unsigned char)*c) : toupper((unsigned char)*c));
                cx = nextc(cx);
            }
            dirty = 1;
            break;
        case 'p': if (yank) { save_undo(); put_lines(1); } break;
        case 'P': if (yank) { save_undo(); put_lines(0); } break;
        case 'u': do_undo(); break;
        case 'n': if (lastsearch[0]) search_from_cursor(lastsearch, 1); break;
        case 'N': if (lastsearch[0]) search_from_cursor(lastsearch, -1); break;
        case 'd': case 'y': case 'g': case 'Z': case 'r': pending = k; continue;   /* (the count is kept for the second key) */
        case '/': {
            char b[256];
            if (prompt('/', b, sizeof b)) {
                if (b[0]) snprintf(lastsearch, sizeof lastsearch, "%s", b);
                if (lastsearch[0]) search_from_cursor(lastsearch, 1);
            }
            break;
        }
        case ':': {
            char b[256];
            if (prompt(':', b, sizeof b) && ex(b)) goto done;
            break;
        }
        case 27: break;
        case 12: break;   /* ^L: drawn again anyway */
        default: snprintf(msg, sizeof msg, "not a command here (:q to leave)"); break;
        }
        count = 0;
    }
done:
    raw_off();
    return 0;
}
