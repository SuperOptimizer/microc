/* winnet.c - sockets on ws2_32, and waiting for descriptors of every kind (poll, select). Every socket is a
   non-blocking one to Windows; a blocking call waits here, where a signal can end the wait. */
#include "win.h"
#include <sys/socket.h>
#define S(name, ...) KD("ws2_32.dll", name, __VA_ARGS__)
enum { IN = 1, PRI = 2, OUT = 4, ERR = 8, HUP = 16, NVAL = 32 };

static volatile int up;
static void start(void)
{
    if (up) return;
    char d[512];
    S(WSAStartup, 0x202, L(d));
    up = 1;
}
void __w_net_fork(void) { up = 0; }
static long nerr(int e)
{
    switch (e) {
    case 0: return 0;
    case 10004: return -EINTR;
    case 10009: case 10038: return -ENOTSOCK;
    case 10013: return -EACCES;
    case 10014: return -EFAULT;
    case 10022: return -EINVAL;
    case 10024: return -EMFILE;
    case 10035: case 997: return -EAGAIN;
    case 10036: return -EINPROGRESS;
    case 10037: return -EALREADY;
    case 10039: return -EDESTADDRREQ;
    case 10040: return -EMSGSIZE;
    case 10041: return -EPROTOTYPE;
    case 10042: return -ENOPROTOOPT;
    case 10043: return -EPROTONOSUPPORT;
    case 10044: return -ESOCKTNOSUPPORT;
    case 10045: return -EOPNOTSUPP;
    case 10047: return -EAFNOSUPPORT;
    case 10048: return -EADDRINUSE;
    case 10049: return -EADDRNOTAVAIL;
    case 10050: return -ENETDOWN;
    case 10051: return -ENETUNREACH;
    case 10053: return -ECONNABORTED;
    case 10052: case 10054: return -ECONNRESET;
    case 10055: return -ENOBUFS;
    case 10056: return -EISCONN;
    case 10057: return -ENOTCONN;
    case 10058: return -EPIPE;
    case 10060: return -ETIMEDOUT;
    case 10061: return -ECONNREFUSED;
    case 10064: return -EHOSTDOWN;
    case 10065: return -EHOSTUNREACH;
    }
    return -EIO;
}
static long wsa(void) { return nerr((int)__w_last()); }

/* addresses: only the number of IPv6's family differs, and a path is one of Windows' */
static long addr_in(const void *a, long n, unsigned char *b)
{
    if (!a || n < 2 || n > 128) return -EINVAL;
    memcpy(b, a, (size_t)n);
    if (*(unsigned short *)b == 10) *(unsigned short *)b = 23;
    if (*(unsigned short *)b == 1 && n > 2 && b[2]) {
        W w[PATHW];
        char p[130] = {0};
        memcpy(p, (const char *)a + 2, (size_t)n - 2);
        const long e = __w_path(-100, p, w);
        if (e) return e;
        if (!K(WideCharToMultiByte, 65001, 0, L(w), -1, L(b + 2), 108, 0, 0)) return -ENAMETOOLONG;
        return 110;
    }
    return n;
}
static void addr_out(void *a, int *alen, unsigned char *b, int n)
{
    if (!a || !alen) return;
    if (n >= 2 && *(unsigned short *)b == 23) *(unsigned short *)b = 10;
    memcpy(a, b, (size_t)(n < *alen ? n : *alen));
    *alen = n;
}

struct wpfd { long s; short ev, rev; };
static short to_w(int e) { return (short)((e & (IN | 0x40) ? 0x300 : 0) | (e & (OUT | 0x100) ? 0x10 : 0)); }
static int from_w(int r, int asked)
{
    int e = (r & 0x300 ? IN | 0x40 : 0) | (r & 0x10 ? OUT | 0x100 : 0) | (r & 1 ? ERR : 0) | (r & 2 ? HUP | (asked & IN) : 0) | (r & 4 ? NVAL : 0);
    return e & (asked | ERR | HUP | NVAL);
}
/* waits until the socket can be read or written, or ms are over (< 0: never), or shutdown ends a listener's accept (EINVAL) */
static long wait_for(const struct ofd *o, int ev, long ms)
{
    const long end = ms >= 0 ? K0(GetTickCount64) + ms : 0;
    for (;;) {
        struct wpfd p = {o->h, to_w(ev), 0};
        long k = 100; /* (a signal is looked for as often) */
        if (__w_sig()) return -EINTR;
        if (o->eof) return -EINVAL;
        if (ms >= 0) { k = end - K0(GetTickCount64); if (k > 100) k = 100; if (k < 0) k = 0; }
        const int r = (int)S(WSAPoll, L(&p), 1, k);
        if (r < 0) return wsa();
        if (r) return 0;
        if (ms >= 0 && K0(GetTickCount64) >= end) return -EAGAIN;
    }
}

