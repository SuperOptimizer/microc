/* error: call of 'sh' is not a constant expression */
/* note: a shift by 32 bits or by a negative count; in sh */
constexpr unsigned sh(unsigned a, int b) { return a << b; }
static_assert(sh(1, 32) == 0);
