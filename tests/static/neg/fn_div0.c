/* error: call of 'ratio' is not a constant expression */
/* note: a division by zero; in ratio */
constexpr int ratio(int a, int b) { return a / b; }
static_assert(ratio(1, 0) == 0);
