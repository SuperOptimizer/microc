/* error: call of 'down' is not a constant expression */
/* note: calls more than 256 deep */
constexpr int down(int x) { return down(x + 1) + 1; }
static_assert(down(1));