void __w_sock_close(long s) { start(); S(closesocket, s); }
static long sock_new(long s, int fl, int fam, int type)
{
    U4 one = 1;
    S(ioctlsocket, s, (int)0x8004667E, L(&one)); /* FIONBIO */
    K(SetHandleInformation, s, 1, 1);
    const long fd = __w_fdnew(s, F_SOCK, 2 | (fl & 02004000), 0);
    if (fd < 0) return fd;
    struct ofd *o = __w_fd(fd);
    if (o) { o->fam = fam; o->type = type; __w_drop(o); }
    return fd;
}
static long sock(int fam, int type, int proto)
{
    const int fl = type & 02004000, t = type & 15;
    if (fam != 1 && fam != 2 && fam != 10) return -EAFNOSUPPORT;
    const long s = S(WSASocketW, fam == 10 ? 23 : fam, t, proto, 0, 0, 1);
    if (s == BAD) return wsa();
    if (fam == 10) { U4 no = 0; S(setsockopt, s, 41, 27, L(&no), 4); }
    return sock_new(s, fl, fam, t);
}

long __w_sock_rw(struct ofd *o, int wr, char *buf, long n, int fl, void *addr, int *alen)
{
    const int nb = (o->flags & 04000) || (fl & 0x40);
    const int wf = fl & 7; /* OOB, PEEK, DONTROUTE are the same */
    unsigned char a[128];
    long done = 0, an = 0;
    start();
    if (n > 0x7ffff000) n = 0x7ffff000;
    if (wr && addr && (an = addr_in(addr, *alen, a)) < 0) return an;
    for (;;) {
        int al = 128;
        const int r = (int)(wr ? S(sendto, o->h, L(buf + done), n - done, wf, an ? L(a) : 0, an)
                               : S(recvfrom, o->h, L(buf + done), n - done, wf, addr ? L(a) : 0, addr ? L(&al) : 0));
        if (r >= 0) {
            done += r;
            if (wr ? done < n && o->type == 1 : r > 0 && done < n && (fl & 0x100) && !(fl & 2)) { if (nb && wr) return done; continue; }
            if (!wr && addr) addr_out(addr, alen, a, al);
            return done;
        }
        long e = wsa();
        if (e == -EAGAIN) {
            if (nb) return done ? done : e;
            const long lim = wr ? o->sndto : o->rcvto;
            e = wait_for(o, wr ? OUT : IN, lim ? lim : -1);
            if (!e) continue;
            return done ? done : e;
        }
        if (done) return done;
        if (!wr && e == -EMSGSIZE) { if (addr) addr_out(addr, alen, a, al); return n; } /* a datagram cut short */
        if (o->type != 1 && e == -ECONNRESET) e = -ECONNREFUSED;
        if (wr && (e == -ECONNABORTED || e == -EPIPE)) { if (!(fl & 0x4000)) __w_raise(SIGPIPE); return -EPIPE; }
        return e;
    }
}

