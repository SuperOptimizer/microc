/* C23: an enumeration with a fixed type, "enum e : unsigned char { A, B }": the type and its enumerators are of that
   type (it was C++ only: "expected identifier", gcc.dg c11-enum-6.c, c23-enum-6.c and code written for C23). In a
   record "enum e : 3" stays a bit-field without a name. */
#include <stdio.h>
enum e1 : int;
enum e2 : short { A, B = -3 };
enum e3 : unsigned char { C = 200, D };
enum e1 : int { E1 = 5 };
enum e4 : unsigned long long { BIG = 0xffffffffffffffffull };
typedef enum : unsigned short { F = 65535 } e5;
struct S { enum e3 x : 4; enum e2 : 3; enum e3 y; e5 z; };
#define T(x) _Generic((x), short: "short", unsigned char: "uchar", int: "int", unsigned long long: "ull", unsigned short: "ushort", unsigned: "unsigned", default: "?")
int main(void)
{
    enum e3 v = D;
    struct S s = {3, D, F};
    v++;
    printf("%d %d %d %d %d\n", (int)sizeof(enum e2), (int)sizeof(enum e3), (int)sizeof(enum e1), (int)sizeof(enum e4), (int)sizeof(e5));
    printf("%s %s %s %s %s %s\n", T(A), T(D), T(E1), T(BIG), T(F), T((enum e2)0));
    printf("%d %d %d %d %d %llu %d\n", B, v, s.x, s.y, s.z, (unsigned long long)BIG, (int)sizeof(struct S));
    return 0;
}
