/* Run-time side of -fsanitize=undefined (parse.c puts the checks in the code; ub_check).
   A failed check calls __mcc_ubsan (site, a, b): site is a constant the compiler made,
       kind, value format, type name, 0, a number, 0, FILE:LINE:COLUMN, 0
   and a, b are the values involved (as 64-bit integers; a double for __mcc_ubsan_f). The report is clang's:
       FILE:LINE:COLUMN: runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in type 'int'
   once for each site (a site that fails in a loop says so once). The _abort forms (-fno-sanitize-recover) end the
   program after the report, with status 1, as clang's run time does. UBSAN_OPTIONS=halt_on_error=1 makes every
   report end it; MCC_UBSAN_LOG=PATH appends the reports to PATH instead of standard error.
   Nothing but write, open, getenv and _exit is asked of the C library, so the same object serves mcc's own C library
   and the GNU one (glibc/lib/libmcc.a). */
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char b[512];
    int n;
} Out;

static void put(Out *o, const char *s)
{
    while (*s && o->n < (int)sizeof o->b - 1)
        o->b[o->n++] = *s++;
}

static void put_u(Out *o, unsigned long v)
{
    char t[24];
    int k = 0;
    do
        t[k++] = (char)('0' + v % 10);
    while ((v /= 10) != 0);
    while (k > 0 && o->n < (int)sizeof o->b - 1)
        o->b[o->n++] = t[--k];
}

static void put_hex(Out *o, unsigned long v)
{
    char t[24];
    int k = 0;
    put(o, "0x");
    do
        t[k++] = "0123456789abcdef"[v & 15];
    while ((v >>= 4) != 0);
    while (k > 0 && o->n < (int)sizeof o->b - 1)
        o->b[o->n++] = t[--k];
}

static void put_i(Out *o, long v)
{
    if (v < 0) {
        put(o, "-");
        put_u(o, 0UL - (unsigned long)v);
    } else
        put_u(o, (unsigned long)v);
}

/* a value printed as the site says: i u (32 bits) l m (64), p pointer, b _Bool */
static void put_val(Out *o, int code, long v)
{
    switch (code) {
    case 'i': put_i(o, (long)(int)v); break;
    case 'u': put_u(o, (unsigned long)(unsigned)v); break;
    case 'm': put_u(o, (unsigned long)v); break;
    case 'p': put_hex(o, (unsigned long)v); break;
    default: put_i(o, v); break;
    }
}

/* a double, roughly as %g does: enough to see what it was */
static void put_d(Out *o, double x)
{
    unsigned long ip;
    double f;
    int k;
    if (x != x) {
        put(o, "nan");
        return;
    }
    if (x < 0) {
        put(o, "-");
        x = -x;
    }
    if (x > 1.8e308) {
        put(o, "inf");
        return;
    }
    if (x >= 1e19) {
        int e = 0;
        while (x >= 10.0) {
            x /= 10.0;
            e++;
        }
        put_d(o, x);
        put(o, "e+");
        put_u(o, (unsigned long)e);
        return;
    }
    ip = (unsigned long)x;
    put_u(o, ip);
    f = x - (double)ip;
    if (f > 0) {
        put(o, ".");
        for (k = 0; k < 6 && f > 0; k++) {
            int d;
            f *= 10.0;
            d = (int)f;
            o->b[o->n < (int)sizeof o->b - 1 ? o->n++ : o->n] = (char)('0' + d);
            f -= d;
        }
    }
}

static int halt_on_error = -1;
static int log_fd = -1;

static void options(void)
{
    const char *s = getenv("UBSAN_OPTIONS"), *log;
    halt_on_error = 0;
    if (s && strstr(s, "halt_on_error=1"))
        halt_on_error = 1;
    log = getenv("MCC_UBSAN_LOG");
    log_fd = 2;
    if (log && *log) {
        int fd = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0)
            log_fd = fd;
    }
}

/* each site once: a table of the sites that have been reported (lock-free: two threads may both report one) */
#define NSEEN 4096
static const char *seen[NSEEN];

