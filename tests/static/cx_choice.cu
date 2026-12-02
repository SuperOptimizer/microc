// the same in C++ (where a call among the arguments is worked out at once): the arm not taken is not evaluated
struct P { int a; int b; };
constexpr P mk(int x) { P p = { x, x * 2 }; return p; }
constexpr int sum(P p) { return p.a + p.b; }
constexpr int odd(int x) { return x & 1; }
constexpr int inv(int x) { return 100 / x; }
static_assert(sum(odd(3) ? mk(3) : mk(inv(0))) == 9, "choice");
static_assert((1 ? 3 : inv(0)) == 3 && !(0 && inv(0)) && (1 || inv(0)), "never evaluated");
__device__ int f() { constexpr int A = sum(odd(2) ? mk(inv(0)) : mk(4)); return A; }
__global__ void k(int *p) { p[0] = f(); }
