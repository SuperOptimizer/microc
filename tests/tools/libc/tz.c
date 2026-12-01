/* tz.c: local time under TZ in POSIX form, both ways (localtime, mktime, strftime %z %Z, tzset): prints a hash of what
   it found over 1970..2036 in ten zones; the GNU C library prints the same (tests/tools/libc.sh has the value) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
int main(void)
{
    static const char *zones[] = { "UTC", "EST5", "EST5EDT,M3.2.0,M11.1.0", "CET-1CEST,M3.5.0,M10.5.0/3", "<+0330>-3:30", "AEST-10AEDT,M10.1.0,M4.1.0/3", "NZST-12NZDT,M9.5.0,M4.1.0/3", "IST-5:30", "PST8PDT,J60,J300", "XYZ3ABC,J10/1,200/5", 0 };
    int i; long t; char buf[100]; unsigned long h = 0;
    for (i = 0; zones[i]; i++) {
        setenv("TZ", zones[i], 1); tzset();
        printf("%s: %s %s %ld %d\n", zones[i], tzname[0], tzname[1], timezone, daylight);
        for (t = 0; t < 2100000000L; t += 1234567L) {
            time_t tt = t, back; struct tm tm = *localtime(&tt), c;
            strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S %z %Z %a %j", &tm);
            c = tm; back = mktime(&c);
            if (back != tt) printf("mktime back %ld != %ld (%s)\n", (long)back, t, buf);
            c = tm; c.tm_isdst = -1; back = mktime(&c);
            { const char *p; for (p = buf; *p; p++) h = h * 31 + (unsigned char)*p; h = h * 31 + (unsigned long)back + tm.tm_isdst; }
            if (t % 97 == 0) printf("%ld %s %d %ld\n", t, buf, tm.tm_isdst, (long)back);
        }
    }
    printf("hash %lx\n", h);
    return 0;
}
