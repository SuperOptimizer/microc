#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

long __now(void);
long __cputime(void);

void __assert_fail(const char *expr, const char *file, int line)
{
    fprintf(stderr, "%s:%d: assertion failed: %s\n", file, line, expr);
    fflush(0);
    abort();
}

/* ---- locale: only the "C" locale exists ---- */

char *setlocale(int category, const char *locale)
{
    (void)category;
    if (!locale || !*locale || strcmp(locale, "C") == 0)
        return "C";
    return 0;
}

struct lconv *localeconv(void)
{
    static struct lconv lc = { ".", "", "", "", "", "", "", "", "", "", 127, 127, 127, 127, 127, 127, 127, 127 };
    return &lc;
}

/* ---- time ---- */

time_t time(time_t *t)
{
    time_t now = __now() / 1000000L;
    if (t)
        *t = now;
    return now;
}

clock_t clock(void)
{
    return __cputime();
}

double difftime(time_t a, time_t b)
{
    return (double)(a - b);
}

static int leap(long y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

/* The calendar fields of a time (UTC), into a place of the caller's. */
struct tm *__gmtime_r(const time_t *t, struct tm *out)
{
    long days = *t / 86400, rem = *t % 86400, y = 1970;
    int m;
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    out->tm_hour = (int)(rem / 3600);
    out->tm_min = (int)(rem % 3600 / 60);
    out->tm_sec = (int)(rem % 60);
    out->tm_wday = (int)((days % 7 + 11) % 7);
    while (days < 0) {
        y--;
        days += leap(y) ? 366 : 365;
    }
    while (days >= (leap(y) ? 366 : 365)) {
        days -= leap(y) ? 366 : 365;
        y++;
    }
    out->tm_year = (int)(y - 1900);
    out->tm_yday = (int)days;
    for (m = 0; m < 12; m++) {
        int n = mdays[m] + (m == 1 && leap(y));
        if (days < n)
            break;
        days -= n;
    }
    out->tm_mon = m;
    out->tm_mday = (int)days + 1;
    out->tm_isdst = 0;
#ifdef __MCC_TM_ZONE
    out->tm_gmtoff = 0;
    out->tm_zone = "UTC";
#endif
    return out;
}

struct tm *gmtime(const time_t *t)
{
    static struct tm tm;
    return __gmtime_r(t, &tm);
}

/* ---- the local time zone: what TZ says in POSIX's form, "EST5EDT,M3.2.0,M11.1.0", "<+0330>-3:30", "UTC0";
   anything else (no TZ, a name of the zone database, which is not here) is UTC ---- */

struct tzrule {
    int kind, m, w, d; /* 'M': month, week, day of week; 'J': day 1..365, no leap day; 0: day 0..365 */
    long at;           /* seconds after midnight, local */
};
struct tzone {
    char name[2][12];
    long off[2]; /* seconds east of UTC: standard, summer */
    int dst;
    struct tzrule r[2];
};

static const char *tz_name(const char *s, char *out)
{
    int n = 0;
    if (*s == '<') {
        for (s++; *s && *s != '>'; s++)
            if (n < 11)
                out[n++] = *s;
        if (*s != '>')
            return 0;
        s++;
    } else {
        for (; (*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z'); s++)
            if (n < 11)
                out[n++] = *s;
    }
    out[n] = 0;
    return n >= 3 ? s : 0;
}

static const char *tz_num(const char *s, long *out)
{
    long v = 0;
    if (*s < '0' || *s > '9')
        return 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    *out = v;
    return s;
}

/* [+-]hh[:mm[:ss]] in seconds */
static const char *tz_time(const char *s, long *out)
{
    long h, m = 0, sec = 0;
    int neg = 0;
    if (*s == '-' || *s == '+')
        neg = *s++ == '-';
    if (!(s = tz_num(s, &h)))
        return 0;
    if (*s == ':') {
        if (!(s = tz_num(s + 1, &m)))
            return 0;
        if (*s == ':' && !(s = tz_num(s + 1, &sec)))
            return 0;
    }
    *out = h * 3600 + m * 60 + sec;
    if (neg)
        *out = -*out;
    return s;
}

static const char *tz_rule(const char *s, struct tzrule *r)
{
    long v;
    r->at = 7200;
    if (*s == 'M') {
        r->kind = 'M';
        if (!(s = tz_num(s + 1, &v)) || *s != '.' || v < 1 || v > 12)
            return 0;
        r->m = (int)v;
        if (!(s = tz_num(s + 1, &v)) || *s != '.' || v < 1 || v > 5)
            return 0;
        r->w = (int)v;
        if (!(s = tz_num(s + 1, &v)) || v > 6)
            return 0;
        r->d = (int)v;
    } else {
        r->kind = 0;
        if (*s == 'J') {
            r->kind = 'J';
            s++;
        }
        if (!(s = tz_num(s, &v)) || v > 365)
            return 0;
        r->d = (int)v;
    }
    if (*s == '/' && !(s = tz_time(s + 1, &r->at)))
        return 0;
    return s;
}

/* The rule a zone file ends with (the POSIX TZ string after its tables: what holds from the last change on), for the machine's own
   zone, /etc/localtime, when TZ is not set, and for TZ=Area/City. Kept from one call to the next while TZ stays what it was. */
static const char *tz_from_file(const char *name)
{
    static char key[80], rule[80];
    static int have;
    char path[160], tail[128];
    FILE *f;
    long n, i, end;
    if (have && !strncmp(key, name ? name : "", sizeof key - 1) && strlen(name ? name : "") < sizeof key)
        return *rule ? rule : 0;
    have = 1;
    key[0] = 0;
    strncat(key, name ? name : "", sizeof key - 1); /* (no snprintf: the C89 flavour of <stdio.h> does not declare it) */
    rule[0] = 0;
    if (name && (strstr(name, "..") || strlen(name) > 100))
        return 0;
    if (!name)
        strcpy(path, "/etc/localtime");
    else {
        strcpy(path, name[0] == '/' ? "" : "/usr/share/zoneinfo/");
        strcat(path, name); /* (at most 100 characters: checked above) */
    }
    if (!(f = fopen(path, "rb")))
        return 0;
    if (fseek(f, 0, SEEK_END) == 0 && (end = ftell(f)) > 44) {
        long from = end > (long)sizeof tail ? end - (long)sizeof tail : 0;
        fseek(f, from, SEEK_SET);
        n = (long)fread(tail, 1, (size_t)(end - from), f);
        if (n > 2 && tail[n - 1] == '\n') {
            for (i = n - 2; i >= 0 && tail[i] != '\n'; i--) {}
            if (i >= 0 && n - 2 - i < (long)sizeof rule) {
                memcpy(rule, tail + i + 1, (size_t)(n - 2 - i));
                rule[n - 2 - i] = 0;
            }
        }
    }
    fclose(f);
    return *rule ? rule : 0;
}

static int tz_get(struct tzone *z)
{
    const char *s = getenv("TZ");
    long v;
    memset(z, 0, sizeof *z);
    strcpy(z->name[0], "UTC");
    strcpy(z->name[1], "UTC");
    if (!s)
        s = tz_from_file(0);
    else if (*s) {
        /* Area/City (or :Area/City, or a path): a zone file; anything with a digit or a comma in it is a rule as written */
        const char *t = *s == ':' ? s + 1 : s, *q;
        int plain = *t != 0;
        for (q = t; *q; q++)
            if ((*q >= '0' && *q <= '9') || *q == ',' || *q == '<')
                plain = 0;
        if (plain && (strchr(t, '/') || *s == ':') && (q = tz_from_file(t)) != 0)
            s = q;
    }
    if (!s || !*s)
        return 0;
    if (*s == ':')
        s++;
    if (!(s = tz_name(s, z->name[0])) || !(s = tz_time(s, &v)))
        goto utc;
    z->off[0] = -v;
    if (!*s)
        return 1;
    if (!(s = tz_name(s, z->name[1])))
        goto utc;
    z->off[1] = z->off[0] + 3600;
    if (*s && *s != ',') {
        if (!(s = tz_time(s, &v)))
            goto utc;
        z->off[1] = -v;
    }
    if (*s == ',') {
        if (!(s = tz_rule(s + 1, &z->r[0])) || *s != ',' || !(s = tz_rule(s + 1, &z->r[1])) || *s)
            goto utc;
    } else {
        tz_rule("M3.2.0", &z->r[0]);
        tz_rule("M11.1.0", &z->r[1]);
    }
    z->dst = 1;
    return 1;
utc:
    memset(z, 0, sizeof *z);
    strcpy(z->name[0], "UTC");
    strcpy(z->name[1], "UTC");
    return 0;
}

static long days_to_year(long y)
{
    long k, days = 0;
    for (k = 1970; k < y; k++)
        days += leap(k) ? 366 : 365;
    for (k = y; k < 1970; k++)
        days -= leap(k) ? 366 : 365;
    return days;
}

/* when a rule changes the clock in year y: seconds since 1970 of that moment, read on the local clock before it */
static long tz_when(const struct tzrule *r, long y)
{
    long day = days_to_year(y), d;
    int m;
    if (r->kind == 'J')
        d = r->d - 1 + (leap(y) && r->d > 59);
    else if (r->kind == 0)
        d = r->d;
    else {
        long first, wd;
        d = 0;
        for (m = 0; m < r->m - 1; m++)
            d += mdays[m] + (m == 1 && leap(y));
        first = ((day + d) % 7 + 11) % 7; /* the weekday of the month's first day */
        wd = (r->d - first + 7) % 7 + 7 * (r->w - 1);
        if (wd >= mdays[r->m - 1] + (r->m == 2 && leap(y)))
            wd -= 7;
        d += wd;
    }
    return (day + d) * 86400L + r->at;
}

/* is summer time in force at t (UTC)? */
static int tz_isdst(const struct tzone *z, time_t t)
{
    struct tm tm;
    time_t lt = t + z->off[0];
    long y, a, b;
    if (!z->dst)
        return 0;
    __gmtime_r(&lt, &tm);
    y = tm.tm_year + 1900L;
    a = tz_when(&z->r[0], y) - z->off[0];
    b = tz_when(&z->r[1], y) - z->off[1];
    return a < b ? t >= a && t < b : !(t >= b && t < a);
}

struct tm *__localtime_r(const time_t *t, struct tm *out)
{
    static char names[2][12];
    struct tzone z;
    time_t lt;
    int d;
    tz_get(&z);
    d = tz_isdst(&z, *t);
    lt = *t + z.off[d];
    __gmtime_r(&lt, out);
    out->tm_isdst = d;
#ifdef __MCC_TM_ZONE
    out->tm_gmtoff = z.off[d];
    strcpy(names[d], z.name[d]);
    out->tm_zone = names[d];
#else
    (void)names;
#endif
    return out;
}

/* what tzset() publishes: the two names and the standard offset, west of UTC */
void __tz_names(char **names, long *west, int *dst)
{
    static char keep[2][12];
    struct tzone z;
    tz_get(&z);
    strcpy(keep[0], z.name[0]);
    strcpy(keep[1], z.name[z.dst]);
    names[0] = keep[0];
    names[1] = keep[1];
    *west = -z.off[0];
    *dst = z.dst;
}

struct tm *localtime(const time_t *t)
{
    static struct tm tm;
    return __localtime_r(t, &tm);
}

/* The time that calendar fields name, taken as UTC; the fields are put in range. */
time_t __timegm(struct tm *tm)
{
    long y = tm->tm_year + 1900L, days = 0, k;
    int m;
    time_t t;
    y += tm->tm_mon / 12;
    m = tm->tm_mon % 12;
    if (m < 0) {
        m += 12;
        y--;
    }
    days = days_to_year(y);
    for (k = 0; k < m; k++)
        days += mdays[k] + (k == 1 && leap(y));
    days += tm->tm_mday - 1;
    t = days * 86400L + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec;
    __gmtime_r(&t, tm);
#ifdef __MCC_TM_ZONE
    tm->tm_gmtoff = 0;
    tm->tm_zone = "UTC";
#endif
    return t;
}

time_t mktime(struct tm *tm)
{
    struct tzone z;
    int want = tm->tm_isdst;
    time_t l, t;
    if (!tz_get(&z))
        return __timegm(tm);
    l = __timegm(tm);
    if (want > 0 && z.dst)
        t = l - z.off[1];
    else {
        t = l - z.off[0];
        if (want < 0 && tz_isdst(&z, t) && tz_isdst(&z, l - z.off[1]))
            t = l - z.off[1];
    }
    __localtime_r(&t, tm);
    return t;
}

static const char *const wday_names[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const mon_names[] = { "January", "February", "March", "April", "May", "June", "July",
                                         "August", "September", "October", "November", "December" };

char *asctime(const struct tm *tm)
{
    static char buf[32];
    sprintf(buf, "%.3s %.3s %2d %02d:%02d:%02d %d\n", wday_names[tm->tm_wday], mon_names[tm->tm_mon], tm->tm_mday,
            tm->tm_hour, tm->tm_min, tm->tm_sec, tm->tm_year + 1900);
    return buf;
}

char *ctime(const time_t *t)
{
    return asctime(localtime(t));
}

size_t strftime(char *s, size_t max, const char *fmt, const struct tm *tm)
{
    size_t n = 0;
    char tmp[64];
    for (; *fmt; fmt++) {
        const char *piece = tmp;
        size_t len;
        if (*fmt != '%') {
            tmp[0] = *fmt;
            tmp[1] = 0;
        } else {
            fmt++;
            switch (*fmt) {
            case 'a': sprintf(tmp, "%.3s", wday_names[tm->tm_wday]); break;
            case 'A': piece = wday_names[tm->tm_wday]; break;
            case 'b': sprintf(tmp, "%.3s", mon_names[tm->tm_mon]); break;
            case 'B': piece = mon_names[tm->tm_mon]; break;
            case 'c': sprintf(tmp, "%.3s %.3s %2d %02d:%02d:%02d %d", wday_names[tm->tm_wday], mon_names[tm->tm_mon],
                              tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, tm->tm_year + 1900); break;
            case 'd': sprintf(tmp, "%02d", tm->tm_mday); break;
            case 'H': sprintf(tmp, "%02d", tm->tm_hour); break;
            case 'I': sprintf(tmp, "%02d", (tm->tm_hour + 11) % 12 + 1); break;
            case 'j': sprintf(tmp, "%03d", tm->tm_yday + 1); break;
            case 'm': sprintf(tmp, "%02d", tm->tm_mon + 1); break;
            case 'M': sprintf(tmp, "%02d", tm->tm_min); break;
            case 'p': piece = tm->tm_hour < 12 ? "AM" : "PM"; break;
            case 'S': sprintf(tmp, "%02d", tm->tm_sec); break;
            case 'U': sprintf(tmp, "%02d", (tm->tm_yday + 7 - tm->tm_wday) / 7); break;
            case 'w': sprintf(tmp, "%d", tm->tm_wday); break;
            case 'W': sprintf(tmp, "%02d", (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7); break;
            case 'x': sprintf(tmp, "%02d/%02d/%02d", tm->tm_mon + 1, tm->tm_mday, tm->tm_year % 100); break;
            case 'X': sprintf(tmp, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec); break;
            case 'y': sprintf(tmp, "%02d", tm->tm_year % 100); break;
            case 'Y': sprintf(tmp, "%d", tm->tm_year + 1900); break;
#ifdef __MCC_TM_ZONE
            case 'Z': piece = tm->tm_zone ? tm->tm_zone : "UTC"; break;
            case 'z': {
                long o = tm->tm_gmtoff < 0 ? -tm->tm_gmtoff : tm->tm_gmtoff;
                sprintf(tmp, "%c%02ld%02ld", tm->tm_gmtoff < 0 ? '-' : '+', o / 3600 % 100, o / 60 % 60);
                break;
            }
#else
            case 'Z': piece = "UTC"; break;
            case 'z': piece = "+0000"; break;
#endif
            case 'e': sprintf(tmp, "%2d", tm->tm_mday); break;
            case 'h': sprintf(tmp, "%.3s", mon_names[tm->tm_mon]); break;
            case 'D': sprintf(tmp, "%02d/%02d/%02d", tm->tm_mon + 1, tm->tm_mday, tm->tm_year % 100); break;
            case 'F': sprintf(tmp, "%d-%02d-%02d", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday); break;
            case 'T': sprintf(tmp, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec); break;
            case 'R': sprintf(tmp, "%02d:%02d", tm->tm_hour, tm->tm_min); break;
            case 'r': sprintf(tmp, "%02d:%02d:%02d %s", (tm->tm_hour + 11) % 12 + 1, tm->tm_min, tm->tm_sec, tm->tm_hour < 12 ? "AM" : "PM"); break;
            case 'G': case 'g': case 'V': {
                /* ISO 8601: weeks begin on Monday, and week 1 is the one with the year's first Thursday */
                int y = tm->tm_year + 1900, wd = (tm->tm_wday + 6) % 7, w = (tm->tm_yday - wd + 10) / 7;
                if (w < 1) {
                    int py = y - 1, leap = (py % 4 == 0 && py % 100 != 0) || py % 400 == 0;
                    y = py;
                    w = (tm->tm_yday + 365 + leap - wd + 10) / 7;
                } else if (w == 53) {
                    int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
                    if (tm->tm_yday - wd + 3 >= 365 + leap)
                        w = 1, y++;
                }
                if (*fmt == 'V')
                    sprintf(tmp, "%02d", w);
                else if (*fmt == 'g')
                    sprintf(tmp, "%02d", y % 100);
                else
                    sprintf(tmp, "%d", y);
                break;
            }
            case 'C': sprintf(tmp, "%02d", (tm->tm_year + 1900) / 100); break;
            case 'u': sprintf(tmp, "%d", tm->tm_wday ? tm->tm_wday : 7); break;
            case 'k': sprintf(tmp, "%2d", tm->tm_hour); break;
            case 'l': sprintf(tmp, "%2d", (tm->tm_hour + 11) % 12 + 1); break;
            case 's': {
                struct tm copy = *tm;
                sprintf(tmp, "%ld", (long)mktime(&copy));
                break;
            }
            case 'n': piece = "\n"; break;
            case 't': piece = "\t"; break;
            case '%': piece = "%"; break;
            default: return 0;
            }
        }
        len = strlen(piece);
        if (n + len >= max)
            return 0;
        memcpy(s + n, piece, len);
        n += len;
    }
    if (max)
        s[n] = 0;
    return n;
}
