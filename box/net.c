/* The network and the kernel, to look at and to try (Linux):
     ip [-4|-6] [-br] addr|link|route [show [dev NAME]]      the interfaces, their addresses, the routes (read only)
     ifconfig [NAME]                                         the same as ifconfig lays it out
     ping [-c COUNT] [-i SECONDS] [-W SECONDS] [-q] HOST     ICMP echo
     nc [-l] [-p PORT] [-u] [-z] [-v] [-w SECONDS] [HOST] PORT   a TCP (or UDP) connection between the terminal and a port
     dmesg                                                   the kernel's messages
     mount [-t TYPE] [-o OPTIONS] SOURCE DIR | --bind A B, umount [-l] [-f] DIR; mount alone: what is mounted
     getent passwd|group|hosts [KEY...] */
#include "box.h"
#ifdef __linux__
#include <arpa/inet.h>
#include <grp.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/socket.h>

/* ---- ip, ifconfig */
typedef struct Iface {
    char name[32], mac[32], state[16];
    int index, mtu, type;
    unsigned flags;
    long long rxb, txb, rxp, txp;
} Iface;

static char *sys_net(const char *name, const char *what)
{
    char path[256], *t;
    size_t n;
    snprintf(path, sizeof path, "/sys/class/net/%s/%s", name, what);
    t = readfile(path, &n);
    if (!t)
        return xstrdup("");
    while (n && (t[n - 1] == '\n' || t[n - 1] == ' '))
        t[--n] = 0;
    return t;
}
static int iface_cmp(const void *a, const void *b) { return ((const Iface *)a)->index - ((const Iface *)b)->index; }
static Iface *ifaces(int *count)
{
    DIR *d = opendir("/sys/class/net");
    struct dirent *de;
    Iface *v = 0;
    int n = 0;
    if (!d)
        die("/sys/class/net: %s", strerror(errno));
    while ((de = readdir(d)) != 0) {
        Iface *f;
        char *t;
        if (de->d_name[0] == '.')
            continue;
        v = xrealloc(v, (size_t)(n + 1) * sizeof *v);
        f = &v[n++];
        memset(f, 0, sizeof *f);
        snprintf(f->name, sizeof f->name, "%s", de->d_name);
        t = sys_net(f->name, "ifindex"), f->index = atoi(t), free(t);
        t = sys_net(f->name, "mtu"), f->mtu = atoi(t), free(t);
        t = sys_net(f->name, "type"), f->type = atoi(t), free(t);
        t = sys_net(f->name, "flags"), f->flags = (unsigned)strtoul(t, 0, 0), free(t);
        t = sys_net(f->name, "address"), snprintf(f->mac, sizeof f->mac, "%s", t), free(t);
        t = sys_net(f->name, "operstate"), snprintf(f->state, sizeof f->state, "%s", t), free(t);
        t = sys_net(f->name, "statistics/rx_bytes"), f->rxb = atoll(t), free(t);
        t = sys_net(f->name, "statistics/tx_bytes"), f->txb = atoll(t), free(t);
        t = sys_net(f->name, "statistics/rx_packets"), f->rxp = atoll(t), free(t);
        t = sys_net(f->name, "statistics/tx_packets"), f->txp = atoll(t), free(t);
        for (t = f->state; *t; t++)
            *t = (char)toupper((unsigned char)*t);
    }
    closedir(d);
    qsort(v, (size_t)n, sizeof *v, iface_cmp);
    *count = n;
    return v;
}
static void flag_names(unsigned f, char *out, size_t n)
{
    static const struct { unsigned bit; const char *name; } names[] = {{IFF_LOOPBACK, "LOOPBACK"}, {IFF_BROADCAST, "BROADCAST"},
        {IFF_POINTOPOINT, "POINTOPOINT"}, {IFF_MULTICAST, "MULTICAST"}, {IFF_NOARP, "NOARP"}, {IFF_PROMISC, "PROMISC"}, {IFF_UP, "UP"},
        {0x10000, "LOWER_UP"}, {0, 0}};
    int i;
    out[0] = 0;
    for (i = 0; names[i].name; i++)
        if (f & names[i].bit)
            snprintf(out + strlen(out), n - strlen(out), "%s%s", out[0] ? "," : "", names[i].name);
}
/* the IPv4 address and prefix of an interface: 1 when it has one */
static int inet4_of(const char *name, char *addr, size_t n, int *prefix, char *brd, size_t bn)
{
    struct ifreq r;
    int s = socket(AF_INET, SOCK_DGRAM, 0), ok = 0;
    unsigned long m;
    if (s < 0)
        return 0;
    memset(&r, 0, sizeof r);
    snprintf(r.ifr_name, sizeof r.ifr_name, "%s", name);
    if (ioctl(s, SIOCGIFADDR, &r) == 0) {
        inet_ntop(AF_INET, &((struct sockaddr_in *)&r.ifr_addr)->sin_addr, addr, (socklen_t)n);
        ok = 1;
        *prefix = 32;
        if (ioctl(s, SIOCGIFNETMASK, &r) == 0) {
            m = ntohl(((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr);
            for (*prefix = 0; m & 0x80000000ul; m <<= 1)
                (*prefix)++;
        }
        brd[0] = 0;
        if (ioctl(s, SIOCGIFBRDADDR, &r) == 0 && ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr)
            inet_ntop(AF_INET, &((struct sockaddr_in *)&r.ifr_addr)->sin_addr, brd, (socklen_t)bn);
    }
    close(s);
    return ok;
}
/* the IPv6 addresses of an interface, one a call (k = 0, 1, ...): 0 when there are no more */
static int inet6_of(const char *name, int k, char *addr, size_t n, int *prefix, const char **scope)
{
    FILE *f = fopen("/proc/net/if_inet6", "r");
    char hex[64], dev[64];
    unsigned idx, plen, sc, fl;
    int found = 0;
    if (!f)
        return 0;
    while (fscanf(f, "%32s %x %x %x %x %31s", hex, &idx, &plen, &sc, &fl, dev) == 6) {
        if (strcmp(dev, name) || k-- > 0)
            continue;
        {
            unsigned char raw[16];
            int i;
            for (i = 0; i < 16; i++) {
                char b[3];
                b[0] = hex[2 * i], b[1] = hex[2 * i + 1], b[2] = 0;
                raw[i] = (unsigned char)strtoul(b, 0, 16);
            }
            inet_ntop(AF_INET6, raw, addr, (socklen_t)n);
        }
        *prefix = (int)plen;
        *scope = sc == 0x10 ? "host" : sc == 0x20 ? "link" : sc == 0x40 ? "site" : "global";
        found = 1;
        break;
    }
    fclose(f);
    return found;
}
static void routes(int v6)
{
    char line[512];
    FILE *f;
    if (!v6 && (f = fopen("/proc/net/route", "r")) != 0) {
        if (fgets(line, sizeof line, f)) {}
        while (fgets(line, sizeof line, f)) {
            char dev[64], a[64], g[64], src[64], brd[64];
            unsigned long dst, gw, mask;
            unsigned fl;
            int ref, use, metric, prefix = 0, p4;
            struct in_addr ia;
            if (sscanf(line, "%63s %lx %lx %x %d %d %d %lx", dev, &dst, &gw, &fl, &ref, &use, &metric, &mask) != 8)
                continue;
            for (mask = ntohl((unsigned)mask); mask & 0x80000000ul; mask <<= 1)
                prefix++;
            ia.s_addr = (in_addr_t)dst;
            inet_ntop(AF_INET, &ia, a, sizeof a);
            ia.s_addr = (in_addr_t)gw;
            inet_ntop(AF_INET, &ia, g, sizeof g);
            if (!dst && !prefix)
                printf("default");
            else if (prefix == 32)
                printf("%s", a);
            else
                printf("%s/%d", a, prefix);
            if (gw)
                printf(" via %s", g);
            printf(" dev %s", dev);
            if (!gw) {
                printf(" scope link");
                if (inet4_of(dev, src, sizeof src, &p4, brd, sizeof brd))
                    printf(" src %s", src);
            }
            if (metric)
                printf(" metric %d", metric);
            printf("\n");
        }
        fclose(f);
    }
    if (v6 && (f = fopen("/proc/net/ipv6_route", "r")) != 0) {
        while (fgets(line, sizeof line, f)) {
            char dh[64], sh[64], gh[64], dev[64], a[64];
            unsigned dl, sl, metric, ref, use, fl;
            unsigned char raw[16];
            int i;
            if (sscanf(line, "%32s %x %32s %x %32s %x %x %x %x %63s", dh, &dl, sh, &sl, gh, &metric, &ref, &use, &fl, dev) != 10)
                continue;
            if (!(fl & 1) || !strcmp(dev, "lo"))
                continue;
            for (i = 0; i < 16; i++) {
                char b[3];
                b[0] = dh[2 * i], b[1] = dh[2 * i + 1], b[2] = 0;
                raw[i] = (unsigned char)strtoul(b, 0, 16);
            }
            inet_ntop(AF_INET6, raw, a, sizeof a);
            if (dl)
                printf("%s/%u dev %s metric %u\n", a, dl, dev, metric);
            else
                printf("default dev %s metric %u\n", dev, metric);
        }
        fclose(f);
    }
}

int ip_main(int argc, char **argv)
{
    int i, only4 = 0, only6 = 0, brief = 0, n, k, p4, p6;
    const char *obj = 0, *dev = 0;
    Iface *v;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-4"))
            only4 = 1;
        else if (!strcmp(a, "-6"))
            only6 = 1;
        else if (!strcmp(a, "-br") || !strcmp(a, "-brief"))
            brief = 1;
        else if (!strcmp(a, "-c") || !strcmp(a, "-color") || !strcmp(a, "-o") || !strcmp(a, "-s") || !strcmp(a, "-d") || !strcmp(a, "-h")) {
        } else if (a[0] == '-')
            die("unknown option %s", a);
        else if (!obj)
            obj = a;
        else if (!strcmp(a, "show") || !strcmp(a, "list") || !strcmp(a, "ls") || !strcmp(a, "dev") || !strcmp(a, "get")) {
        } else if (!strcmp(a, "add") || !strcmp(a, "del") || !strcmp(a, "delete") || !strcmp(a, "set") || !strcmp(a, "change") ||
                   !strcmp(a, "replace") || !strcmp(a, "flush") || !strcmp(a, "up") || !strcmp(a, "down"))
            die("%s: this ip shows the interfaces, addresses and routes; it changes nothing", a);
        else
            dev = a;
    }
    if (!obj)
        die("usage: ip [-4|-6] [-br] addr|link|route [show [dev NAME]]");
    if (!strncmp(obj, "r", 1) && strncmp("route", obj, strlen(obj)) == 0) {
        if (!only6)
            routes(0);
        if (only6)
            routes(1);
        return 0;
    }
    if (strncmp("address", obj, strlen(obj)) && strncmp("link", obj, strlen(obj)))
        die("%s: this ip knows addr, link and route", obj);
    v = ifaces(&n);
    for (k = 0, i = 0; k < n; k++) {
        Iface *f = &v[k];
        char fl[160], a4[64], brd[64], a6[64];
        const char *scope, *kind = f->type == 772 ? "loopback" : f->type == 1 ? "ether" : f->type == 65534 ? "none" : "link";
        int j, link_only = obj[0] == 'l';
        if (dev && strcmp(dev, f->name))
            continue;
        i++;
        /* (-4, -6: only the interfaces that have such an address, as ip has it) */
        if (!link_only && ((only4 && !inet4_of(f->name, a4, sizeof a4, &p4, brd, sizeof brd)) || (only6 && !inet6_of(f->name, 0, a6, sizeof a6, &p6, &scope))))
            continue;
        flag_names(f->flags, fl, sizeof fl);
        if (brief) {
            printf("%-16s %-14s", f->name, f->state);
            if (link_only)
                printf(" %s <%s>", f->mac, fl);
            else {
                if (!only6 && inet4_of(f->name, a4, sizeof a4, &p4, brd, sizeof brd))
                    printf(" %s/%d", a4, p4);
                for (j = 0; !only4 && inet6_of(f->name, j, a6, sizeof a6, &p6, &scope); j++)
                    printf(" %s/%d", a6, p6);
            }
            printf("\n");
            continue;
        }
        printf("%d: %s: <%s> mtu %d state %s\n", f->index, f->name, fl, f->mtu, f->state);
        printf("    link/%s %s\n", kind, f->mac);
        if (link_only)
            continue;
        if (!only6 && inet4_of(f->name, a4, sizeof a4, &p4, brd, sizeof brd)) {
            printf("    inet %s/%d", a4, p4);
            if (brd[0] && !(f->flags & IFF_LOOPBACK))
                printf(" brd %s", brd);
            printf(" scope %s %s\n", f->flags & IFF_LOOPBACK ? "host" : "global", f->name);
        }
        for (j = 0; !only4 && inet6_of(f->name, j, a6, sizeof a6, &p6, &scope); j++)
            printf("    inet6 %s/%d scope %s\n", a6, p6, scope);
    }
    if (dev && !i) {
        warn("Device \"%s\" does not exist.", dev);
        return 1;
    }
    return 0;
}

int ifconfig_main(int argc, char **argv)
{
    int n, k, p4, p6, j, shown = 0;
    const char *dev = 0, *scope;
    Iface *v;
    for (k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "-a"))
            continue;
        if (dev || argv[k][0] == '-')
            die("this ifconfig shows the interfaces; it changes nothing");
        dev = argv[k];
    }
    v = ifaces(&n);
    for (k = 0; k < n; k++) {
        Iface *f = &v[k];
        char fl[160], a4[64], brd[64], a6[64];
        if (dev && strcmp(dev, f->name))
            continue;
        shown++;
        flag_names(f->flags & 0xffff, fl, sizeof fl);
        printf("%s: flags=%u<%s>  mtu %d\n", f->name, f->flags & 0xffff, fl, f->mtu);
        if (inet4_of(f->name, a4, sizeof a4, &p4, brd, sizeof brd)) {
            unsigned long m = p4 ? 0xfffffffful << (32 - p4) & 0xfffffffful : 0;
            printf("        inet %s  netmask %lu.%lu.%lu.%lu", a4, m >> 24, m >> 16 & 255, m >> 8 & 255, m & 255);
            if (brd[0] && !(f->flags & IFF_LOOPBACK))
                printf("  broadcast %s", brd);
            printf("\n");
        }
        for (j = 0; inet6_of(f->name, j, a6, sizeof a6, &p6, &scope); j++)
            printf("        inet6 %s  prefixlen %d  scopeid <%s>\n", a6, p6, scope);
        if (f->type == 1)
            printf("        ether %s\n", f->mac);
        else if (f->type == 772)
            printf("        loop  (Local Loopback)\n");
        printf("        RX packets %lld  bytes %lld\n        TX packets %lld  bytes %lld\n\n", f->rxp, f->rxb, f->txp, f->txb);
    }
    if (dev && !shown) {
        warn("%s: no such interface", dev);
        return 1;
    }
    return 0;
}

