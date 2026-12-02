/* an argument of a constexpr call that chooses between two values by a condition that is itself a call: one arm is
   worked out, the other is not (it may not even be a constant expression) */
#include <stdio.h>
struct P { int a, b; long c[3]; };
constexpr struct P mk(int x) { struct P p = { x, x * 2, { x, x + 1, x + 2 } }; return p; }
constexpr struct P other(int x) { struct P p = { -x, 7, { 1, 2, 3 } }; return p; }
constexpr long sum(struct P p) { return p.a + p.b + p.c[0] + p.c[1] + p.c[2]; }
constexpr int odd(int x) { return x & 1; }
constexpr int inv(int x) { return 100 / x; }
constexpr long twice(long x) { return 2 * x; }

constexpr long G = sum(odd(3) ? mk(3) : other(4));           /* at file scope */
/* an operand that is never evaluated may hold a call that is no constant: no error */
constexpr int N1 = 1 ? 3 : inv(0);
constexpr int N2 = 0 && inv(0);
constexpr int N3 = 1 || inv(0);
static_assert(N1 == 3 && !N2 && N3 && (0 ? inv(0) : 4) == 4);

int main(void)
{
    constexpr long A = sum(odd(3) ? mk(3) : other(4));       /* structures from two calls */
    constexpr long B = sum(odd(2) ? mk(3) : other(4));
    constexpr struct P Q = odd(2) ? mk(3) : other(4);
    constexpr long C = sum(odd(2) ? Q : mk(1));              /* an object and a call */
    constexpr long D = twice(odd(4) ? inv(0) : inv(5));      /* numbers; the arm not taken divides by 0 */
    constexpr long E = sum(odd(1) ? (odd(2) ? mk(1) : mk(2)) : (odd(3) ? mk(4) : mk(5))); /* a choice in a choice */
    constexpr long H = sum(odd(0) ? (odd(2) ? mk(1) : mk(2)) : (odd(3) ? mk(4) : mk(5)));
    constexpr long I = twice(twice(odd(1) ? 3 : inv(0)) + (odd(2) ? inv(0) : 1)); /* two choices side by side */
    static_assert(A == 21 && B == 9 && Q.b == 7 && C == 9 && D == 40 && E == 15 && H == 27 && I == 14 && G == 21);
    printf("%ld %ld %ld %ld %ld %ld %ld %ld\n", A, B, C, D, E, H, I, G);
    return 0;
}
