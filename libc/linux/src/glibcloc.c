/* Locale, message-catalogue and wide-character names of the GNU C library that a shared object loaded by dl.c may
   import, answered for the "C" locale (glibctab.c lists them). WSL's /usr/lib/wsl/lib/libdxcore.so, which WSL's
   libcuda.so.1 loads, carries its own C++ library and imports these; without them the driver's cuInit finds no
   device and mcudahw runs on the CPU (2026-12-07). There is one locale here, "C": newlocale hands out the address
   of one object, uselocale and freelocale keep nothing, and every *_l function is its plain counterpart. The
   wide-character conversions read their digits through the narrow ones (a number is ASCII). Only dl.c's table
   reaches these names, so nothing here touches this library's headers or its own programs. */
#ifdef __x86_64__
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>

static char c_locale[256];   /* what a locale_t points to; callers that read glibc's struct find zeros */

void *__glibc_newlocale(int mask, const char *name, void *base)
{
    (void)mask;
    (void)name;
    (void)base;
    return c_locale;
}
void *__glibc_uselocale(void *l)
{
    (void)l;
    return c_locale;   /* glibc's LC_GLOBAL_LOCALE would be (locale_t)-1; the C locale stands for it */
}
void __glibc_freelocale(void *l) { (void)l; }
size_t __glibc_ctype_get_mb_cur_max(void) { return 1; }

int __glibc_isdigit_l(int c, void *l) { (void)l; return isdigit(c); }
int __glibc_islower_l(int c, void *l) { (void)l; return islower(c); }
int __glibc_isupper_l(int c, void *l) { (void)l; return isupper(c); }
int __glibc_isxdigit_l(int c, void *l) { (void)l; return isxdigit(c); }
int __glibc_tolower_l(int c, void *l) { (void)l; return tolower(c); }
int __glibc_toupper_l(int c, void *l) { (void)l; return toupper(c); }
int __glibc_iswalpha_l(wint_t c, void *l) { (void)l; return iswalpha(c); }
int __glibc_iswblank_l(wint_t c, void *l) { (void)l; return iswblank(c); }
int __glibc_iswcntrl_l(wint_t c, void *l) { (void)l; return iswcntrl(c); }
int __glibc_iswdigit_l(wint_t c, void *l) { (void)l; return iswdigit(c); }
int __glibc_iswlower_l(wint_t c, void *l) { (void)l; return iswlower(c); }
int __glibc_iswprint_l(wint_t c, void *l) { (void)l; return iswprint(c); }
int __glibc_iswpunct_l(wint_t c, void *l) { (void)l; return iswpunct(c); }
int __glibc_iswspace_l(wint_t c, void *l) { (void)l; return iswspace(c); }
int __glibc_iswupper_l(wint_t c, void *l) { (void)l; return iswupper(c); }
int __glibc_iswxdigit_l(wint_t c, void *l) { (void)l; return iswxdigit(c); }
wint_t __glibc_towlower_l(wint_t c, void *l) { (void)l; return towlower(c); }
wint_t __glibc_towupper_l(wint_t c, void *l) { (void)l; return towupper(c); }

int __glibc_strcoll_l(const char *a, const char *b, void *l) { (void)l; return strcoll(a, b); }
size_t __glibc_strxfrm_l(char *d, const char *s, size_t n, void *l) { (void)l; return strxfrm(d, s, n); }
int __glibc_wcscoll_l(const wchar_t *a, const wchar_t *b, void *l) { (void)l; return wcscmp(a, b); }
size_t __glibc_wcsxfrm_l(wchar_t *d, const wchar_t *s, size_t n, void *l)
{
    size_t k = wcslen(s);
    (void)l;
    if (n) {
        size_t c = k < n - 1 ? k : n - 1;
        memcpy(d, s, c * sizeof *d);
        d[c] = 0;
    }
    return k;
}
size_t __glibc_strftime_l(char *s, size_t n, const char *f, const struct tm *t, void *l) { (void)l; return strftime(s, n, f, t); }
double __glibc_strtod_l(const char *s, char **e, void *l) { (void)l; return strtod(s, e); }
float __glibc_strtof_l(const char *s, char **e, void *l) { (void)l; return strtof(s, e); }
double __glibc_strtold_l(const char *s, char **e, void *l) { (void)l; return strtod(s, e); }   /* long double is double here */

