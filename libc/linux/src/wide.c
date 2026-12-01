/* Restartable multibyte conversion, wide-character classification and strings (2026-11-29, for bash's HANDLE_MULTIBYTE
   build: its single-byte fallback no longer compiles). The encoding is UTF-8 as in ext.c's mbtowc / wctomb; MB_CUR_MAX
   stays 1 (the "C" locale), so programs that ask take their single-byte paths, and those that convert get UTF-8.
   mbstate_t holds a partial character between mbrtowc calls: up to 3 pending bytes in the low 24 bits, their count above. */
#include <errno.h>
#include <langinfo.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

static int utf8_len(unsigned c) { return c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0; }

int mbsinit(const mbstate_t *ps) { return !ps || !ps->__s; }

size_t mbrtowc(wchar_t *pwc, const char *s, size_t n, mbstate_t *ps)
{
    static mbstate_t own;
    char buf[4];
    unsigned st, have, need, i;
    int r;
    if (!ps)
        ps = &own;
    if (!s) {
        s = "";
        n = 1;
        pwc = 0;
    }
    st = (unsigned)ps->__s;
    have = st >> 24;
    for (i = 0; i < have; i++)
        buf[i] = (char)(st >> (8 * i) & 0xff);
    if (!n)
        return (size_t)-2;
    need = utf8_len((unsigned char)(have ? buf[0] : s[0]));
    if (!need) {
        ps->__s = 0;
        errno = EILSEQ;
        return (size_t)-1;
    }
    for (i = have; i < need && i - have < n; i++)
        buf[i] = s[i - have];
    if (i < need) {   /* still incomplete: keep the bytes (each must be a continuation byte) */
        unsigned k, v = 0;
        for (k = 1; k < i; k++)
            if (((unsigned char)buf[k] & 0xc0) != 0x80) {
                ps->__s = 0;
                errno = EILSEQ;
                return (size_t)-1;
            }
        for (k = 0; k < i; k++)
            v |= (unsigned)(unsigned char)buf[k] << (8 * k);
        ps->__s = (int)(v | i << 24);
        return (size_t)-2;
    }
    ps->__s = 0;
    r = mbtowc(pwc, buf, need);
    if (r < 0)
        return (size_t)-1;
    if (r == 0)
        return 0;
    return need - have;
}

size_t mbrlen(const char *s, size_t n, mbstate_t *ps)
{
    static mbstate_t own;
    return mbrtowc(0, s, n, ps ? ps : &own);
}

size_t wcrtomb(char *s, wchar_t wc, mbstate_t *ps)
{
    char tmp[4];
    int r;
    if (ps)
        ps->__s = 0;
    if (!s)
        return 1;
    r = wctomb(tmp, wc);
    if (r < 0)
        return (size_t)-1;
    memcpy(s, tmp, (size_t)r);
    return (size_t)r;
}

int wctob(wint_t c) { return c < 0x80 ? (int)c : -1; }
wint_t btowc(int c) { return c >= 0 && c < 0x80 ? (wint_t)c : WEOF; }

size_t mbsnrtowcs(wchar_t *dst, const char **src, size_t nms, size_t len, mbstate_t *ps)
{
    const char *s = *src;
    size_t k = 0;
    while (!dst || k < len) {
        wchar_t wc;
        size_t r = mbrtowc(&wc, s, nms, ps);
        if (r == (size_t)-1)
            return (size_t)-1;
        if (r == (size_t)-2) {   /* the rest of the input is an incomplete character */
            s += nms;
            break;
        }
        if (dst)
            dst[k] = wc;
        if (r == 0) {
            s = 0;
            break;
        }
        s += r;
        nms -= r;
        k++;
    }
    if (dst)
        *src = s;
    return k;
}

size_t mbsrtowcs(wchar_t *dst, const char **src, size_t len, mbstate_t *ps)
{
    return mbsnrtowcs(dst, src, (size_t)-1, len, ps);
}

size_t wcsnrtombs(char *dst, const wchar_t **src, size_t nwc, size_t len, mbstate_t *ps)
{
    const wchar_t *s = *src;
    size_t k = 0;
    (void)ps;
    for (; nwc; nwc--, s++) {
        char tmp[4];
        int r;
        if (!*s) {
            if (dst && k < len)
                dst[k] = 0;
            s = 0;
            break;
        }
        r = wctomb(tmp, *s);
        if (r < 0) {
            if (dst)
                *src = s;
            return (size_t)-1;
        }
        if (dst) {
            if (k + (size_t)r > len)
                break;
            memcpy(dst + k, tmp, (size_t)r);
        }
        k += (size_t)r;
    }
    if (dst)
        *src = s;
    return k;
}

size_t wcsrtombs(char *dst, const wchar_t **src, size_t len, mbstate_t *ps)
{
    return wcsnrtombs(dst, src, (size_t)-1, len, ps);
}

/* ---- classification: ASCII exactly; above it every assigned-looking code point is a printable letter ---- */