struct msg { void *name; int namelen, p0; struct { char *p; size_t n; } *iov; size_t niov; void *ctl; size_t nctl; int flags; };
static long do_msg(struct ofd *o, int wr, struct msg *m, int fl)
{
    size_t sum = 0;
    for (size_t i = 0; i < m->niov; i++) sum += m->iov[i].n;
    if (wr && m->nctl) return -EOPNOTSUPP; /* (descriptors do not travel) */
    if (m->niov == 1) {
        const long r = __w_sock_rw(o, wr, m->iov[0].p, L(m->iov[0].n), fl, m->name, m->name ? &m->namelen : 0);
        if (!wr && r >= 0) m->nctl = 0, m->flags = 0;
        return r;
    }
    if (sum > 1 << 20) sum = 1 << 20;
    char *b = __w_alloc(sum + 1);
    if (!b) return -ENOMEM;
    size_t k = 0;
    if (wr) for (size_t i = 0; i < m->niov && k < sum; i++) { const size_t c = m->iov[i].n < sum - k ? m->iov[i].n : sum - k; memcpy(b + k, m->iov[i].p, c); k += c; }
    const long r = __w_sock_rw(o, wr, b, L(sum), fl, m->name, m->name ? &m->namelen : 0);
    if (!wr && r > 0) for (size_t i = 0; i < m->niov && k < (size_t)r; i++) { const size_t c = m->iov[i].n < (size_t)r - k ? m->iov[i].n : (size_t)r - k; memcpy(m->iov[i].p, b + k, c); k += c; }
    if (!wr && r >= 0) m->nctl = 0, m->flags = 0;
    __w_free(b);
    return r;
}

/* option numbers: Windows' level and name, -1 for one that means nothing here, -2 unknown */
static int opt(long level, long name, int *wl)
{
    *wl = (int)level;
    if (level == 1) {
        *wl = 0xffff;
        switch (name) {
        case 2: case 15: return -1; /* REUSEADDR, REUSEPORT: a port in TIME_WAIT is free here; Windows' option would share a live one */
        case 3: return 0x1008;
        case 4: return 0x1007;
        case 5: return 0x10;
        case 6: return 0x20;
        case 7: return 0x1001;
        case 8: return 0x1002;
        case 9: return 8;
        case 10: return 0x100;
        case 13: return 0x80;
        case 30: return 2;
        case 12: case 46: return -1;
        }
        return -2;
    }
    if (level == 6) switch (name) {
        case 1: return 1;
        case 2: return 4;
        case 4: return 3;
        case 5: return 17;
        case 6: return 16;
        case 3: case 12: case 18: case 23: return -1;
        default: return -2;
    }
    if (level == 41) return name == 26 ? 27 : name == 16 ? 4 : -1;
    if (level == 0) return name == 1 || name == 2 ? (int)(name == 1 ? 3 : 4) : name == 35 ? 12 : name == 33 ? 10 : name == 32 ? 9 : -1;
    return -2;
}