/* ---- ping */
static volatile int ping_stop;
static void on_int(int s)
{
    (void)s;
    ping_stop = 1;
}
static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}
static unsigned csum16(const unsigned char *p, size_t n)
{
    unsigned long s = 0;
    size_t i;
    for (i = 0; i + 1 < n; i += 2)
        s += (unsigned long)p[i] << 8 | p[i + 1];
    if (n & 1)
        s += (unsigned long)p[n - 1] << 8;
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    return (unsigned)(~s & 0xffff);
}
int ping_main(int argc, char **argv)
{
    int i, count = -1, quiet = 0, s, raw = 0, v6, seq, sent = 0, got = 0, size = 56;
    double every = 1, wait_s = 1, tmin = 1e18, tmax = 0, tsum = 0, t0;
    const char *host = 0;
    struct addrinfo hints, *ai;
    char addr[64];
    struct sigaction sa;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-')
            host = a;
        else if (!strncmp(a, "-c", 2))
            count = atoi(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "1");
        else if (!strncmp(a, "-i", 2))
            every = atof(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "1");
        else if (!strncmp(a, "-W", 2))
            wait_s = atof(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "1");
        else if (!strncmp(a, "-w", 2))
            count = (int)atof(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "1");
        else if (!strncmp(a, "-s", 2))
            size = atoi(a[2] ? a + 2 : i + 1 < argc ? argv[++i] : "56");
        else if (!strcmp(a, "-q"))
            quiet = 1;
        else if (strcmp(a, "-n") && strcmp(a, "-4") && strcmp(a, "-6"))
            die("unknown option %s (-c COUNT, -i SECONDS, -W SECONDS, -s SIZE, -q are here)", a);
    }
    if (!host)
        die("usage: ping [-c COUNT] [-i SECONDS] [-W SECONDS] [-q] HOST");
    if (size < 8)
        size = 8;
    if (size > 1400)
        size = 1400;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, 0, &hints, &ai) != 0 || !ai) {
        warn("%s: the name is not known", host);
        return 2;
    }
    v6 = ai->ai_family == AF_INET6;
    if (v6)
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr, addr, sizeof addr);
    else
        inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr, addr, sizeof addr);
    s = socket(ai->ai_family, SOCK_DGRAM, v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP);
    if (s < 0) {
        s = socket(ai->ai_family, SOCK_RAW, v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP);
        raw = 1;
    }
    if (s < 0)
        die("no socket for ICMP: %s (the kernel lets a user ping when net.ipv4.ping_group_range has the user's group; root may always)",
            strerror(errno));
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_int;
    sigaction(SIGINT, &sa, 0);
    printf("PING %s (%s) %d bytes of data.\n", host, addr, size);
    t0 = now_ms();
    for (seq = 1; !ping_stop && (count < 0 || seq <= count); seq++) {
        unsigned char pkt[1500], in[2048];
        double sent_at, left;
        unsigned c;
        int answered = 0;
        memset(pkt, 0, sizeof pkt);
        pkt[0] = (unsigned char)(v6 ? 128 : 8);
        pkt[4] = (unsigned char)(getpid() >> 8), pkt[5] = (unsigned char)getpid();
        pkt[6] = (unsigned char)(seq >> 8), pkt[7] = (unsigned char)seq;
        for (i = 8; i < size + 8; i++)
            pkt[i] = (unsigned char)i;
        if (!v6) {
            c = csum16(pkt, (size_t)size + 8);
            pkt[2] = (unsigned char)(c >> 8), pkt[3] = (unsigned char)c;
        }
        sent_at = now_ms();
        if (sendto(s, pkt, (size_t)size + 8, 0, ai->ai_addr, ai->ai_addrlen) < 0) {
            warn("%s: %s", host, strerror(errno));
            if (errno != EINTR)
                sent++;
        } else
            sent++;
        while (!ping_stop && (left = sent_at + wait_s * 1000 - now_ms()) > 0) {
            struct pollfd pf;
            long r;
            unsigned char *m = in;
            pf.fd = s, pf.events = POLLIN, pf.revents = 0;
            if (poll(&pf, 1, (int)left + 1) <= 0)
                continue;
            r = recv(s, in, sizeof in, 0);
            if (r < 8)
                continue;
            if (raw && !v6) { /* the IP header comes too */
                size_t hl = (size_t)(in[0] & 15) * 4;
                if ((size_t)r < hl + 8)
                    continue;
                m = in + hl, r -= (long)hl;
            }
            if (m[0] != (v6 ? 129 : 0) || (m[6] << 8 | m[7]) != (seq & 0xffff))
                continue;
            if (raw && (m[4] << 8 | m[5]) != (getpid() & 0xffff))
                continue;
            {
                double ms = now_ms() - sent_at;
                got++, answered = 1;
                tsum += ms;
                if (ms < tmin)
                    tmin = ms;
                if (ms > tmax)
                    tmax = ms;
                if (!quiet)
                    printf("%ld bytes from %s: icmp_seq=%d time=%.3f ms\n", r, addr, seq, ms);
            }
            break;
        }
        if (!answered && !quiet && !ping_stop)
            printf("no answer from %s: icmp_seq=%d\n", addr, seq);
        fflush(stdout);
        if (count < 0 || seq < count) {
            double until = sent_at + every * 1000;
            while (!ping_stop && now_ms() < until)
                poll(0, 0, (int)(until - now_ms()) + 1);
        }
    }
    printf("\n--- %s ping statistics ---\n%d packets transmitted, %d received, %d%% packet loss, time %.0fms\n", host, sent, got,
           sent ? (sent - got) * 100 / sent : 0, now_ms() - t0);
    if (got)
        printf("rtt min/avg/max = %.3f/%.3f/%.3f ms\n", tmin, tsum / got, tmax);
    return got ? 0 : 1;
}

