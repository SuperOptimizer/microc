/* x86-64: unnamed bit-fields say nothing about the alignment of their structure (the psABI; 8cc test/struct.c:
   _Alignof(struct { int : 32; }) was 4), and a bit-field in a union takes the bytes its bits need (a union of a char
   and "long : 9" was 8 bytes). The expected output is that of gcc and clang. */
int more(void);
#include <stdio.h>
#include <stddef.h>
struct A { int : 32; };
struct B { int : 32; short x; };
struct C { int x; int : 32; };
struct D { char a; int : 3; };
struct E { char a[3]; int : 10; char c; };
struct F { char : 7; int : 7; char a; };
struct G { char a; long : 0; char b; };
struct H { char a; int : 3; char b; long : 40; char c; };
struct I { short s : 3; long : 37; char c; };
union U { char c; long : 9; };
int main(void)
{
    printf("%d %d %d %d %d %d %d %d %d\n", (int)_Alignof(struct A), (int)_Alignof(struct B), (int)_Alignof(struct C), (int)sizeof(struct D), (int)_Alignof(struct D),
           (int)offsetof(struct E, c), (int)sizeof(struct E), (int)offsetof(struct F, a), (int)sizeof(struct A));
    printf("%d %d %d %d %d %d %d %d %d %d\n", (int)offsetof(struct G, b), (int)sizeof(struct G), (int)_Alignof(struct G), (int)offsetof(struct H, b), (int)offsetof(struct H, c), (int)sizeof(struct H), (int)offsetof(struct I, c), (int)sizeof(struct I), (int)sizeof(union U), (int)_Alignof(union U));
    more(); return 0;
}
union U2 { char c; long x : 9; };
union U3 { char c[5]; int x : 9; };
struct J { long a : 33; int : 31; char c; };
int more(void) { return printf("%d %d %d %d %d %d\n", (int)sizeof(union U2), (int)sizeof(union U3), (int)_Alignof(union U3), (int)sizeof(struct J), (int)offsetof(struct J, c), (int)_Alignof(struct J)); }
