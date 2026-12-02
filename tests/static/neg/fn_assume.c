/* error: call of 'half' is not a constant expression */
/* note: a false assumption (or a place said not to be reached); in half */
constexpr int half(int x) { [[assume(x % 2 == 0)]]; return x / 2; }
static_assert(half(7) == 3);