/* ---- nc */
int nc_main(int argc, char **argv)
{
    int i, listen_mode = 0, udp = 0, scan = 0, verbose = 0, s = -1, nops = 0, in_open = 1, sock_open = 1, e;
    double timeout = -1;
    const char *lport = 0, *ops[2];
    struct addrinfo hints, *ai, *a;
    char *buf = xmalloc(65536);
    for (i = 1; i < argc; i++) {
        const char *x = argv[i], *p;
        if (x[0] != '-' || !x[1]) {
            if (nops < 2)
                ops[nops++] = x;
            continue;
        }
        for (p = x + 1; *p; p++) {
            if (*p == 'l')
                listen_mode = 1;
            else if (*p == 'u')
                udp = 1;
            else if (*p == 'z')
                scan = 1;
            else if (*p == 'v')
                verbose = 1;
            else if (*p == 'n' || *p == 'k' || *p == '4' || *p == '6' || *p == 'N' || *p == 'q') {
            } else if (*p == 'p' || *p == 'w') {
                const char *v = p[1] ? p + 1 : i + 1 < argc ? argv[++i] : 0;
                if (!v)
                    die("option -%c needs an argument", *p);
                if (*p == 'p')
                    lport = v;
                else
                    timeout = atof(v);
                break;
            } else
                die("unknown option -%c (-l, -p PORT, -u, -z, -v, -w SECONDS are here)", *p);
        }
    }
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = udp ? SOCK_DGRAM : SOCK_STREAM;
    signal(SIGPIPE, SIG_IGN);
    if (listen_mode) {
        const char *port = lport ? lport : nops ? ops[nops - 1] : 0;
        int one = 1, ls;
        if (!port)
            die("usage: nc -l [-p] PORT");
        hints.ai_flags = AI_PASSIVE;
        hints.ai_family = AF_INET;
        if ((e = getaddrinfo(nops == 2 ? ops[0] : 0, port, &hints, &ai)) != 0 || !ai)
            die("%s: not a port to listen on", port);
        ls = socket(ai->ai_family, ai->ai_socktype, 0);
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (ls < 0 || bind(ls, ai->ai_addr, ai->ai_addrlen) < 0)
            die("port %s: %s", port, strerror(errno));
        if (udp)
            s = ls;
        else {
            if (listen(ls, 1) < 0)
                die("listen: %s", strerror(errno));
            if (verbose)
                fprintf(stderr, "nc: listening on port %s\n", port);
            if ((s = accept(ls, 0, 0)) < 0)
                die("accept: %s", strerror(errno));
            close(ls);
            if (verbose)
                fprintf(stderr, "nc: a connection came\n");
        }
    } else {
        if (nops < 2)
            die("usage: nc [-u] [-z] [-v] [-w SECONDS] HOST PORT   or   nc -l [-p] PORT");
        if (getaddrinfo(ops[0], ops[1], &hints, &ai) != 0 || !ai) {
            warn("%s: the name or the port is not known", ops[0]);
            return 1;
        }
        for (a = ai; a; a = a->ai_next) {
            int fl;
            if ((s = socket(a->ai_family, a->ai_socktype, 0)) < 0)
                continue;
            fl = fcntl(s, F_GETFL);
            if (timeout > 0)
                fcntl(s, F_SETFL, fl | O_NONBLOCK);
            if (connect(s, a->ai_addr, a->ai_addrlen) == 0) {
                fcntl(s, F_SETFL, fl);
                break;
            }
            if (errno == EINPROGRESS) {
                struct pollfd pf;
                socklen_t el = sizeof e;
                pf.fd = s, pf.events = POLLOUT, pf.revents = 0;
                e = ETIMEDOUT;
                if (poll(&pf, 1, (int)(timeout * 1000)) > 0)
                    getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &el);
                if (!e) {
                    fcntl(s, F_SETFL, fl);
                    break;
                }
                errno = e;
            }
            e = errno;
            close(s);
            s = -1;
            errno = e;
        }
        if (s < 0) {
            if (verbose || !scan)
                warn("%s port %s: %s", ops[0], ops[1], strerror(errno));
            return 1;
        }
        if (verbose)
            fprintf(stderr, "nc: connected to %s port %s\n", ops[0], ops[1]);
        if (scan)
            return 0;
    }
    /* the terminal and the port, each to the other, until the port closes (or, the input ended, nothing comes for -w) */
    for (;;) {
        struct pollfd pf[2];
        long r;
        struct sockaddr_storage from;
        socklen_t fl = sizeof from;
        pf[0].fd = sock_open ? s : -1, pf[0].events = POLLIN, pf[0].revents = 0;
        pf[1].fd = in_open ? 0 : -1, pf[1].events = POLLIN, pf[1].revents = 0;
        r = poll(pf, 2, timeout > 0 ? (int)(timeout * 1000) : -1);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        if (pf[0].revents) {
            r = udp && listen_mode ? recvfrom(s, buf, 65536, 0, (struct sockaddr *)&from, &fl) : read(s, buf, 65536);
            if (r <= 0) {
                /* the other side says no more: what is still to be sent to it goes on */
                sock_open = 0;
                if (!in_open || r < 0)
                    break;
                continue;
            }
            if (udp && listen_mode)
                connect(s, (struct sockaddr *)&from, fl); /* (answers go to who spoke) */
            if (write(1, buf, (size_t)r) != r)
                break;
        }
        if (pf[1].revents) {
            r = read(0, buf, 65536);
            if (r <= 0) {
                in_open = 0;
                if (!udp)
                    shutdown(s, SHUT_WR);
                if ((udp && !listen_mode && timeout <= 0) || !sock_open)
                    break;
                continue;
            }
            if (write(s, buf, (size_t)r) != r)
                break;
        }
    }
    close(s);
    return 0;
}

