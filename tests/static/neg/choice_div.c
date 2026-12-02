/* error: call of 'twice' is not a constant expression */
/* note: a division by zero; in inv */
constexpr int odd(int x) { return x & 1; }
constexpr int inv(int x) { return 100 / x; }
constexpr long twice(long x) { return 2 * x; }
constexpr long D = twice(odd(3) ? inv(0) : inv(5));
