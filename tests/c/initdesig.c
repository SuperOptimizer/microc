/* Initializers: what follows a designator goes on from the element it named ("{ .a[1] = 5, 6, 7 }" sets a[1],
   a[2] and the member after a: it was "too many initializers"), also after a chain of several steps (tcc tests2
   152_designator_chain.c); a designator may follow elements of a member written without braces
   ("{ 1, 2, .b = 3 }" was "expected '}' before '.'"); a string for an array of characters inside a structure
   written without braces (c-testsuite 00216.c, tcc 90_struct-init.c: the string's address went into s[0]). */
#include <stdio.h>
struct P { int a[3]; int b; };
struct Q { struct { int a, b; } x[3]; int t; };
struct R { struct P p[2]; int z; };
typedef unsigned char u8;
struct S4 { u8 a, b; u8 c[2]; };
struct T { u8 s[16]; u8 a; };
struct U { u8 a; struct S4 s; u8 b; struct T t; };
struct V { struct S4 s; struct T t; u8 a; };
struct P p1 = { .a[1] = 5, 6, 7 };
struct Q q1 = { .x[1].b = 5, 6, 7, 8 };
struct Q q2[] = { [1].x[0].b = 5, 6, 7 };
struct Q q4[] = { [1].x[0].b = 5, 6, [0].x[1].a = 1, 2, 3 };
struct P p3 = { 1, 2, .b = 3 };
struct R r1 = { 1, 2, 3, 4, 5, .p[1].b = 8, 9 };
struct R r2 = { .p[1] = { 1, 2 }, .z = 4 };
struct U gu = { 3, 5, 6, 7, 8, 4, "huhu", 43 };
int m[2][3] = { [1][1] = 4, 5, [0] = { 1 }, [0][2] = 3 };
int main(void)
{
    struct P p2 = { .a[1] = 5, 6, 7 }, p4 = { 1, 2, .b = 3 };
    struct Q q3 = { .x[1].b = 5, 6, 7, 8 };
    struct U lu = { 3, 5, 6, 7, 8, 4, "huhu", 43 };
    struct S4 ls = { 1, 2, 3, 4 };
    struct U lu21 = { 3, ls, 4, "huhu", 43 };
    struct V lv = { { 3, 4, 5, 6 }, "haha", 45 }, lv2 = { 3, 4, 5, 6, "hihi", 46 };
    printf("%d %d %d %d | %d %d %d %d\n", p1.a[1], p1.a[2], p1.b, p1.a[0], p2.a[1], p2.a[2], p2.b, p2.a[0]);
    printf("%d %d %d %d %d | %d %d %d %d %d\n", q1.x[1].b, q1.x[2].a, q1.x[2].b, q1.t, q1.x[1].a, q3.x[1].b, q3.x[2].a, q3.x[2].b,
           q3.t, q3.x[1].a);
    printf("%d %d %d %d %d\n", (int)(sizeof q2 / sizeof q2[0]), q2[1].x[0].b, q2[1].x[1].a, q2[1].x[1].b, q2[1].x[2].a);
    printf("%d %d %d %d %d %d\n", (int)(sizeof q4 / sizeof q4[0]), q4[1].x[0].b, q4[1].x[1].a, q4[0].x[1].a, q4[0].x[1].b, q4[0].x[2].a);
    printf("%d %d %d %d | %d %d %d\n", p3.a[0], p3.a[1], p3.a[2], p3.b, p4.a[1], p4.a[2], p4.b);
    printf("%d %d %d %d %d\n", r1.p[0].b, r1.p[1].a[0], r1.p[1].b, r1.z, r2.p[1].a[1]);
    printf("%s %d %s %d %s %d %d\n", (char *)gu.t.s, gu.t.a, (char *)lu.t.s, lu.t.a, (char *)lu21.t.s, lu21.t.a, lu21.s.c[1]);
    printf("%s %d %s %d %d\n", (char *)lv.t.s, lv.t.a, (char *)lv2.t.s, lv2.t.a, lv2.s.c[1]);
    printf("%d %d %d %d %d %d\n", m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2]);
    return 0;
}