/* ---- dmesg */
int dmesg_main(int argc, char **argv)
{
    int n = klogctl(10, 0, 0), i, raw = 0;
    char *buf;
    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-r") || !strcmp(argv[i], "--raw"))
            raw = 1;
        else if (strcmp(argv[i], "-T") && strcmp(argv[i], "-H") && strncmp(argv[i], "--color", 7) && strcmp(argv[i], "-k"))
            die("unknown option %s", argv[i]);
    if (n < 0)
        n = 1 << 20;
    buf = xmalloc((size_t)n + 1);
    n = klogctl(3, buf, n);
    if (n < 0) {
        warn("the kernel's messages cannot be read: %s%s", strerror(errno),
             errno == EPERM ? " (in a container, or as a user under kernel.dmesg_restrict, they are kept from this process)" : "");
        return 1;
    }
    buf[n] = 0;
    for (i = 0; i < n;) {
        char *e = memchr(buf + i, '\n', (size_t)(n - i));
        int len = e ? (int)(e - (buf + i)) : n - i, at = i;
        if (!raw && buf[at] == '<') { /* the priority is not shown */
            char *c = memchr(buf + at, '>', (size_t)len);
            if (c)
                at = (int)(c - buf) + 1;
        }
        fwrite(buf + at, 1, (size_t)(i + len - at), stdout);
        putchar('\n');
        i += len + 1;
    }
    return 0;
}