long __w_net(long n, long a, long b, long c, long d, long e, long f)
{
    unsigned char ad[128];
    long r;
    int al = 128, wl;
    start();
    if (n == 41) return sock((int)a, (int)b, (int)c);
    if (n == 53) { /* socketpair: two ends of a connection to this machine itself */
        struct { unsigned short fam, port; U4 ip; U8 z; } me = {2, 0, 0x0100007f, 0};
        if ((b & 15) != 1) return -EOPNOTSUPP;
        const long l = S(WSASocketW, 2, 1, 6, 0, 0, 1), x = S(WSASocketW, 2, 1, 6, 0, 0, 1);
        long y = BAD;
        al = 16;
        U4 one = 1;
        if (l != BAD && x != BAD && !(int)S(bind, l, L(&me), 16) && !(int)S(listen, l, 1) && !(int)S(getsockname, l, L(&me), L(&al)) &&
            !(int)S(connect, x, L(&me), 16)) {
            y = S(accept, l, 0, 0);
            S(setsockopt, x, 6, 1, L(&one), 4);
            if (y != BAD) S(setsockopt, y, 6, 1, L(&one), 4);
        }
        r = y == BAD ? wsa() : 0;
        if (l != BAD) S(closesocket, l);
        if (y == BAD) { if (x != BAD) S(closesocket, x); return r ? r : -EIO; }
        const long fa = sock_new(x, (int)b, 1, 1);
        if (fa < 0) { S(closesocket, y); return fa; }
        const long fb = sock_new(y, (int)b, 1, 1);
        if (fb < 0) { __w_close(fa); return fb; }
        ((int *)d)[0] = (int)fa; ((int *)d)[1] = (int)fb;
        return 0;
    }
    struct ofd *o = __w_fd(a);
    if (!o) return -EBADF;
    if (o->kind != F_SOCK) { __w_drop(o); return -ENOTSOCK; }
    const int nb = (o->flags & 04000) != 0;
    switch (n) {
    case 42:
        if ((r = addr_in((void *)b, c, ad)) < 0) break;
        r = (int)S(connect, o->h, L(ad), r) ? wsa() : 0;
        if (r == -EINVAL || r == -EALREADY) r = -EALREADY;
        if (r == -EAGAIN) {
            if (nb) { r = -EINPROGRESS; break; }
            if ((r = wait_for(o, OUT, o->sndto ? o->sndto : -1))) { if (r == -EAGAIN) r = -EINPROGRESS; break; }
            int er = 0, n4 = 4;
            S(getsockopt, o->h, 0xffff, 0x1007, L(&er), L(&n4));
            r = nerr(er);
        }
        break;
    case 43: case 288:
        for (;;) {
            al = 128;
            if (o->eof) { r = -EINVAL; break; }
            const long s = S(accept, o->h, L(ad), L(&al));
            if (s != BAD) {
                r = sock_new(s, n == 288 ? (int)d : 0, o->fam, 1);
                if (r < 0) S(closesocket, s);
                else addr_out((void *)b, (int *)c, ad, al);
                break;
            }
            r = wsa();
            if (r == -ECONNRESET) continue;
            if (r != -EAGAIN || nb || (r = wait_for(o, IN, o->rcvto ? o->rcvto : -1))) break;
        }
        break;
    case 44: { int len = (int)f; r = __w_sock_rw(o, 1, (char *)b, c, (int)d, (void *)e, e ? &len : 0); break; }
    case 45: r = __w_sock_rw(o, 0, (char *)b, c, (int)d, (void *)e, (int *)f); break;
    case 46: r = do_msg(o, 1, (struct msg *)b, (int)c); break;
    case 47: r = do_msg(o, 0, (struct msg *)b, (int)c); break;
    case 48:
        r = (int)S(shutdown, o->h, b) ? wsa() : 0;
        if (o->pos && r == -ENOTCONN) { if (b != 1) o->eof = 1; r = 0; } /* a listener: Linux ends its accepts, Windows knows no such thing */
        break;
    case 49: r = addr_in((void *)b, c, ad); if (r >= 0) r = (int)S(bind, o->h, L(ad), r) ? wsa() : 0; break;
    case 50:
        r = (int)S(listen, o->h, b) ? wsa() : 0;
        if (r == -EINVAL) { /* no address yet: Linux takes any and a free port */
            memset(ad, 0, sizeof ad);
            *(unsigned short *)ad = o->fam == 10 ? 23 : 2;
            if (o->fam != 1 && !(int)S(bind, o->h, L(ad), o->fam == 10 ? 28 : 16)) r = (int)S(listen, o->h, b) ? wsa() : 0;
        }
        if (!r) o->pos = 1, o->eof = 0;
        break;
    case 51: case 52:
        r = (int)(n == 51 ? S(getsockname, o->h, L(ad), L(&al)) : S(getpeername, o->h, L(ad), L(&al))) ? wsa() : 0;
        if (r == -EINVAL && n == 51) { /* not bound yet: Linux says 0.0.0.0:0 */
            memset(ad, 0, sizeof ad);
            *(unsigned short *)ad = (unsigned short)o->fam; al = o->fam == 10 ? 28 : 16; r = 0;
        }
        if (!r) addr_out((void *)b, (int *)c, ad, al);
        break;
    case 54: {
        if (b == 1 && (c == 20 || c == 21)) { /* time limits: this file does the waiting */
            const long *tv = (const long *)d, ms = e >= 16 ? tv[0] * 1000 + (tv[1] + 999) / 1000 : 0;
            if (c == 20) o->rcvto = ms; else o->sndto = ms;
            r = 0;
            break;
        }
        const int k = opt(b, c, &wl);
        if (k < 0) { r = k == -1 ? 0 : -ENOPROTOOPT; break; }
        struct { unsigned short on, t; } lg;
        if (k == 0x80 && wl == 0xffff) { lg.on = (unsigned short)((int *)d)[0]; lg.t = (unsigned short)((int *)d)[1]; d = L(&lg); e = 4; }
        r = (int)S(setsockopt, o->h, wl, k, d, e) ? wsa() : 0;
        break;
    }
    case 55: {
        int *v = (int *)d, *vn = (int *)e;
        if (b == 1 && (c == 20 || c == 21) && *vn >= 16) {
            const long ms = c == 20 ? o->rcvto : o->sndto;
            ((long *)v)[0] = ms / 1000; ((long *)v)[1] = ms % 1000 * 1000; *vn = 16; r = 0;
            break;
        }
        const int k = opt(b, c, &wl);
        if (k < 0) { r = k == -1 ? 0 : -ENOPROTOOPT; if (!r) { *v = 0; *vn = 4; } break; }
        if (k == 0x80 && wl == 0xffff) {
            unsigned short lg[2];
            int n4 = 4;
            r = (int)S(getsockopt, o->h, wl, k, L(lg), L(&n4)) ? wsa() : 0;
            if (!r) { v[0] = lg[0]; v[1] = lg[1]; *vn = 8; }
            break;
        }
        if (*vn >= 4) *v = 0; /* (Windows writes one byte of a flag) */
        r = (int)S(getsockopt, o->h, wl, k, d, e) ? wsa() : 0;
        if (!r && *vn == 1) *vn = 4;
        if (!r && k == 0x1007) *v = (int)-nerr(*v);
        break;
    }
    default: r = -ENOSYS;
    }
    __w_drop(o);
    return r;
}