static int first_time(const char *site)
{
    unsigned long h = ((unsigned long)site >> 3) * 0x9e3779b97f4a7c15UL;
    unsigned k, i = (unsigned)(h >> 52);
    for (k = 0; k < NSEEN; k++, i = (i + 1) & (NSEEN - 1)) {
        const char *cur = __atomic_load_n(&seen[i], __ATOMIC_RELAXED);
        if (cur == site)
            return 0;
        if (!cur) {
            const char *expect = 0;
            if (__atomic_compare_exchange_n(&seen[i], &expect, site, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                return 1;
            if (expect == site)
                return 0;
        }
    }
    return 1; /* full: report it again */
}

static void report(const char *site, long a, long b, double x, int halt)
{
    const char *type = site + 2, *extra = type + strlen(type) + 1, *where = extra + strlen(extra) + 1;
    int kind = site[0], code = site[1];
    unsigned long n = 0;
    const char *p;
    Out o;
    if (halt_on_error < 0)
        options();
    if (!halt && !halt_on_error && !first_time(site))
        return;
    for (p = extra; *p >= '0' && *p <= '9'; p++)
        n = n * 10 + (unsigned long)(*p - '0');
    o.n = 0;
    put(&o, where);
    put(&o, ": runtime error: ");
    switch (kind) {
    case '+': case '-': case '*':
        put(&o, "signed integer overflow: ");
        put_val(&o, code, a);
        put(&o, kind == '+' ? " + " : kind == '-' ? " - " : " * ");
        put_val(&o, code, b);
        put(&o, " cannot be represented in type '");
        put(&o, type);
        put(&o, "'");
        break;
    case 'n':
        put(&o, "negation of ");
        put_val(&o, code, a);
        put(&o, " cannot be represented in type '");
        put(&o, type);
        put(&o, "'; cast to an unsigned type to negate this value to itself");
        break;
    case '/':
        put(&o, "division of ");
        put_val(&o, code, a);
        put(&o, " by -1 cannot be represented in type '");
        put(&o, type);
        put(&o, "'");
        break;
    case 'z':
    case 'D':
        put(&o, "division by zero");
        break;
    case '<':
        put(&o, "shift exponent ");
        put_i(&o, code == 'i' || code == 'u' ? (long)(int)b : b);
        if ((code == 'i' || code == 'u' ? (long)(int)b : b) < 0)
            put(&o, " is negative");
        else {
            put(&o, " is too large for ");
            put_u(&o, code == 'i' || code == 'u' ? 32 : 64);
            put(&o, "-bit type '");
            put(&o, type);
            put(&o, "'");
        }
        break;
    case 'b':
        if ((code == 'i' ? (long)(int)a : a) < 0) {
            put(&o, "left shift of negative value ");
            put_val(&o, code, a);
        } else {
            put(&o, "left shift of ");
            put_val(&o, code, a);
            put(&o, " by ");
            put_i(&o, code == 'i' ? (long)(int)b : b);
            put(&o, " places cannot be represented in type '");
            put(&o, type);
            put(&o, "'");
        }
        break;
    case 'N':
    case 'M':
        if (!a) {
            put(&o, kind == 'M' ? "member access within null pointer of type '" : "access through null pointer of type '");
            put(&o, type);
            put(&o, "'");
            break;
        }
        put(&o, kind == 'M' ? "member access within misaligned address " : "access through misaligned address ");
        put_hex(&o, (unsigned long)a);
        put(&o, " for type '");
        put(&o, type);
        put(&o, "', which requires ");
        put_u(&o, n);
        put(&o, " byte alignment");
        break;
    case 'B':
        put(&o, "index ");
        put_val(&o, code, a);
        put(&o, " out of bounds for type '");
        put(&o, type);
        put(&o, "'");
        break;
    case 'P':
        if (!a) {
            put(&o, "applying non-zero offset ");
            put_u(&o, (unsigned long)b);
            put(&o, " to null pointer");
            break;
        }
        put(&o, "pointer index expression with base ");
        put_hex(&o, (unsigned long)a);
        put(&o, " overflowed to ");
        put_hex(&o, (unsigned long)b);
        break;
    case 'V':
        put(&o, "variable length array bound evaluates to non-positive value ");
        put_val(&o, code, a);
        break;
    case 'F':
        put_d(&o, x);
        put(&o, " is outside the range of representable values of type '");
        put(&o, type);
        put(&o, "'");
        break;
    case 'L':
        put(&o, "load of value ");
        put_u(&o, (unsigned long)(a & 0xff));
        put(&o, ", which is not a valid value for type '_Bool'");
        break;
    case 'C':
        put(&o, n ? "passing zero to __builtin_ctz(), which is not a valid argument"
                  : "passing zero to __builtin_clz(), which is not a valid argument");
        break;
    case 'U':
        put(&o, "execution reached an unreachable program point");
        break;
    default:
        put(&o, "undefined behaviour");
        break;
    }
    put(&o, "\n");
    (void)!write(log_fd, o.b, (unsigned long)o.n);
    if (halt || halt_on_error)
        _exit(1);
}

void __mcc_ubsan(const char *site, long a, long b) { report(site, a, b, 0.0, 0); }
void __mcc_ubsan_abort(const char *site, long a, long b) { report(site, a, b, 0.0, 1); }
void __mcc_ubsan_f(const char *site, double x) { report(site, 0, 0, x, 0); }
void __mcc_ubsan_fabort(const char *site, double x) { report(site, 0, 0, x, 1); }
/* -fsanitize-trap: the call is a ud2 in the code; this is for a link of objects that lost the mark (-flto) */
void __mcc_ubsan_trap(void) { abort(); }