/* ---- mount, umount */
int mount_main(int argc, char **argv)
{
    static const struct { const char *name; unsigned long set, clear; } opts[] = {
        {"ro", MS_RDONLY, 0}, {"rw", 0, MS_RDONLY}, {"nosuid", MS_NOSUID, 0}, {"suid", 0, MS_NOSUID}, {"nodev", MS_NODEV, 0},
        {"dev", 0, MS_NODEV}, {"noexec", MS_NOEXEC, 0}, {"exec", 0, MS_NOEXEC}, {"remount", MS_REMOUNT, 0}, {"bind", MS_BIND, 0},
        {"rbind", MS_BIND | MS_REC, 0}, {"noatime", MS_NOATIME, 0}, {"relatime", MS_RELATIME, 0}, {"sync", MS_SYNCHRONOUS, 0},
        {"defaults", 0, 0}, {0, 0, 0}};
    int i, nops = 0, k;
    const char *type = 0, *ops[2];
    unsigned long flags = 0;
    Buf data;
    memset(&data, 0, sizeof data);
    if (!strcmp(argv[0], "umount")) {
        int fl = 0, st = 0, any = 0;
        for (i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "-l"))
                fl |= 2;
            else if (!strcmp(argv[i], "-f"))
                fl |= 1;
            else if (argv[i][0] == '-')
                die("unknown option %s", argv[i]);
            else {
                any = 1;
                if (umount2(argv[i], fl) < 0) {
                    warn("%s: %s", argv[i], strerror(errno));
                    st = 1;
                }
            }
        }
        if (!any)
            die("usage: umount [-l] [-f] DIR...");
        return st;
    }
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') {
            if (nops < 2)
                ops[nops++] = a;
        } else if (!strcmp(a, "-t") && i + 1 < argc)
            type = argv[++i];
        else if (!strcmp(a, "--bind"))
            flags |= MS_BIND;
        else if (!strcmp(a, "--rbind"))
            flags |= MS_BIND | MS_REC;
        else if (!strcmp(a, "-r"))
            flags |= MS_RDONLY;
        else if (!strcmp(a, "-o") && i + 1 < argc) {
            char *o = xstrdup(argv[++i]), *t;
            for (t = strtok(o, ","); t; t = strtok(0, ",")) {
                for (k = 0; opts[k].name && strcmp(opts[k].name, t); k++) {}
                if (opts[k].name)
                    flags = (flags | opts[k].set) & ~opts[k].clear;
                else {
                    if (data.n)
                        bputc(&data, ',');
                    bputs(&data, t);
                }
            }
        } else if (strcmp(a, "-a") && strcmp(a, "-v") && strcmp(a, "-n"))
            die("unknown option %s", a);
    }
    if (!nops) {
        char *t = readfile("/proc/self/mounts", 0), *l, *nx;
        if (!t)
            die("/proc/self/mounts: %s", strerror(errno));
        for (l = t; *l; l = nx) {
            char src[1024], dir[1024], ty[64], op[1024];
            nx = strchr(l, '\n');
            nx = nx ? nx + 1 : l + strlen(l);
            if (sscanf(l, "%1023s %1023s %63s %1023s", src, dir, ty, op) == 4 && (!type || !strcmp(type, ty)))
                printf("%s on %s type %s (%s)\n", src, dir, ty, op);
        }
        return 0;
    }
    if (nops == 1 && (flags & MS_REMOUNT))
        ops[1] = ops[0], ops[0] = "none", nops = 2;
    if (nops != 2)
        die("usage: mount [-t TYPE] [-o OPTIONS] SOURCE DIR   (mount --bind A B; mount -o remount,ro DIR; mount: what is mounted)");
    if (!type && !(flags & (MS_BIND | MS_REMOUNT)))
        die("%s: of what type is it? (-t ext4, -t tmpfs, -t proc, ...: this mount does not guess)", ops[0]);
    if (mount(ops[0], ops[1], type ? type : "", flags, data.n ? bstr(&data) : 0) < 0) {
        warn("%s on %s: %s", ops[0], ops[1], strerror(errno));
        return 32;
    }
    return 0;
}