/* ---- poll ---- */
struct lpfd { int fd; short ev, rev; };
long __w_poll(void *fds, long n, long ms)
{
    struct lpfd *p = fds;
    const long end = ms > 0 ? K0(GetTickCount64) + ms : 0;
    struct ofd *small[16], **o = small;
    struct wpfd wsmall[16], *w = wsmall;
    long ready = 0, spins = 0, ev = 0;
    if (n < 0 || n > NFD) return -EINVAL;
    if (n > 16) { o = __w_alloc((size_t)n * 8); w = __w_alloc((size_t)n * sizeof *w); if (!o || !w) return -ENOMEM; }
    int nsock = 0, nother = 0;
    long con = 0;
    for (long i = 0; i < n; i++) {
        o[i] = p[i].fd < 0 ? 0 : __w_fd(p[i].fd);
        if (o[i] && o[i]->kind == F_SOCK) { nsock++; start(); }
        else if (o[i] && (o[i]->kind == F_PIPE || o[i]->kind == F_FIFO)) nother++;
        else if (o[i] && o[i]->kind == F_CHAR && (p[i].ev & IN)) con = o[i]->h;
    }
    for (;;) {
        ready = 0;
        if (ev) K(ResetEvent, ev);
        for (long i = 0, k = 0; i < n; i++) if (o[i] && o[i]->kind == F_SOCK) w[k++] = (struct wpfd){o[i]->h, to_w(p[i].ev), 0};
        /* sockets alone: Windows can wait for them itself */
        long k = 0;
        if (nsock && !nother && !con && ms) { k = 100; if (ms > 0) { const long left = end - K0(GetTickCount64); if (left < k) k = left < 0 ? 0 : left; } }
        if (nsock) S(WSAPoll, L(w), nsock, k);
        for (long i = 0, q = 0; i < n; i++) {
            int r = 0;
            if (p[i].fd < 0) { p[i].rev = 0; continue; }
            if (!o[i]) r = NVAL;
            else switch (o[i]->kind) {
                case F_SOCK: r = from_w(w[q++].rev, p[i].ev); break;
                case F_PIPE: { const int s = __w_pipe_state(o[i]); r = s & (p[i].ev | ERR | HUP); break; }
                case F_FIFO: r = __w_fifo_state(o[i]) & (p[i].ev | ERR); break;
                case F_CHAR: {
                    U4 m;
                    r = p[i].ev & OUT;
                    if ((p[i].ev & IN) && (int)K(GetConsoleMode, o[i]->h, L(&m))) {
                        /* (moves of the mouse, keys going up: input of no use) */
                        struct { unsigned short type, p0; int down; unsigned short rep, vk, scan, ch; U4 st; } e;
                        U4 got = 0;
                        while ((int)K(PeekConsoleInputW, o[i]->h, L(&e), 1, L(&got)) && got && !(e.type == 1 && e.down && e.ch)) K(ReadConsoleInputW, o[i]->h, L(&e), 1, L(&got));
                        if (got) r |= IN;
                    } else r |= p[i].ev & IN;
                    break;
                }
                default: r = p[i].ev & (IN | OUT | 0x140);
            }
            p[i].rev = (short)r;
            ready += r != 0;
        }
        if (ready || !ms) break;
        if (__w_sig()) { ready = -EINTR; break; }
        long left = ms < 0 ? 1000 : end - K0(GetTickCount64);
        if (left <= 0) break;
        if (nsock && !nother && !con) continue;
        long h[2], nh = 0;
        if (nsock && (nother || con)) { /* the sockets wake it by an event */
            if (!ev) ev = K(CreateEventW, 0, 1, 0, 0);
            for (int q = 0; q < nsock; q++) S(WSAEventSelect, w[q].s, ev, 0x3f);
            struct wpfd *v = w;
            if ((int)S(WSAPoll, L(v), nsock, 0) > 0) continue;
            h[nh++] = ev;
        }
        if (con) h[nh++] = con;
        /* (nothing tells when a pipe has something: looked at again, soon at first) */
        if (nother) left = left < (spins < 50 ? 0 : 1) ? left : spins < 50 ? 0 : 1;
        spins++;
        if (nother && !left) { K0(SwitchToThread); if (nh && K(WaitForMultipleObjects, nh, L(h), 0, 0)) {} }
        else if (nother) { const struct timespec t = {0, spins < 500 ? 200000 : 1000000}; if (__w_sleep(&t) == -EINTR) { ready = -EINTR; break; } }
        else if (__w_wait(h, nh, left) == -EINTR) { ready = -EINTR; break; }
    }
    if (ev) { for (int q = 0; q < nsock; q++) S(WSAEventSelect, w[q].s, 0, 0); K(CloseHandle, ev); }
    for (long i = 0; i < n; i++) if (o[i]) __w_drop(o[i]);
    if (o != small) __w_free(o), __w_free(w);
    return ready;
}
long __w_select(long n, unsigned long *r, unsigned long *w, unsigned long *e, long ms)
{
    if (n < 0) return -EINVAL;
    if (n > 1024) n = 1024;
    struct lpfd *p = __w_alloc((size_t)(n + 1) * sizeof *p);
    long k = 0, c = 0;
    if (!p) return -ENOMEM;
#define ISSET(s, i) ((s) && ((s)[(i) >> 6] >> ((i) & 63) & 1))
    for (long i = 0; i < n; i++) {
        const int ev = (ISSET(r, i) ? IN : 0) | (ISSET(w, i) ? OUT : 0) | (ISSET(e, i) ? PRI : 0);
        if (ev) p[k++] = (struct lpfd){(int)i, (short)ev, 0};
    }
    long got = __w_poll(p, k, ms);
    if (got >= 0) for (long i = 0; i < k; i++) if (p[i].rev & NVAL) got = -EBADF;
    if (got >= 0) {
        unsigned long *const set[3] = {r, w, e};
        for (int s = 0; s < 3; s++) if (set[s]) for (long i = 0; i < (n + 63) / 64; i++) set[s][i] = 0;
        for (long i = 0; i < k; i++) {
            const int fd = p[i].fd;
            if (r && (p[i].ev & IN) && (p[i].rev & (IN | HUP | ERR))) r[fd >> 6] |= 1ul << (fd & 63), c++;
            if (w && (p[i].ev & OUT) && (p[i].rev & (OUT | ERR))) w[fd >> 6] |= 1ul << (fd & 63), c++;
            if (e && (p[i].ev & PRI) && (p[i].rev & PRI)) e[fd >> 6] |= 1ul << (fd & 63), c++;
        }
        got = c;
    }
    __w_free(p);
    return got;
}