/* message catalogues: none (catgets answers with its default) */
void *__glibc_catopen(const char *name, int flag) { (void)name; (void)flag; return (void *)-1; }
char *__glibc_catgets(void *cat, int set, int msg, const char *s) { (void)cat; (void)set; (void)msg; return (char *)s; }
int __glibc_catclose(void *cat) { (void)cat; return 0; }

/* ---- wide strings ---- */
wchar_t *__glibc_wcsncpy(wchar_t *d, const wchar_t *s, size_t n)
{
    size_t i;
    for (i = 0; i < n && s[i]; i++)
        d[i] = s[i];
    for (; i < n; i++)
        d[i] = 0;
    return d;
}
int __glibc_wmemcmp(const wchar_t *a, const wchar_t *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return 0;
}
wchar_t *__glibc_wmemmove(wchar_t *d, const wchar_t *s, size_t n) { return (wchar_t *)memmove(d, s, n * sizeof *d); }
wchar_t *__glibc_wmemset(wchar_t *d, wchar_t c, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        d[i] = c;
    return d;
}
size_t __glibc_c16rtomb(char *s, unsigned short c, mbstate_t *ps)
{
    if (c >= 0xd800 && c < 0xe000) { /* half of a surrogate pair: nothing here pairs them */
        if (s)
            *s = '?';
        return s ? 1 : 1;
    }
    return wcrtomb(s, (wchar_t)c, ps);
}

/* the narrow copy of a wide number's text: ASCII up to the first other character, at most n - 1 */
static size_t narrow(const wchar_t *w, char *b, size_t n)
{
    size_t i;
    for (i = 0; i + 1 < n && w[i] > 0 && w[i] < 0x80; i++)
        b[i] = (char)w[i];
    b[i] = 0;
    return i;
}
#define WCSTO(name, T, call)                                    \
    T name(const wchar_t *w, wchar_t **e)                       \
    {                                                           \
        char b[512], *p;                                        \
        T v;                                                    \
        narrow(w, b, sizeof b);                                 \
        v = call;                                               \
        if (e)                                                  \
            *e = (wchar_t *)w + (p - b);                        \
        return v;                                               \
    }
#define WCSTOI(name, T, call)                                   \
    T name(const wchar_t *w, wchar_t **e, int base)             \
    {                                                           \
        char b[512], *p;                                        \
        T v;                                                    \
        narrow(w, b, sizeof b);                                 \
        v = call;                                               \
        if (e)                                                  \
            *e = (wchar_t *)w + (p - b);                        \
        return v;                                               \
    }
WCSTO(__glibc_wcstod, double, strtod(b, &p))
WCSTO(__glibc_wcstof, float, strtof(b, &p))
WCSTO(__glibc_wcstold, double, strtod(b, &p))
WCSTOI(__glibc_wcstol, long, strtol(b, &p, base))
WCSTOI(__glibc_wcstoll, long long, strtoll(b, &p, base))
WCSTOI(__glibc_wcstoul, unsigned long, strtoul(b, &p, base))
WCSTOI(__glibc_wcstoull, unsigned long long, strtoull(b, &p, base))

/* swprintf: the format narrowed (it is ASCII in every caller that formats numbers), printed, widened back */
int __glibc_vswprintf(wchar_t *s, size_t n, const wchar_t *f, va_list ap)
{
    char fb[512], ob[1024];
    int r, i;
    narrow(f, fb, sizeof fb);
    r = vsnprintf(ob, sizeof ob, fb, ap);
    if (r < 0 || (size_t)r >= n || r >= (int)sizeof ob)
        return -1;
    for (i = 0; i <= r; i++)
        s[i] = (wchar_t)(unsigned char)ob[i];
    return r;
}
int __glibc_swprintf(wchar_t *s, size_t n, const wchar_t *f, ...)
{
    va_list ap;
    int r;
    va_start(ap, f);
    r = __glibc_vswprintf(s, n, f, ap);
    va_end(ap);
    return r;
}
#else
extern int __glibcloc_nothing_here;
#endif