int iswupper(wint_t c) { return c >= 'A' && c <= 'Z'; }
int iswlower(wint_t c) { return c >= 'a' && c <= 'z'; }
int iswdigit(wint_t c) { return c >= '0' && c <= '9'; }
int iswxdigit(wint_t c) { return iswdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int iswalpha(wint_t c) { return iswupper(c) || iswlower(c) || (c >= 0xaa && c != 0xd7 && c != 0xf7 && c <= 0x10ffff && c != WEOF && !(c >= 0x2000 && c < 0x2070)); }
int iswalnum(wint_t c) { return iswalpha(c) || iswdigit(c); }
int iswblank(wint_t c) { return c == ' ' || c == '\t'; }
int iswspace(wint_t c) { return c == ' ' || (c >= '\t' && c <= '\r') || c == 0x85 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x3000; }
int iswcntrl(wint_t c) { return c < 0x20 || (c >= 0x7f && c < 0xa0) || c == 0x2028 || c == 0x2029; }
int iswprint(wint_t c) { return c != WEOF && c <= 0x10ffff && !iswcntrl(c); }
int iswgraph(wint_t c) { return iswprint(c) && !iswspace(c); }
int iswpunct(wint_t c) { return iswgraph(c) && !iswalnum(c); }
wint_t towlower(wint_t c) { return iswupper(c) ? c + 32 : c; }
wint_t towupper(wint_t c) { return iswlower(c) ? c - 32 : c; }

static const char *const wct_names[] = {"alnum", "alpha", "blank", "cntrl", "digit", "graph", "lower", "print", "punct", "space", "upper", "xdigit"};
wctype_t wctype(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof wct_names / sizeof wct_names[0]; i++)
        if (!strcmp(name, wct_names[i]))
            return (wctype_t)(i + 1);
    return 0;
}
int iswctype(wint_t c, wctype_t t)
{
    switch (t) {
    case 1: return iswalnum(c);
    case 2: return iswalpha(c);
    case 3: return iswblank(c);
    case 4: return iswcntrl(c);
    case 5: return iswdigit(c);
    case 6: return iswgraph(c);
    case 7: return iswlower(c);
    case 8: return iswprint(c);
    case 9: return iswpunct(c);
    case 10: return iswspace(c);
    case 11: return iswupper(c);
    case 12: return iswxdigit(c);
    }
    return 0;
}

/* ---- display width: 0 for combining marks, 2 for the wide East Asian blocks, -1 for controls ---- */

int wcwidth(wchar_t wc)
{
    unsigned c = (unsigned)wc;
    if (!c)
        return 0;
    if (c < 0x20 || (c >= 0x7f && c < 0xa0))
        return -1;
    if ((c >= 0x300 && c < 0x370) || (c >= 0x200b && c <= 0x200f) || (c >= 0xfe00 && c <= 0xfe0f))
        return 0;
    if ((c >= 0x1100 && c <= 0x115f) || (c >= 0x2e80 && c <= 0xa4cf && c != 0x303f) || (c >= 0xac00 && c <= 0xd7a3) ||
        (c >= 0xf900 && c <= 0xfaff) || (c >= 0xfe30 && c <= 0xfe4f) || (c >= 0xff00 && c <= 0xff60) || (c >= 0xffe0 && c <= 0xffe6) ||
        (c >= 0x1f300 && c <= 0x1f64f) || (c >= 0x1f900 && c <= 0x1f9ff) || (c >= 0x20000 && c <= 0x3fffd))
        return 2;
    return 1;
}

int wcswidth(const wchar_t *s, size_t n)
{
    int w = 0;
    for (; n && *s; n--, s++) {
        int k = wcwidth(*s);
        if (k < 0)
            return -1;
        w += k;
    }
    return w;
}

/* ---- strings ---- */

int wcscmp(const wchar_t *a, const wchar_t *b)
{
    for (; *a && *a == *b; a++, b++)
        ;
    return *a < *b ? -1 : *a > *b;
}
int wcsncmp(const wchar_t *a, const wchar_t *b, size_t n)
{
    for (; n && *a && *a == *b; n--, a++, b++)
        ;
    return !n ? 0 : *a < *b ? -1 : *a > *b;
}
int wcscoll(const wchar_t *a, const wchar_t *b) { return wcscmp(a, b); }
wchar_t *wcscpy(wchar_t *d, const wchar_t *s)
{
    wchar_t *r = d;
    while ((*d++ = *s++) != 0)
        ;
    return r;
}
wchar_t *wcschr(const wchar_t *s, wchar_t c)
{
    for (;; s++) {
        if (*s == c)
            return (wchar_t *)s;
        if (!*s)
            return 0;
    }
}
wchar_t *wcsdup(const wchar_t *s)
{
    size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
    wchar_t *d = (wchar_t *)malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}
wchar_t *wmemcpy(wchar_t *d, const wchar_t *s, size_t n) { return (wchar_t *)memcpy(d, s, n * sizeof(wchar_t)); }
wchar_t *wmemchr(const wchar_t *s, wchar_t c, size_t n)
{
    for (; n; n--, s++)
        if (*s == c)
            return (wchar_t *)s;
    return 0;
}

char *nl_langinfo(nl_item item) { return item == CODESET ? (char *)"UTF-8" : (char *)""; }
