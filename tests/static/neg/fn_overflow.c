/* error: call of 'outer' is not a constant expression */
/* note: signed overflow in '+'; in twice <- outer */
constexpr int twice(int x) { return x + x; }
constexpr int outer(int x) { return twice(x) / 2; }
constexpr int K = outer(0x7fffffff);
