/* tests/ubsan.sh: "checks N" does fault N once (and again in a loop, to see that a site reports once); each EXPECT line
   is what the run time must say about it. "checks 0" does everything near the edges that is not a fault. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct S { int a; int arr[4]; int tail[1]; };
struct P { char c; int i; };
static volatile long vol;
static long get(long x) { vol = x; return vol; } /* (a value the compiler cannot see through) */

static int clean(void)
{
    int a[10], i = (int)get(10), k;
    unsigned r = 0;
    char buf[16];
    struct S s, *ps = &s;
    int *np = (int *)get(0);
    double d = (double)get(2147483647);
    float f = (float)get(-2147483647 - 1);
    _Bool b = (_Bool)get(1);
    memset(a, 0, sizeof a);
    memset(&s, 0, sizeof s);
    memset(buf, 0, sizeof buf);
    r += (int)get(2147483647) + (int)get(0);
    r += (int)get(-2147483647) - 1;
    r += -(int)get(2147483647);
    r += (int)get(-2147483647 - 1) / 2 + (int)get(7) % (int)get(-1);
    r += (int)get(1) << 30;
    r += (int)get(0) << 31;
    r += (int)((unsigned)get(1) << 31 != 0);
    r += (int)get(-8) >> 1;
    r += (int)(&a[i] - a);              /* one past the end */
    r += (int)(&*np == 0);              /* &*p is p */
    r += s.tail[(int)get(0)];
    for (k = 0; k < 10; k++)
        r += a[k];
    r += ps->arr[3];
    r += *(int *)(buf + get(4));
    r += (int)d + (int)f;
    r += (int)(unsigned char)(double)get(255);
    r += (int)(unsigned)(double)get(4294967295L);
    r += (int)(long)(double)get(-1);
    r += b;
    r += __builtin_clz((unsigned)get(1)) + __builtin_ctzl((unsigned long)get(2));
    {
        int n = (int)get(3), v[n];
        v[0] = 0;
        r += v[0];
    }
    return r != 0;
}

static int fault(int n)
{
    int a[10], r = 0;
    char buf[16];
    struct S *ps = (struct S *)get(0);
    memset(a, 0, sizeof a);
    memset(buf, 0, sizeof buf);
    switch (n) {
    case 1: r = (int)get(2147483647) + (int)get(1); break;                           /* EXPECT 1: signed integer overflow: 2147483647 + 1 cannot be represented in type 'int' */
    case 2: r = (int)get(-2147483647 - 1) - (int)get(1); break;                      /* EXPECT 2: signed integer overflow: -2147483648 - 1 cannot be represented in type 'int' */
    case 3: r = (int)get(65536) * (int)get(65536); break;                            /* EXPECT 3: signed integer overflow: 65536 * 65536 cannot be represented in type 'int' */
    case 4: r = (int)(get(0x4000000000000000L) * get(2) != 0); break;                /* EXPECT 4: signed integer overflow: 4611686018427387904 * 2 cannot be represented in type 'long' */
    case 5: r = -(int)get(-2147483647 - 1); break;                                   /* EXPECT 5: negation of -2147483648 cannot be represented in type 'int'; cast to an unsigned type to negate this value to itself */
    case 6: r = (int)get(-2147483647 - 1) / (int)get(-1); break;                     /* EXPECT 6: division of -2147483648 by -1 cannot be represented in type 'int' */
    case 7: r = (int)get(5) % (int)get(0); break;                                    /* EXPECT 7: division by zero */
    case 8: r = (int)get(1) << (int)get(32); break;                                  /* EXPECT 8: shift exponent 32 is too large for 32-bit type 'int' */
    case 9: r = (int)get(1) >> (int)get(-1); break;                                  /* EXPECT 9: shift exponent -1 is negative */
    case 10: r = (int)get(-1) << 1; break;                                           /* EXPECT 10: left shift of negative value -1 */
    case 11: r = (int)get(3) << 30; break;                                           /* EXPECT 11: left shift of 3 by 30 places cannot be represented in type 'int' */
    case 12: r = a[get(10)]; break;                                                  /* EXPECT 12: index 10 out of bounds for type 'int[10]' */
    case 13: r = a[get(-1)]; break;                                                  /* EXPECT 13: index -1 out of bounds for type 'int[10]' */
    case 14: r = ps->a; break;                                                       /* EXPECT 14: member access within null pointer of type 'struct S' */
    case 15: r = *(int *)get(0); break;                                              /* EXPECT 15: access through null pointer of type 'int' */
    case 16: r = *(int *)(buf + get(1)); break;                                      /* EXPECT 16: access through misaligned address */
    case 17: r = (int)(double)get(3000000000L); break;                               /* EXPECT 17: 3000000000 is outside the range of representable values of type 'int' */
    case 18: r = (int)(unsigned)(double)get(-1); break;                              /* EXPECT 18: -1 is outside the range of representable values of type 'unsigned int' */
    case 19: buf[0] = 2; r = *(_Bool *)buf; break;                                   /* EXPECT 19: load of value 2, which is not a valid value for type '_Bool' */
    case 20: r = __builtin_clz((unsigned)get(0)); break;                             /* EXPECT 20: passing zero to __builtin_clz(), which is not a valid argument */
    case 21: { int k = (int)get(0), v[k]; r = (int)sizeof v; } break;                 /* EXPECT 21: variable length array bound evaluates to non-positive value 0 */
    case 22: r = (int)((char *)get(-16) + get(32) != 0); break;                      /* EXPECT 22: pointer index expression with base 0xfffffffffffffff0 overflowed to 0x10 */
    case 23: r = (int)((char *)get(0) + get(8) != 0); break;                         /* EXPECT 23: applying non-zero offset 8 to null pointer */
    case 24: if (get(1)) __builtin_unreachable(); break;                             /* EXPECT 24: execution reached an unreachable program point */
    case 25: r = ((struct S *)(buf + get(1)))->a; break;                             /* EXPECT 25: member access within misaligned address */
    case 26: r = (int)(1.0 / (double)get(0) > 0); break;                             /* EXPECT 26: division by zero */
    case 27: { struct S s; memset(&s, 0, sizeof s); r = s.arr[get(4)]; } break;       /* EXPECT 27: index 4 out of bounds for type 'int[4]' */
    }
    return r;
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 0, k;
    unsigned r = 0;
    if (n == 0) {
        printf("%d\n", clean() != 0);
        return 0;
    }
    for (k = 0; k < 3; k++)
        r += (unsigned)fault(n);
    printf("after %d\n", r != 12345);
    return 0;
}
