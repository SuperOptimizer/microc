/* error: call of 'first' is not a constant expression */
/* note: its result is an address (a result holds numbers; only the null pointer is one) */
constexpr int T[2] = {1, 2};
constexpr const int *first(void) { return T; }
static_assert(first() != nullptr);