/* ---- getent */
static void put_passwd(const struct passwd *p)
{
    printf("%s:%s:%u:%u:%s:%s:%s\n", p->pw_name, p->pw_passwd ? p->pw_passwd : "x", (unsigned)p->pw_uid, (unsigned)p->pw_gid,
           p->pw_gecos ? p->pw_gecos : "", p->pw_dir ? p->pw_dir : "", p->pw_shell ? p->pw_shell : "");
}
static void put_group(const struct group *g)
{
    int i;
    printf("%s:%s:%u:", g->gr_name, g->gr_passwd ? g->gr_passwd : "x", (unsigned)g->gr_gid);
    for (i = 0; g->gr_mem && g->gr_mem[i]; i++)
        printf("%s%s", i ? "," : "", g->gr_mem[i]);
    printf("\n");
}
int getent_main(int argc, char **argv)
{
    int i, st = 0;
    const char *db = argc > 1 ? argv[1] : "";
    if (argc < 2)
        die("usage: getent passwd|group|hosts [KEY...]");
    if (!strcmp(db, "passwd")) {
        struct passwd *p;
        if (argc == 2)
            while ((p = getpwent()) != 0)
                put_passwd(p);
        for (i = 2; i < argc; i++) {
            char *e;
            long id = strtol(argv[i], &e, 10);
            p = *e || !argv[i][0] ? getpwnam(argv[i]) : getpwuid((uid_t)id);
            if (p)
                put_passwd(p);
            else
                st = 2;
        }
    } else if (!strcmp(db, "group")) {
        struct group *g;
        if (argc == 2)
            while ((g = getgrent()) != 0)
                put_group(g);
        for (i = 2; i < argc; i++) {
            char *e;
            long id = strtol(argv[i], &e, 10);
            g = *e || !argv[i][0] ? getgrnam(argv[i]) : getgrgid((gid_t)id);
            if (g)
                put_group(g);
            else
                st = 2;
        }
    } else if (!strcmp(db, "hosts") || !strcmp(db, "ahosts") || !strcmp(db, "ahostsv4") || !strcmp(db, "ahostsv6")) {
        if (argc == 2) {
            char *t = readfile("/etc/hosts", 0), *l, *nx;
            for (l = t; l && *l; l = nx) {
                nx = strchr(l, '\n');
                if (nx)
                    *nx++ = 0;
                else
                    nx = l + strlen(l);
                l += strspn(l, " \t");
                if (*l && *l != '#')
                    puts(l);
            }
        }
        for (i = 2; i < argc; i++) {
            struct addrinfo hints, *ai, *a;
            memset(&hints, 0, sizeof hints);
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_family = !strcmp(db, "ahostsv4") ? AF_INET : !strcmp(db, "ahostsv6") ? AF_INET6 : AF_UNSPEC;
            if (getaddrinfo(argv[i], 0, &hints, &ai) != 0 || !ai) {
                st = 2;
                continue;
            }
            for (a = ai; a; a = a->ai_next) {
                char addr[64];
                if (a->ai_family == AF_INET6)
                    inet_ntop(AF_INET6, &((struct sockaddr_in6 *)a->ai_addr)->sin6_addr, addr, sizeof addr);
                else
                    inet_ntop(AF_INET, &((struct sockaddr_in *)a->ai_addr)->sin_addr, addr, sizeof addr);
                printf("%-15s %s\n", addr, argv[i]);
                if (!strcmp(db, "hosts"))
                    break;
            }
        }
    } else {
        warn("%s: this getent knows passwd, group and hosts", db);
        return 1;
    }
    return st;
}
#else
static int net_not_here(const char *name)
{
    fprintf(stderr, "%s: this tool is for Linux\n", name);
    return 2;
}
int ip_main(int argc, char **argv) { (void)argc; return net_not_here(argv[0]); }
int ifconfig_main(int argc, char **argv) { (void)argc; return net_not_here(argv[0]); }
int ping_main(int argc, char **argv) { (void)argc; return net_not_here(argv[0]); }
int nc_main(int argc, char **argv) { (void)argc; return net_not_here(argv[0]); }
int dmesg_main(int argc, char **argv) { (void)argc; return net_not_here(argv[0]); }
int mount_main(int argc, char **argv) { (void)argc; return net_not_here(argv[0]); }
int getent_main(int argc, char **argv) { (void)argc; return net_not_here(argv[0]); }
#endif
